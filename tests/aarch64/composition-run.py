#!/usr/bin/env python3
"""Run the shared user-SMP composition workload on BoarOS and fixed AArch64 Linux."""

import argparse
import json
from pathlib import Path
import shutil
import sys
import tempfile

from abi import harness, linux_reference, run_guest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'smp'))
from composition import (DELETE_SUPPORT, SCENES, SQLITE_MARKERS, executable_identity,
                         prepare_fixture, prepare_reboot, validate_functional, validate_sqlite)
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from arch_profiles import aarch64_user_cpu_records


def run_profile(args, output, kernels, scene, cpus, memory):
    entry = 1 if memory == '512M' else 2
    group = output / f'{scene}-{memory}-{cpus}cpu'
    group.mkdir()
    program = args.inputs / 'supervisor'
    sqlite = scene in SQLITE_MARKERS
    workload = args.inputs / scene if sqlite else program
    seed, snapshot, _, support = prepare_fixture(group, scene, program, workload,
        {name: args.inputs / name for name in DELETE_SUPPORT},
        args.loader if scene == 'sqlite-delete' else None, '/lib/ld-musl-aarch64.so.1')
    (group / 'inputs.json').write_text(json.dumps({
        'fixture_sha256': harness.digest(seed), 'workload_sha256': harness.digest(snapshot),
        'support_sha256': {name: harness.digest(path) for name, path in support.items()},
    }, indent=2) + '\n')

    for target, kernel in kernels.items():
        folder = group / target
        folder.mkdir()
        disk = folder / 'guest.img'
        shutil.copyfile(seed, disk)
        linux = target == 'linux'
        for phase in ('initial', 'reboot') if sqlite else ('initial',):
            if scene == 'sqlite-delete' and phase == 'reboot':
                prepare_reboot(disk, folder, support['sqlite-cli-init'])
            log = folder / f'{phase}.log'
            try:
                text = run_guest(args.qemu, kernel, disk, cpus, memory, entry, linux, log,
                                 rtc=None, minimum_rtc_irqs=0, cpu=args.cpu, gic_version=args.gic_version,
                                 init='/composition-supervisor', timeout=90)
                cases = validate_functional(text, sqlite, scene == 'wait', scene == 'cpu-clock')
                if cpus > 2:
                    marker = f'AArch64 composition shared mapping CPUs=0x{(1 << cpus) - 1:x}'
                    if text.splitlines().count(marker) != 1:
                        raise RuntimeError('shared mapping checks did not run on every CPU')
                if sqlite:
                    validate_sqlite(text, scene, phase)
                if linux:
                    harness.run_logged(['e2fsck', '-fn', str(disk)], log.with_suffix('.fsck.log'))
                else:
                    records = aarch64_user_cpu_records(text, cpus)
                    if any(not all(values[:4]) for values in records.values()):
                        raise RuntimeError('a CPU did not execute user traps, returns, IRQs and syscalls')
            except (OSError, RuntimeError, ValueError) as error:
                raise RuntimeError(f'{scene}/{target}/{phase} {memory}/{cpus}: {error}. See {log}') from error
            yield {'scene': scene, 'target': target, 'phase': phase, 'memory': memory,
                   'cpus': cpus, 'entry_el': entry, 'cases': cases, 'log': str(log.relative_to(output))}
            print(f'composition {scene}/{target}/{phase} {memory}/{cpus}: '
                  f'{len(cases)} checks, normal shutdown and clean disk', flush=True)
        disk.unlink()
    seed.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('inputs', 'kernel', 'linux-build', 'loader'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--qemu', default='qemu-system-aarch64')
    parser.add_argument('--cross', default='aarch64-linux-gnu-')
    parser.add_argument('--cpu', default='cortex-a57')
    parser.add_argument('--gic-version', type=int, choices=(2, 3), default=2)
    parser.add_argument('--memory', choices=('512M', '1G'), action='append')
    parser.add_argument('--cpus', type=int, choices=(1, 2, 4, 8), action='append')
    parser.add_argument('--scene', choices=SCENES, action='append')
    args = parser.parse_args()

    linux, linux_identity = linux_reference(args.linux_build, args.cross)
    output = Path(tempfile.mkdtemp(prefix='run-', dir=args.inputs)).resolve()
    print(f'AArch64 composition evidence: {output}', flush=True)
    kernels = {'linux': linux, 'boaros': args.kernel}
    report = {'status': 'running', 'runs': [], 'cpu': args.cpu, 'gic_version': args.gic_version,
              'linux': linux_identity, 'qemu': executable_identity(args.qemu),
              'kernels_sha256': {target: harness.digest(kernel) for target, kernel in kernels.items()},
              'supervisor_sha256': harness.digest(args.inputs / 'supervisor')}
    try:
        for scene in args.scene or SCENES:
            for memory in args.memory or ('512M', '1G'):
                for cpus in args.cpus or (1, 2, 4, 8):
                    report['runs'].extend(run_profile(args, output, kernels, scene, cpus, memory))
        report['status'] = 'passed'
    except (OSError, RuntimeError, ValueError) as error:
        report.update(status='failed', error=str(error))
        raise SystemExit(str(error)) from error
    finally:
        (output / 'report.json').write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
