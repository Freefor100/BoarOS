#!/usr/bin/env python3
"""Verify AArch64 early boot and timer delivery in QEMU virt."""

import argparse
import os
from pathlib import Path
import re
import selectors
import shutil
import subprocess
import time


def boot(qemu, image, memory, entry_level, log, user, scheduler, disk, gic_version, cpu,
         mte, kernel_pauth, pie, gcs_pages):
    machine = f"virt,gic-version={gic_version}"
    if entry_level == 2:
        machine += ",virtualization=on"
    if mte:
        machine += ",mte=on"
    command = [
        qemu, "-machine", machine, "-cpu", cpu, "-smp", "1",
        "-m", f"{memory}M", "-kernel", str(image),
        "-nographic", "-no-reboot", "-nic", "none",
    ]
    timer = b"AArch64 virtual timer interrupt received\r\n"
    marker = b"AArch64 no VirtIO root disk attached\r\n"
    if user:
        marker = b"AArch64 EL0 ELF, demand paging, fork copy-on-write, block splitting and retirement passed\r\n"
    if scheduler:
        marker = b"AArch64 scheduled user tasks, timed wakeup and timer preemption passed\r\n"
    if disk:
        slot = 0 if entry_level == 1 else 31
        command += [
            "-global", "virtio-mmio.force-legacy=off",
            "-drive", f"if=none,id=fixture,format=raw,file={disk}",
            "-device", f"virtio-blk-device,drive=fixture,bus=virtio-mmio-bus.{slot}",
        ]
        marker = b"AArch64 VirtIO block IRQ, read/write, flush and ext4 init passed\r\n"
    output = bytearray()
    deadline = time.monotonic() + 15
    with subprocess.Popen(command, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as guest:
        try:
            with selectors.DefaultSelector() as ready:
                ready.register(guest.stdout, selectors.EVENT_READ)
                while marker not in output:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0 or not ready.select(remaining):
                        break
                    data = os.read(guest.stdout.fileno(), 4096)
                    if not data:
                        break
                    output.extend(data)
                    if re.search(rb"AArch64 boot (?:failed|exception)[^\n]*\n", output):
                        break
        finally:
            if guest.poll() is None:
                guest.terminate()
                try:
                    guest.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    guest.kill()
                    guest.wait()
            log.write_bytes(output)

    entry = f"BoarOS: AArch64 QEMU virt, entry EL{entry_level}\r\n".encode()
    stats = re.search(rb"MMU on, counter Hz=(0x[\da-f]+) free pages=(0x[\da-f]+)", output)
    controller = f"AArch64 GICv{gic_version}\r\n".encode()
    if entry not in output or controller not in output or timer not in output or marker not in output or stats is None:
        raise SystemExit(f"AArch64 EL{entry_level}, {memory} MiB boot failed. See {log}")
    if mte and b"AArch64 MTE allocation tags, aliases, COW, compound split and reuse passed\r\n" not in output:
        raise SystemExit(f"AArch64 EL{entry_level} allocation-tag checks missing. See {log}")
    if kernel_pauth and b"AArch64 kernel return signing and per-task keys passed\r\n" not in output:
        raise SystemExit(f"AArch64 EL{entry_level} kernel return signing checks missing. See {log}")
    if pie and b"AArch64 stage-1 indirect permissions checked\r\n" not in output:
        raise SystemExit(f"AArch64 EL{entry_level} indirect permission checks missing. See {log}")
    if gcs_pages and b"AArch64 guarded control-stack pages, COW and return checks passed\r\n" not in output:
        raise SystemExit(f"AArch64 EL{entry_level} guarded control-stack checks missing. See {log}")
    frequency, pages = (int(value, 16) for value in stats.groups())
    if not frequency or not memory * 128 < pages < memory * 256:
        raise SystemExit(f"AArch64 boot memory accounting failed. See {log}")
    checks = "timer IRQ"
    if user:
        checks += " and EL0 execution"
    if mte:
        checks += ", hardware allocation tags and ownership"
    if pie:
        checks += ", stage-1 indirect permissions"
    if gcs_pages:
        checks += ", guarded control-stack pages and hardware return checks"
    if scheduler:
        checks += ", timed wakeup and user preemption"
    if kernel_pauth:
        checks += ", kernel return signing and per-task keys"
    if disk:
        checks += ", VirtIO slot, block IRQ and ext4 /init"
    print(f"AArch64 {cpu}, EL{entry_level}, {memory} MiB, {pages} free pages, {checks}: PASS")


def ext4_fixture(directory):
    root = directory / "ext4-fixture"
    root.mkdir(exist_ok=True)
    (root / "identity").write_text("BoarOS AArch64 ext4 probe\n", encoding="ascii")
    shutil.copyfile(directory / "disk-init.elf", root / "init")
    (root / "init").chmod(0o755)
    disk = directory / "ext4-fixture.img"
    with disk.open("wb") as image:
        image.truncate(16 * 1024 * 1024)
    subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096", "-d", str(root), str(disk)], check=True)
    # Reserve a tail sector for testing raw writes, outside the filesystem.
    with disk.open("r+b") as image:
        image.truncate(17 * 1024 * 1024)
    return disk


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--qemu", required=True)
    parser.add_argument("--cpu", default="cortex-a57")
    parser.add_argument("--mte", action="store_true", help="enable and verify the allocation-tag backend")
    parser.add_argument("--pie", action="store_true", help="require active stage-1 permission indirection")
    parser.add_argument("--gcs-pages", action="store_true", help="require guarded control-stack page checks")
    parser.add_argument("--kernel-pauth", action="store_true", help="require kernel return signing checks")
    parser.add_argument("--gic-version", type=int, choices=(2, 3), default=2)
    check = parser.add_mutually_exclusive_group()
    check.add_argument("--user", action="store_true")
    check.add_argument("--scheduler", action="store_true")
    check.add_argument("--block", action="store_true")
    args = parser.parse_args()
    if args.mte and not args.user:
        parser.error("--mte requires --user")
    if args.pie and not args.user:
        parser.error("--pie requires --user")
    if args.gcs_pages and not args.user:
        parser.error("--gcs-pages requires --user")
    if args.kernel_pauth and not args.scheduler:
        parser.error("--kernel-pauth requires --scheduler")
    disk = ext4_fixture(args.kernel.parent) if args.block else None
    for memory, entry_level in ((512, 1), (1024, 2)):
        suffix = '' if args.gic_version == 2 else f'-gicv{args.gic_version}'
        if args.cpu != 'cortex-a57':
            suffix += '-' + args.cpu
        if args.mte:
            suffix += '-mte'
        log = args.kernel.with_name(f"boot-el{entry_level}-{memory}M{suffix}.log")
        run_disk = None
        if disk:
            run_disk = args.kernel.with_name(f"ext4-el{entry_level}-{memory}M{suffix}.img")
            shutil.copyfile(disk, run_disk)
        boot(args.qemu, args.kernel, memory, entry_level, log, args.user, args.scheduler, run_disk,
             args.gic_version, args.cpu, args.mte, args.kernel_pauth, args.pie, args.gcs_pages)
        if run_disk:
            run_disk.unlink()


if __name__ == "__main__":
    main()
