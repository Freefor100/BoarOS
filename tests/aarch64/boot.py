#!/usr/bin/env python3
"""Verify AArch64 early boot and timer delivery in QEMU virt."""

import argparse
import os
from pathlib import Path
import re
import selectors
import subprocess
import time


def boot(qemu, image, memory, entry_level, log, user, scheduler):
    machine = "virt,gic-version=2"
    if entry_level == 2:
        machine += ",virtualization=on"
    command = [
        qemu, "-machine", machine, "-cpu", "cortex-a57", "-smp", "1",
        "-m", f"{memory}M", "-kernel", str(image),
        "-nographic", "-no-reboot", "-nic", "none",
    ]
    marker = b"AArch64 physical timer interrupt received\r\n"
    if user:
        marker = b"AArch64 EL0 ELF, demand paging, fork copy-on-write, block splitting and retirement passed\r\n"
    if scheduler:
        marker = b"AArch64 scheduled user tasks, demand paging, syscalls and signal return passed\r\n"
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
    if entry not in output or marker not in output or stats is None:
        raise SystemExit(f"AArch64 EL{entry_level}, {memory} MiB boot failed. See {log}")
    frequency, pages = (int(value, 16) for value in stats.groups())
    if not frequency or not memory * 128 < pages < memory * 256:
        raise SystemExit(f"AArch64 boot memory accounting failed. See {log}")
    checks = "timer IRQ"
    if user:
        checks += " and EL0 execution"
    if scheduler:
        checks += ", scheduled user tasks and syscalls"
    print(f"AArch64 EL{entry_level}, {memory} MiB, {pages} free pages, {checks}: PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--qemu", required=True)
    check = parser.add_mutually_exclusive_group()
    check.add_argument("--user", action="store_true")
    check.add_argument("--scheduler", action="store_true")
    args = parser.parse_args()
    for memory, entry_level in ((512, 1), (1024, 2)):
        log = args.kernel.with_name(f"boot-el{entry_level}-{memory}M.log")
        boot(args.qemu, args.kernel, memory, entry_level, log, args.user, args.scheduler)


if __name__ == "__main__":
    main()
