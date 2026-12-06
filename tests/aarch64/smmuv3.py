#!/usr/bin/env python3
"""Check real DMA grants, requester isolation and revocation with QEMU EDU."""

import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from arch_profiles import AARCH64_SMMUV3_EVENTS


def verify(trace):
    success = re.compile(r'smmuv3_translate_success .* sid=(0x[\da-f]+) iova=(0x[\da-f]+) '
                         r'translated=(0x[\da-f]+) perm=0x3 stage=2')
    granted = {8: set(), 16: set()}
    invalidations = []
    faults = []
    text = trace.read_text()
    for line in text.splitlines():
        if line.startswith(('smmuv3_translate_bypass', 'smmuv3_translate_disable')):
            raise RuntimeError(f'device bypassed translation: {line}')
        hit = success.match(line)
        if hit:
            sid, address, physical = (int(field, 16) for field in hit.groups())
            if sid not in granted or address != physical:
                raise RuntimeError(f'unexpected DMA translation: {line}')
            granted[sid].add(address)
        event = re.match(r'smmuv3_propagate_event (SMMU_EVT_\w+) sid=(0x[\da-f]+)', line)
        if event:
            faults.append((event[1], int(event[2], 16)))
        invalidate = re.match(r'smmuv3_cmdq_tlbi_s12_vmid vmid=(\d+)', line)
        if invalidate:
            invalidations.append(int(invalidate[1]))
    if len(granted[8]) != 1 or len(granted[16]) != 1 or granted[8] == granted[16]:
        raise RuntimeError(f'each requester must access precisely its own page: {granted}')
    a, = granted[8]
    b, = granted[16]
    blocked = [(int(sid), int(address, 16), reason) for sid, address, reason in re.findall(
        r'smmuv3-iommu-memory-region-(\d+)-\d+ translation failed for iova=(0x[\da-f]+) \((SMMU_EVT_\w+)\)',
        text)]
    expected = [(8, a, 'SMMU_EVT_C_BAD_STE'), (8, b, 'SMMU_EVT_F_TRANSLATION'), (8, a, 'SMMU_EVT_F_TRANSLATION')]
    if blocked != expected or faults != [(reason, sid) for sid, _, reason in expected]:
        raise RuntimeError(f'missing denial before attach, across devices, or after revoke: {blocked}')
    if invalidations != [1, 2, 1, 2]:
        raise RuntimeError(f'translation caches were not synchronized separately per domain: {invalidations}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--qemu', required=True)
    args = parser.parse_args()
    directory = Path(tempfile.mkdtemp(prefix='isolation-', dir=args.kernel.parent)).resolve()
    events = directory / 'events'
    events.write_text('\n'.join(AARCH64_SMMUV3_EVENTS) + '\n')
    print(f'AArch64 SMMUv3 isolation evidence: {directory}', flush=True)
    for entry in (1, 2):
        machine = 'virt,iommu=smmuv3,gic-version=3' + (',virtualization=on' if entry == 2 else '')
        trace = directory / f'el{entry}.trace'
        log = directory / f'el{entry}.log'
        command = [args.qemu, '-machine', machine, '-cpu', 'cortex-a57', '-m', '512M', '-smp', '1',
                   '-kernel', str(args.kernel), '-nographic', '-no-reboot', '-nic', 'none',
                   '-device', 'edu,addr=1,dma_mask=0xffffffffffffffff',
                   '-device', 'edu,addr=2,dma_mask=0xffffffffffffffff', '-trace', f'events={events},file={trace}',
                   '-d', 'guest_errors']
        with log.open('wb') as output:
            subprocess.run(command, check=True, timeout=25, stdin=subprocess.DEVNULL,
                           stdout=output, stderr=subprocess.STDOUT)
        text = log.read_text(errors='replace')
        if (f'entry EL{entry}' not in text or 'AArch64 SMMUv3 isolation and reclamation passed' not in text or
                'AArch64 SMMUv3 reported a DMA fault' not in text):
            raise RuntimeError(f'missing the guest result or fault event: {log}')
        verify(trace)
        print(f'AArch64 EL{entry}: unattached DMA, cross-device DMA and revoked DMA all denied', flush=True)


if __name__ == '__main__':
    main()
