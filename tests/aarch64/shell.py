#!/usr/bin/env python3
"""Verify the default AArch64 image boots and shuts down a BusyBox root disk."""

import argparse
import os
from pathlib import Path
import re
import selectors
import shutil
import subprocess
import time


PROOF = b"BoarOS AArch64 persistent root write"


def verify(qemu, kernel, disk, memory, entry_level, directory):
    machine = "virt,gic-version=2"
    if entry_level == 2:
        machine += ",virtualization=on"
    label = f"el{entry_level}-{memory}M"
    image = directory / f"{label}.img"
    log = directory / f"{label}.log"
    shutil.copyfile(disk, image)
    command = [
        qemu, "-machine", machine, "-cpu", "cortex-a57", "-smp", "1",
        "-m", f"{memory}M", "-kernel", str(kernel), "-display", "none",
        "-serial", "stdio", "-monitor", "none", "-no-reboot", "-nic", "none",
        "-global", "virtio-mmio.force-legacy=off",
        "-drive", f"if=none,id=root,format=raw,file={image}",
        "-device", "virtio-blk-device,drive=root",
    ]
    output = bytearray()
    try:
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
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
                cursor += match.end()

            def send(line):
                guest.stdin.write(line + b"\r")
                guest.stdin.flush()

            try:
                expect(f"BoarOS: AArch64 QEMU virt, entry EL{entry_level}".encode())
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
                send(b"poweroff -f")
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
    print(f"AArch64 {label}: BusyBox, procfs, root persistence and poweroff PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--qemu", required=True)
    args = parser.parse_args()
    directory = args.kernel.parent / "shell-test"
    directory.mkdir(exist_ok=True)
    for memory, entry_level in ((512, 1), (1024, 2)):
        verify(args.qemu, args.kernel, args.disk, memory, entry_level, directory)


if __name__ == "__main__":
    main()
