#!/usr/bin/env python3
"""Boot an original VirtIO root with an independent QEMU NVMe namespace."""
import argparse
import os
from pathlib import Path
import re
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / 'tests'), str(ROOT / 'tests/diff-abi')]
from arch_profiles import PROFILES, aarch64_pci_root_success
import harness

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--arch', choices=(*PROFILES, 'aarch64'), default='riscv')
parser.add_argument('--cpus', type=int, default=1)
parser.add_argument('--kernel', type=Path, required=True)
parser.add_argument('--program', type=Path, required=True)
parser.add_argument('--qemu')
parser.add_argument('--pci-root', action='store_true', help='use AArch64 VirtIO PCI for the root disk')
parser.add_argument('--gic-version', choices=(2, 3), type=int, default=2)
parser.add_argument('--msix-cpu', type=int, help='require ITS interrupt delivery only on this CPU')
parser.add_argument('--msi-off', action='store_true', help='disable MSI and require NVMe pin interrupt delivery')
parser.add_argument('--uring', action='store_true')
parser.add_argument('--fs-batch', action='store_true',
                    help='exercise cold reads and journal writeback on the NVMe namespace')
args = parser.parse_args()
profile = PROFILES.get(args.arch)
if args.pci_root and profile:
    parser.error('--pci-root is an AArch64 profile option')
if (args.msix_cpu is not None or args.msi_off) and (profile or args.gic_version != 3):
    parser.error('NVMe message interrupt checks require AArch64 GICv3')
if args.msix_cpu is not None and (args.msi_off or not 0 <= args.msix_cpu < args.cpus):
    parser.error('invalid MSI-X target CPU')
if args.msi_off and args.pci_root:
    parser.error('the pin interrupt check requires a non-PCI root disk')
if profile:
    qemu = args.qemu or os.environ.get(
        'QEMU_RISCV64' if args.arch == 'riscv' else 'QEMU_LOONGARCH64', profile.qemu)
else:
    qemu = args.qemu or 'qemu-system-aarch64'

(ROOT / 'build').mkdir(exist_ok=True)
work = Path(tempfile.mkdtemp(prefix='nvme-', dir=ROOT / 'build'))
root = harness.fixture(work, args.program.resolve())
disk = work / 'nvme.img'
with disk.open('wb') as stream:
    stream.truncate((32 if args.fs_batch else 8) * 1024 * 1024)
if args.fs_batch:
    harness.run_logged(['mkfs.ext4', '-qF', str(disk)], work / 'mkfs.log', timeout=30)

if profile:
    command = profile.boot(qemu, args.kernel.resolve(), '512M')
    command[command.index('-smp') + 1] = str(args.cpus)
    block = profile.block('modern')
else:
    machine = f'virt,gic-version={args.gic_version}'
    if args.cpus > 1:
        machine += ',virtualization=on'
    if args.msi_off:
        machine += ',msi=off'
    command = [qemu, '-machine', machine, '-cpu', 'cortex-a57', '-smp', str(args.cpus),
               '-m', '1G' if args.cpus > 1 else '512M', '-kernel', str(args.kernel.resolve()),
               '-nographic', '-no-reboot', '-global', 'virtio-mmio.force-legacy=off']
    block = ('virtio-blk-pci,drive=root,addr=7,disable-legacy=on' if args.pci_root else
             'virtio-blk-device,drive=root')
command += ['-net', 'none',
            '-drive', f'file={root},if=none,format=raw,id=root',
            '-device', block,
            '-drive', f'file={disk},if=none,format=raw,id=nv0',
            '-device', 'nvme,drive=nv0,serial=boaros,addr=3']
if args.arch == 'riscv':
    command += ['-global', 'virtio-mmio.force-legacy=false']
if args.fs_batch:
    command += ['-trace', f'enable=pci_nvme_mmio_doorbell_sq,file={work / "doorbells.log"}']
log = work / 'guest.log'
(work / 'command.txt').write_text('\n'.join(command) + '\n')
harness.run_logged(command, log, timeout=45)
output = log.read_text()
root_success = (profile.root_success(output, 0) if profile else
                aarch64_pci_root_success(output, args.cpus, require_pin_irq=args.msix_cpu is None))
if ('NVME ALL PASS' not in output or not root_success
        or (args.uring and 'NVME URING PASS' not in output)):
    raise RuntimeError(f'incomplete NVMe test or root cleanup: {log}')

its = {(int(bdf, 16), int(event)): int(cpu) for bdf, event, cpu, count in re.findall(
    r'AArch64 ITS BDF (0x[0-9a-f]+) event=(\d+) CPU (\d+) interrupts=(0x[0-9a-f]+)', output)
    if int(count, 16)}
if args.msix_cpu is not None:
    expected = {(0x18, 0): args.msix_cpu}
    if args.pci_root:
        expected[0x38, 0] = 1 % args.cpus
    if its != expected:
        raise RuntimeError(f'expected PCI message interrupts {expected}, got {its}: {log}')
if args.msi_off:
    pin = re.search(r'AArch64 PCI interrupts=(0x[0-9a-f]+)', output)
    if its or not pin or not int(pin.group(1), 16):
        raise RuntimeError(f'expected NVMe pin interrupts with MSI disabled: {log}')

if args.fs_batch:
    tails = [int(value) for value in re.findall(r'sqid 1 new_tail (\d+)', (work / 'doorbells.log').read_text())]
    if not any((tail - previous) % 32 > 1 for previous, tail in zip([0] + tails, tails)):
        raise RuntimeError(f'NVMe filesystem run never batched a submission: {work / "doorbells.log"}')
    harness.run_logged(['e2fsck', '-fn', str(disk)], work / 'nvme-fsck.log', timeout=30)
else:
    with disk.open('rb') as stream:
        for i in (0, 31, 71):
            stream.seek(i * 16384)
            expected = bytes((17 * i + j // 4096 + 31 * j) & 0xff for j in range(16384))
            if stream.read(16384) != expected:
                raise RuntimeError(f'wrong persisted data after NVMe flush: {disk}')
        if args.uring:
            stream.seek(4096 * 512)
            if stream.read(1024) != b'\x2b' * 1024:
                raise RuntimeError(f'wrong persisted command data: {disk}')
harness.run_logged(['e2fsck', '-fn', str(root)], work / 'fsck.log', timeout=30)
root.unlink()
disk.unlink()
print(f'PASS NVMe {args.arch}, cpus={args.cpus}: {log}')
