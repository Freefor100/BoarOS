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
from arch_profiles import AARCH64_SMMUV3_EVENTS, PROFILES, aarch64_pci_root_success, aarch64_verify_smmuv3
import harness

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--arch', choices=(*PROFILES, 'aarch64'), default='riscv')
parser.add_argument('--cpus', type=int, default=1)
parser.add_argument('--kernel', type=Path, required=True)
parser.add_argument('--program', type=Path, required=True)
parser.add_argument('--qemu')
parser.add_argument('--pci-root', action='store_true', help='use AArch64 VirtIO PCI for the root disk')
parser.add_argument('--smmuv3', action='store_true', help='require AArch64 PCI DMA through the SMMUv3')
parser.add_argument('--gic-version', choices=(2, 3), type=int, default=2)
parser.add_argument('--msix', action='store_true', help='require NVMe PCI message interrupt delivery')
parser.add_argument('--multi-queue', action='store_true', help='request multiple BoarOS NVMe data queues at boot')
parser.add_argument('--msi-off', action='store_true', help='disable MSI and require NVMe pin interrupt delivery')
parser.add_argument('--max-io-queues', type=int, help='limit the emulated controller I/O queue pairs')
parser.add_argument('--msix-vectors', type=int, help='limit the emulated controller MSI-X table')
parser.add_argument('--queue-test', action='store_true', help='verify I/O and persistence from all guest CPUs')
parser.add_argument('--timeout-reset', action='store_true', help='delay completions and verify reset of two active queues')
parser.add_argument('--uring', action='store_true')
parser.add_argument('--fs-batch', action='store_true',
                    help='exercise cold reads and journal writeback on the NVMe namespace')
args = parser.parse_args()
profile = PROFILES.get(args.arch)
if args.pci_root and profile:
    parser.error('--pci-root is an AArch64 profile option')
if args.smmuv3 and profile:
    parser.error('--smmuv3 is an AArch64 profile option')
if not profile and (args.msix or args.msi_off) and args.gic_version != 3:
    parser.error('AArch64 NVMe message interrupt checks require GICv3')
if args.msi_off and profile:
    parser.error('--msi-off selects the AArch64 pin-interrupt check')
if args.msix and args.msi_off:
    parser.error('cannot require MSI-X with message interrupts disabled')
if args.queue_test and (not args.msix or args.fs_batch):
    parser.error('per-CPU queue checks require the raw MSI-X workload')
if args.timeout_reset and (not args.msix or not args.multi_queue or args.cpus != 2
                           or args.queue_test or args.fs_batch or args.uring):
    parser.error('the timeout reset check requires two CPUs, MSI-X and explicit multi-queue mode')
if any(value is not None and value < 1 for value in (args.max_io_queues, args.msix_vectors)):
    parser.error('controller limits must be positive')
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
    if args.arch == 'riscv' and args.msix:
        command[command.index('-machine') + 1] += ',aia=aplic-imsic'
    block = profile.block('modern')
else:
    machine = f'virt,gic-version={args.gic_version}'
    if args.smmuv3:
        machine += ',iommu=smmuv3'
    if args.cpus > 1:
        machine += ',virtualization=on'
    if args.msi_off:
        machine += ',msi=off'
    command = [qemu, '-machine', machine, '-cpu', 'cortex-a57', '-smp', str(args.cpus),
               '-m', '1G' if args.cpus > 1 else '512M', '-kernel', str(args.kernel.resolve()),
               '-nographic', '-no-reboot', '-global', 'virtio-mmio.force-legacy=off']
    block = ('virtio-blk-pci,drive=root,addr=7,disable-legacy=on' if args.pci_root else
             'virtio-blk-device,drive=root')
    if args.smmuv3 and args.pci_root:
        block += ',iommu_platform=on'
# Keep root disk routing fixed while varying the separate NVMe controller.
block += ',num-queues=1'
if args.multi_queue:
    command += ['-append', 'boaros.nvme_multiqueue=1']
nvme = 'nvme,drive=nv0,serial=boaros,addr=3'
if args.max_io_queues is not None:
    nvme += f',max_ioqpairs={args.max_io_queues}'
if args.msix_vectors is not None:
    nvme += f',msix_qsize={args.msix_vectors}'
drive = f'file={disk},if=none,format=raw,id=nv0'
if args.timeout_reset:
    drive += ',iops_rd=1'
command += ['-net', 'none',
            '-drive', f'file={root},if=none,format=raw,id=root',
            '-device', block,
            '-drive', drive,
            '-device', nvme]
if args.arch == 'riscv':
    command += ['-global', 'virtio-mmio.force-legacy=false']
events = []
if args.msix:
    events.append('pci_nvme_create_cq')
if args.queue_test or args.timeout_reset:
    events.append('pci_nvme_io_cmd')
if args.timeout_reset:
    events.append('pci_nvme_mmio_cfg')
if args.fs_batch:
    events.append('pci_nvme_mmio_doorbell_sq')
if args.smmuv3:
    events += AARCH64_SMMUV3_EVENTS
trace = work / 'queues.log'
if events:
    trace_events = work / 'trace-events'
    trace_events.write_text('\n'.join(events) + '\n')
    command += ['-trace', f'events={trace_events},file={trace}']
