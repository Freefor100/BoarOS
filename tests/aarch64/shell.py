#!/usr/bin/env python3
"""Verify the default AArch64 image boots and shuts down a BusyBox root disk."""

import argparse
from contextlib import contextmanager, nullcontext
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import re
import selectors
import shutil
import socket
import subprocess
import sys
from threading import Thread
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from arch_profiles import AARCH64_SMMUV3_EVENTS, aarch64_verify_smmuv3

PROOF = b"BoarOS AArch64 persistent root write"
PAYLOAD = bytes(range(256)) * 256


@contextmanager
def http_server():
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, format, *args):
            pass

        def do_GET(self):
            if self.path != "/payload":
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(PAYLOAD)))
            self.end_headers()
            self.wfile.write(PAYLOAD)

    with HTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05})
        thread.start()
        try:
            yield server.server_port
        finally:
            server.shutdown()
            thread.join()


def add_rng_probe(image, probe, directory):
    mode = directory / "rng-mode"
    mode.write_bytes(b"n")
    subprocess.run(["debugfs", "-w", "-f", "-", str(image)], text=True,
                   input=f'write "{probe}" /rng-probe\nset_inode_field /rng-probe mode 0100755\n'
                         f'write "{mode}" /mode\n', capture_output=True, check=True)
    mode.unlink()


def set_link(monitor, up):
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        connection.connect(str(monitor))
        with connection.makefile("rwb") as stream:
            if "QMP" not in json.loads(stream.readline()):
                raise RuntimeError("missing QEMU monitor greeting")
            for request in ({"execute": "qmp_capabilities"},
                            {"execute": "set_link", "arguments": {"name": "net", "up": up}}):
                stream.write(json.dumps(request).encode() + b"\n")
                stream.flush()
                while "event" in (reply := json.loads(stream.readline())):
                    pass
                if "return" not in reply:
                    raise RuntimeError(f"QEMU monitor request failed: {reply}")


