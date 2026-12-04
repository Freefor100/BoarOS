#!/usr/bin/env python3
"""Verify the default AArch64 image boots and shuts down a BusyBox root disk."""

import argparse
from contextlib import contextmanager, nullcontext
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import os
from pathlib import Path
import re
import selectors
import shutil
import subprocess
from threading import Thread
import time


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


def verify(qemu, kernel, disk, memory, entry_level, directory, rng_probe, cpus):
    machine = "virt,gic-version=2"
    if entry_level == 2:
        machine += ",virtualization=on"
    label = f"el{entry_level}-{memory}M"
    if cpus > 1:
        label += f"-{cpus}cpu"
    image = directory / f"{label}.img"
    log = directory / f"{label}.log"
    shutil.copyfile(disk, image)
    if rng_probe:
        add_rng_probe(image, rng_probe, directory)
    command = [
        qemu, "-machine", machine, "-cpu", "cortex-a57", "-smp", str(cpus),
        "-m", f"{memory}M", "-kernel", str(kernel), "-display", "none",
        "-serial", "stdio", "-monitor", "none", "-no-reboot",
        "-global", "virtio-mmio.force-legacy=off",
        "-drive", f"if=none,id=root,format=raw,file={image}",
        "-device", "virtio-blk-device,drive=root",
    ]
    command += (["-netdev", "user,id=net,net=10.77.0.0/24,host=10.77.0.1",
                 "-device", "virtio-net-device,netdev=net,bus=virtio-mmio-bus.10",
                 "-object", "rng-random,id=entropy,filename=/dev/urandom",
                 "-device", "virtio-rng-device,rng=entropy,bus=virtio-mmio-bus.5"]
                if rng_probe else ["-nic", "none"])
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
                if cpus > 1:
                    expect(f"AArch64 SMP online={cpus}\r\n".encode())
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
                send(b"echo '" + PROOF + b"' >/aarch64-proof; cat /aarch64-proof")
                expect(rb"\n" + re.escape(PROOF) + rb"\r+\n")
                expect(rb"/ # ")
                if rng_probe:
                    send(b"/rng-probe; echo RNG_STATUS=$?")
                    expect(rb"\nrng: ready\r+\n")
                    expect(rb"RNG_STATUS=42\r+\n")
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

    if rng_probe:
        net = re.search(rb"BoarOS: network final rx=(\d+) tx=(\d+).* errors=(\d+)", output)
        irq = re.search(rb"AArch64 VirtIO net interrupts=(0x[0-9a-f]+)", output)
        rng = re.search(rb"AArch64 VirtIO RNG bytes=(0x[0-9a-f]+)\r+\n"
                        rb"AArch64 VirtIO RNG errors=(0x[0-9a-f]+)\r+\n"
                        rb"AArch64 VirtIO RNG timeouts=(0x[0-9a-f]+)", output)
        if not (net and min(int(net[1]), int(net[2])) > 0 and int(net[3]) == 0 and
                irq and int(irq[1], 16) > 0 and rng and int(rng[1], 16) >= 32 and
                int(rng[2], 16) == int(rng[3], 16) == 0):
            raise SystemExit(f"AArch64 {label}: incomplete VirtIO device activity. See {log}")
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
    checks = "BusyBox, procfs, root persistence and poweroff"
    if rng_probe:
        checks += ", VirtIO net and RNG"
    if cpus > 1:
        checks += ", remote workers, address invalidation and CPU teardown"
    print(f"AArch64 {label}: {checks} PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--qemu", required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--rng-probe", type=Path)
    parser.add_argument("--smp-check", action="store_true")
    args = parser.parse_args()
    directory = args.output or args.kernel.parent / ("devices-test" if args.rng_probe else "shell-test")
    directory.mkdir(exist_ok=True)
    profiles = ((512, 1, 2), (1024, 2, 4), (1024, 1, 8)) if args.smp_check else ((512, 1, 1), (1024, 2, 1))
    for memory, entry_level, cpus in profiles:
        verify(args.qemu, args.kernel, args.disk, memory, entry_level, directory, args.rng_probe, cpus)


if __name__ == "__main__":
    main()