log = work / 'guest.log'
(work / 'command.txt').write_text('\n'.join(command) + '\n')
harness.run_logged(command, log, timeout=45)
output = log.read_text()
if args.smmuv3:
    requesters = {0x18, 0x38} if args.pci_root else {0x18}
    aarch64_verify_smmuv3(output, trace, requesters, require_doorbell=args.msix,
                          isolated_devices=len(requesters))
root_success = (profile.root_success(output, 0) if profile else
                aarch64_pci_root_success(output, args.cpus, require_pin_irq=not args.msix))
success = 'NVME RESET PASS' if args.timeout_reset else 'NVME ALL PASS'
if (success not in output or not root_success
        or (args.uring and 'NVME URING PASS' not in output)):
    raise RuntimeError(f'incomplete NVMe test or root cleanup: {log}')

routes = {(int(bdf, 16), int(event)): int(cpu) for bdf, event, cpu, count in re.findall(
    r'(?:AArch64 ITS|PCI MSI-X) BDF (0x[0-9a-f]+) event=(\d+) CPU (\d+) interrupts=(0x[0-9a-f]+)', output)
    if int(count, 16)}
if args.msix:
    traces = trace.read_text()
    queues = 1
    if args.multi_queue:
        queues = min(args.cpus, args.max_io_queues or args.cpus,
                     max(1, args.msix_vectors - 1) if args.msix_vectors else args.cpus)
    shared = args.msix_vectors == 1
    created = {int(queue): int(vector) for queue, vector in re.findall(r'cqid=(\d+),.*vector=(\d+).*ien=1', traces)}
    if created != {i: 0 if shared else i for i in range(1, queues + 1)}:
        raise RuntimeError(f'wrong NVMe queue/vector assignment {created}: {trace}')
    expected = {(0x18, 0): 0 if profile or not shared or args.pci_root else 1 % args.cpus}
    if args.pci_root:
        expected[0x38, 0] = 1 % args.cpus
    if args.arch == 'loongarch':
        expected[0x08, 0] = 0  # The VirtIO PCI root has its own vector.
    if not shared:
        targets = min(4, args.cpus) if args.arch == 'loongarch' else args.cpus
        data_irqs = {(0x18, i): (i - 1) % targets for i in range(1, queues + 1)}
        if not data_irqs.keys() & routes.keys():
            raise RuntimeError(f'no NVMe I/O message interrupts: {log}')
        if args.queue_test:
            expected.update(data_irqs)
        else:
            expected.update({route: cpu for route, cpu in data_irqs.items() if route in routes})
    if routes != expected:
        raise RuntimeError(f'expected PCI message interrupts {expected}, got {routes}: {log}')
    if args.queue_test:
        workers = {int(cpu) for cpu in re.findall(r'^NVME QUEUE CPU (\d+) PASS$', output, re.M)}
        activity = {int(queue) for queue in re.findall(r' sqid (\d+) opc ', traces)}
        if workers != set(range(args.cpus)) or activity != set(created):
            raise RuntimeError(f'missing per-CPU NVMe queue activity: {log}')
if args.msi_off:
    pin = re.search(r'AArch64 PCI interrupts=(0x[0-9a-f]+)', output)
    if routes or not pin or not int(pin.group(1), 16):
        raise RuntimeError(f'expected NVMe pin interrupts with MSI disabled: {log}')

if args.timeout_reset:
    io = list(re.finditer(r'pci_nvme_io_cmd .* sqid (\d+) opc 0x2', traces))
    configs = list(re.finditer(r'pci_nvme_mmio_cfg .* config=(0x[0-9a-f]+)', traces))
    if (len(io) != 3 or int(io[0][1]) != 1 or {int(entry[1]) for entry in io[1:]} != {1, 2}
            or len(configs) != 2 or not int(configs[0][1], 16) & 1 or int(configs[1][1], 16) & 1
            or not configs[0].end() < io[0].start() < io[-1].end() < configs[1].start()):
        raise RuntimeError(f'expected one reset after submissions on both data queues: {trace}')
elif args.fs_batch:
    last_tail = {}
    batched = False
    for queue, tail in re.findall(r'sqid ([1-9]\d*) new_tail (\d+)', trace.read_text()):
        tail = int(tail)
        batched |= (tail - last_tail.get(queue, 0)) % 32 > 1
        last_tail[queue] = tail
    if not batched:
        raise RuntimeError(f'NVMe filesystem run never batched a submission: {trace}')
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
        if args.queue_test:
            stream.seek(4 * 1024 * 1024)
            for cpu in range(args.cpus):
                for block in range(64):
                    expected = bytes([(1 + 17 * cpu + 3 * block) & 0xff]) * 4096
                    if stream.read(4096) != expected:
                        raise RuntimeError(f'wrong persisted data for CPU {cpu}, block {block}: {disk}')
harness.run_logged(['e2fsck', '-fn', str(root)], work / 'fsck.log', timeout=30)
root.unlink()
disk.unlink()
policy = 'explicit multi-queue' if args.multi_queue else 'default'
delivery = f', {policy}, data queues={queues}' if args.msix else ''
print(f'PASS NVMe {args.arch}, cpus={args.cpus}{delivery}: {log}')
