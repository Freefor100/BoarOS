#!/usr/bin/env python3
"""Run the shared VirtIO entropy lifecycle checks on AArch64 QEMU virt."""

import argparse
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'userland'))
from rng import run


class AArch64Profile:
    name = 'aarch64'

    def boot(self, qemu, image, memory):
        machine = 'virt,gic-version=2'
        if memory == '1G':
            machine += ',virtualization=on'
        return [qemu, '-machine', machine, '-cpu', 'cortex-a57', '-smp', '1', '-m', memory,
                '-kernel', str(image), '-nographic', '-no-reboot', '-global', 'virtio-mmio.force-legacy=off']

    def block(self, transport):
        return 'virtio-blk-device,drive=root,bus=virtio-mmio-bus.0'

    def rng(self):
        return 'virtio-rng-device,rng=entropy,bus=virtio-mmio-bus.5'

    def root_success(self, text, status):
        return (f'AArch64 PID 1 exit status=0x{status:016x}' in text and
                'AArch64 PID 1 exited, reason=0x0000000000000001' in text and
                'AArch64 root and device owners released' in text and
                'AArch64 root cleanup failed' not in text)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--program', type=Path, required=True)
    parser.add_argument('--qemu', required=True)
    args = parser.parse_args()
    args.output = Path(tempfile.mkdtemp(prefix='rng-lifecycle.', dir=args.program.parent))
    args.force_device = False
    args.timeout = 30
    profile = AArch64Profile()
    for memory in ('512M', '1G'):
        for mode in ('n', 'a', 'd', 's'):
            args.marker = (['AArch64 VirtIO RNG bytes=0x0000000000000000',
                            'AArch64 VirtIO RNG timeouts=0x0000000000000000'] if mode == 's' else [])
            run(args, profile, 'BoarOS', memory, 'modern', mode)
    print(f'AArch64 RNG results and input identities: {args.output}')


if __name__ == '__main__':
    main()