def verify(qemu, kernel, disk, memory, entry_level, directory, rng_probe, cpus, smp_check,
           pci_network, gic_version, pci_msix, smmuv3, cpu):
    machine = f"virt,gic-version={gic_version}"
    if smmuv3:
        machine += ",iommu=smmuv3"
    if pci_network and gic_version == 3 and not pci_msix:
        # igb requires message capability to realize. BoarOS uses pins on this profile.
        machine += ",msi=gicv2m" if pci_network == "igb" else ",msi=off"
    if entry_level == 2:
        machine += ",virtualization=on"
        if pci_network:
            machine += ",highmem-ecam=off"
    label = f"el{entry_level}-{memory}M"
    if cpus > 1:
        label += f"-{cpus}cpu"
    if cpu != "cortex-a57":
        label += f"-{cpu}"
    image = directory / f"{label}.img"
    log = directory / f"{label}.log"
    monitor = directory / f"{label}.qmp"
    shutil.copyfile(disk, image)
    if rng_probe:
        add_rng_probe(image, rng_probe, directory)
    block = "virtio-blk-pci,drive=root,addr=1,disable-legacy=on" if pci_network else "virtio-blk-device,drive=root"
    if pci_msix:
        block += f",num-queues={cpus}"
    if smmuv3:
        block += ",iommu_platform=on"
    command = [
        qemu, "-machine", machine, "-cpu", cpu, "-smp", str(cpus),
        "-m", f"{memory}M", "-kernel", str(kernel), "-display", "none",
        "-serial", "stdio", "-monitor", "none", "-no-reboot",
        "-global", "virtio-mmio.force-legacy=off",
        "-drive", f"if=none,id=root,format=raw,file={image}",
        "-device", block,
    ]
    # Slots 1, 5 and 9 route pin A to the same level-triggered interrupt.
    if pci_network:
        net = ("igb,netdev=net,addr=5" if pci_network == "igb" else
               "virtio-net-pci,netdev=net,addr=5,disable-legacy=on")
        rng = "virtio-rng-pci,rng=entropy,addr=9,disable-legacy=on"
    else:
        net = "virtio-net-device,netdev=net,bus=virtio-mmio-bus.10"
        rng = "virtio-rng-device,rng=entropy,bus=virtio-mmio-bus.5"
    if smmuv3:
        rng += ",iommu_platform=on"
        if pci_network == "virtio":
            net += ",iommu_platform=on"
    command += (["-netdev", "user,id=net,net=10.77.0.0/24,host=10.77.0.1",
                 "-device", net,
                 "-object", "rng-random,id=entropy,filename=/dev/urandom",
                 "-device", rng]
                if rng_probe else ["-nic", "none"])
    if pci_msix:
        command += ["-qmp", f"unix:{monitor},server=on,wait=off"]
    if smmuv3:
        events = directory / "smmuv3-events"
        events.write_text("\n".join(AARCH64_SMMUV3_EVENTS) + "\n")
        trace = directory / f"{label}.smmuv3.log"
        command += ["-trace", f"events={events},file={trace}"]
    if pci_network:
        log.with_suffix(".command.txt").write_text("\n".join(command) + "\n")
    output = bytearray()
    server = http_server() if rng_probe else nullcontext()
    try:
        with server as port, \
                subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT) as guest, selectors.DefaultSelector() as ready:
            ready.register(guest.stdout, selectors.EVENT_READ)
            cursor = 0

            def expect(pattern):
                nonlocal cursor
                deadline = time.monotonic() + 30
                while not (match := re.search(pattern, output[cursor:])):
                    remaining = deadline - time.monotonic()
                    if remaining <= 0 or not ready.select(remaining):
                        raise RuntimeError(f"timeout waiting for {pattern!r}")
                    chunk = os.read(guest.stdout.fileno(), 4096)
                    if not chunk:
                        raise RuntimeError(f"QEMU exited waiting for {pattern!r}")
                    output.extend(chunk)
                    if re.search(rb"AArch64 (?:boot (?:failed|exception)|(?:root|SMP) [^\r\n]*failed)", output):
                        raise RuntimeError(f"guest error waiting for {pattern!r}")
                cursor += match.end()

            def send(line):
                guest.stdin.write(line + b"\r")
                guest.stdin.flush()

            try:
                expect(f"BoarOS: AArch64 QEMU virt, entry EL{entry_level}".encode())
                expect(f"AArch64 GICv{gic_version}\r\n".encode())
                if cpus > 1:
                    expect(f"AArch64 SMP online={cpus}\r\n".encode())
                if smp_check:
                    expect(rb"AArch64 SMP remote ASID reuse passed")
                    expect(rb"AArch64 SMP remote workers, wakeups and translation replacement passed")
                expect(rb"AArch64 ext4 root mounted and PID 1 started")
                expect(rb"Please press Enter to activate this console\.")
                send(b"")
                expect(rb"/ # ")
                send(b"uname -m")
                expect(rb"\naarch64\r+\n")
                expect(rb"/ # ")
                send(b"cat /proc/1/comm")
                expect(rb"\ninit\r+\n")
                expect(rb"/ # ")
                send(b"test -b /dev/vda && test -c /dev/ttyS0 && "
                     b"cat /sys/block/vda/queue/logical_block_size")
                expect(rb"\n512\r+\n")
                expect(rb"/ # ")
                send(b"echo '" + PROOF + b"' >/aarch64-proof; cat /aarch64-proof")
                expect(rb"\n" + re.escape(PROOF) + rb"\r+\n")
                expect(rb"/ # ")
                if pci_network:
                    btf = hashlib.sha256((kernel.parent / "btf/vmlinux.btf").read_bytes()).hexdigest()
                    send(b"busybox sha256sum /sys/kernel/btf/vmlinux")
                    expect(rb"\n" + btf.encode() + rb"  /sys/kernel/btf/vmlinux\r+\n")
                    expect(rb"/ # ")
                if rng_probe:
                    send(b"/rng-probe; echo RNG_STATUS=$?")
                    expect(rb"\nrng: ready\r+\n")
                    expect(rb"RNG_STATUS=42\r+\n")
                    expect(rb"/ # ")
                    if pci_network == "igb" or pci_msix:
                        send(b"for n in 1 2 3 4 5; do busybox ifconfig eth0 | busybox grep -q RUNNING "
                             b"&& { echo PCI_LINK_READY; break; }; busybox sleep 1; done")
                        expect(rb"\nPCI_LINK_READY\r+\n")
                        expect(rb"/ # ")
                    if pci_msix:
                        set_link(monitor, False)
                        send(b"for n in 1 2 3 4 5; do busybox ifconfig eth0 | busybox grep -q RUNNING "
                             b"|| { echo PCI_LINK_DOWN; break; }; busybox sleep 1; done")
                        expect(rb"\nPCI_LINK_DOWN\r+\n")
                        expect(rb"/ # ")
                        set_link(monitor, True)
                        send(b"for n in 1 2 3 4 5; do busybox ifconfig eth0 | busybox grep -q RUNNING "
                             b"&& { echo PCI_LINK_UP; break; }; busybox sleep 1; done")
                        expect(rb"\nPCI_LINK_UP\r+\n")
                        expect(rb"/ # ")
                    send(f"busybox wget -qO /net-proof http://10.77.0.1:{port}/payload && "
                         "busybox sha256sum /net-proof".encode())
                    expect(rb"\n" + hashlib.sha256(PAYLOAD).hexdigest().encode() + rb"  /net-proof\r+\n")
                    expect(rb"/ # ")
                send(b"poweroff -f")
                if cpus > 1:
                    expect(rb"AArch64 secondary CPUs parked")
                expect(rb"AArch64 root and device owners released")
                if guest.wait(timeout=5):
                    raise RuntimeError("QEMU poweroff failed")
            finally:
                if guest.poll() is None:
                    guest.terminate()
                    try:
                        guest.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        guest.kill()
                        guest.wait()
                output.extend(guest.stdout.read())
    except (RuntimeError, OSError, subprocess.TimeoutExpired) as error:
        raise SystemExit(f"AArch64 {label}: {error}. See {log}") from error
    finally:
        log.write_bytes(output)
        if pci_msix:
            monitor.unlink(missing_ok=True)

    if rng_probe:
        net = re.search(rb"BoarOS: network final rx=(\d+) tx=(\d+).* errors=(\d+)", output)
        irq = re.search(rb"AArch64 VirtIO net interrupts=(0x[0-9a-f]+)", output)
        rng = re.search(rb"AArch64 VirtIO RNG bytes=(0x[0-9a-f]+)\r+\n"
                        rb"AArch64 VirtIO RNG errors=(0x[0-9a-f]+)\r+\n"
                        rb"AArch64 VirtIO RNG timeouts=(0x[0-9a-f]+)", output)
        if pci_network == "igb":
            network_active = b"BoarOS: eth0 ready transport=igb RX/TX=32 IRQ=1" in output
        else:
            network_active = net and min(int(net[1]), int(net[2])) > 0 and int(net[3]) == 0 and irq and int(irq[1], 16) > 0
        if not (network_active and rng and int(rng[1], 16) >= 32 and
                int(rng[2], 16) == int(rng[3], 16) == 0):
            raise SystemExit(f"AArch64 {label}: incomplete network or RNG device activity. See {log}")
    if pci_network:
        irqs = re.search(rb"AArch64 PCI interrupts=(0x[0-9a-f]+)", output)
        if pci_msix:
            # PCI slots 1, 5 and 9 contain block, network and entropy respectively.
            # The disk specifies its targets. The network's automatic route
            # starts at CPU1 in SMP and the entropy worker stays on CPU0.
            expected = {(0x28, 0): 1 % cpus, (0x28, 1): 1 % cpus, (0x48, 0): 0}
            disk_queues = {int(queue, 16): (int(requests, 16), int(count, 16))
                for queue, requests, count in re.findall(
                    rb"VirtIO blk disk=0xfc00 queue=(0x[0-9a-f]+) requests=(0x[0-9a-f]+) interrupts=(0x[0-9a-f]+)",
                    output)}
            if set(disk_queues) != set(range(cpus)) or not any(
                    requests and count for requests, count in disk_queues.values()):
                raise SystemExit(f"AArch64 {label}: missing disk queue activity {disk_queues}. See {log}")
            expected.update({(0x08, queue): queue for queue, (_, count) in disk_queues.items() if count})
            delivered = {(int(bdf, 16), int(event)): int(cpu) for bdf, event, cpu, count in re.findall(
                rb"AArch64 ITS BDF (0x[0-9a-f]+) event=(\d+) CPU (\d+) interrupts=(0x[0-9a-f]+)", output)
                if int(count, 16)}
            if delivered != expected or not irqs or int(irqs[1], 16):
                raise SystemExit(f"AArch64 {label}: wrong PCI message interrupt delivery {delivered}. See {log}")
        elif not irqs or not int(irqs[1], 16):
            raise SystemExit(f"AArch64 {label}: missing PCI interrupt delivery. See {log}")
    if smmuv3:
        if pci_network == "virtio":
            tx = re.search(rb" tx-sg=(\d+) tx-deferred-peak=\d+ tx-copy=(\d+)", output)
            if not tx or int(tx[1]) or not int(tx[2]):
                raise SystemExit(f"AArch64 {label}: network TX did not use the isolated buffer pool. See {log}")
        try:
            aarch64_verify_smmuv3(output.decode(errors="replace"), trace, {0x08, 0x28, 0x48},
                                  require_doorbell=pci_msix, isolated_devices=3)
        except RuntimeError as error:
            raise SystemExit(f"AArch64 {label}: {error}. See {trace}") from error
    stored = subprocess.run(["debugfs", "-R", "cat /aarch64-proof", str(image)],
                            capture_output=True, check=True)
    if stored.stdout != PROOF + b"\n":
        raise SystemExit(f"AArch64 {label}: file missing after poweroff. See {log}")
    fsck = subprocess.run(["e2fsck", "-fn", str(image)], stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT)
    if fsck.returncode:
        log.with_suffix(".fsck.log").write_bytes(fsck.stdout)
        raise SystemExit(f"AArch64 {label}: ext4 check failed. See {log.with_suffix('.fsck.log')}")
    image.unlink()
    checks = "BusyBox, devtmpfs, sysfs, procfs, root persistence and poweroff"
    if rng_probe:
        checks += ", network and RNG" if pci_network else ", VirtIO net and RNG"
    if smp_check:
        checks += ", remote workers, address invalidation and CPU teardown"
    if pci_network:
        checks += f", PCI {pci_network} and {'low' if entry_level == 2 else 'high'} ECAM"
        if pci_msix:
            checks += ", MSI-X queue and link-change delivery"
    if smmuv3:
        checks += ", SMMUv3 stage-2 DMA"
    print(f"AArch64 {label}: {checks} PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--qemu", required=True)
    parser.add_argument("--cpu", default="cortex-a57")
    parser.add_argument("--gic-version", type=int, choices=(2, 3), default=2)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--rng-probe", type=Path)
    parser.add_argument("--smp-check", action="store_true")
    parser.add_argument("--smp-kernel", type=Path)
    parser.add_argument("--pci-network", choices=("virtio", "igb"))
    parser.add_argument("--pci-msix", action="store_true")
    parser.add_argument("--smmuv3", action="store_true", help="require PCI DMA through the SMMUv3")
    args = parser.parse_args()
    directory = args.output or args.kernel.parent / ("devices-test" if args.rng_probe else "shell-test")
    if args.gic_version != 2:
        directory /= f'gicv{args.gic_version}'
    directory.mkdir(parents=True, exist_ok=True)
    if args.pci_network and (not args.smp_kernel or not args.rng_probe or args.smp_check):
        parser.error("PCI profiles require --smp-kernel and --rng-probe")
    if args.pci_msix and (not args.pci_network or args.gic_version != 3):
        parser.error("MSI-X profiles require the PCI devices and GICv3")
    if args.smmuv3 and not args.pci_network:
        parser.error("--smmuv3 requires the PCI devices")
    profiles = ((512, 1, 2), (1024, 2, 4), (1024, 1, 8)) if args.smp_check else (
        (512, 1, 1), (1024, 2, 2 if args.pci_network else 1))
    if args.pci_msix:
        profiles += ((1024, 1, 4),)
    for memory, entry_level, cpus in profiles:
        kernel = args.smp_kernel if args.pci_network and cpus > 1 else args.kernel
        verify(args.qemu, kernel, args.disk, memory, entry_level, directory, args.rng_probe, cpus,
               args.smp_check, args.pci_network, args.gic_version, args.pci_msix, args.smmuv3, args.cpu)


if __name__ == "__main__":
    main()
