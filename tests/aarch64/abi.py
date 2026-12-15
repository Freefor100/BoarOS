#!/usr/bin/env python3
"""Compare identical native AArch64 syscall probes on BoarOS and fixed Linux."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'diff-abi'))
import harness

CONFIG = HERE / 'linux-abi.config'
PROFILES = ((1, '512M', 1), (2, '1G', 2))


def linux_inputs(cross, config):
    source = harness.ROOT / 'references/linux'
    url, revision = harness.source_info()
    git = ['git', '-C', str(source)]
    if (harness.output(git + ['rev-parse', 'HEAD']) != revision or
            harness.output(git + ['remote', 'get-url', 'origin']) != url or
            harness.output(git + ['status', '--porcelain'])):
        raise RuntimeError('AArch64 Linux source differs from its pinned revision or origin')
    tools = {}
    for name in (cross + 'gcc', cross + 'as', cross + 'ld'):
        path = shutil.which(name)
        if not path:
            raise RuntimeError(f'Linux reference build tool missing: {name}')
        tools[name] = harness.digest(path)
    return {'arch': 'arm64', 'source': [url, revision], 'config': hashlib.sha256(config).hexdigest(),
            'tools': tools}


def linux_reference(directory, cross, prepare=False, sme=False, *, extra_config=None):
    directory = directory.resolve()
    metadata = directory / 'identity.json'
    image = directory / 'arch/arm64/boot/Image'
    config = directory / '.config'
    config_input = CONFIG.read_bytes()
    if sme:
        config_input += b'\nCONFIG_ARM64_SME=y\n'
    extra_settings = extra_config.read_bytes() if extra_config else b''
    config_input += extra_settings
    inputs = linux_inputs(cross, config_input)
    if metadata.is_file():
        saved = json.loads(metadata.read_text())
        if saved['inputs'] == inputs:
            if saved['image_sha256'] != harness.digest(image) or saved['config_sha256'] != harness.digest(config):
                raise RuntimeError(f'AArch64 Linux cache integrity failure: {directory}')
            return image, saved
    if not prepare:
        raise RuntimeError('run prepare-aarch64-abi-linux for the pinned reference')
    directory.mkdir(parents=True, exist_ok=True)
    command = ['make', '-C', str(harness.ROOT / 'references/linux'), 'O=' + str(directory),
               'ARCH=arm64', 'CROSS_COMPILE=' + cross, 'HOSTCC=gcc', 'KBUILD_BUILD_USER=boaros',
               'KBUILD_BUILD_HOST=diff-abi', 'KBUILD_BUILD_TIMESTAMP=2026-01-01 00:00:00 UTC']
    allconfig = directory / 'all.config'
    allconfig.write_bytes(config_input)
    env = {**os.environ, 'KCONFIG_ALLCONFIG': str(allconfig)}
    with (directory / 'configure.log').open('w') as out:
        subprocess.run(command + ['allnoconfig'], env=env, check=True, stdout=out, stderr=subprocess.STDOUT)
    required = {'CONFIG_ARM64_4K_PAGES=y', 'CONFIG_ARM64_VA_BITS=39', 'CONFIG_SMP=y', 'CONFIG_NR_CPUS=8',
                'CONFIG_ARM64_SVE=y', 'CONFIG_COREDUMP=y', 'CONFIG_ELF_CORE=y', 'CONFIG_RSEQ=y',
                '# CONFIG_NUMA is not set', 'CONFIG_FUTEX=y', 'CONFIG_FILE_LOCKING=y',
                'CONFIG_SERIAL_AMBA_PL011_CONSOLE=y', 'CONFIG_UNIX98_PTYS=y',
                'CONFIG_RTC_DRV_PL031=y', 'CONFIG_RTC_HCTOSYS=y', 'CONFIG_RTC_INTF_DEV=y',
                'CONFIG_EXT4_FS=y', 'CONFIG_VIRTIO_MMIO=y', 'CONFIG_CROSS_MEMORY_ATTACH=y',
                'CONFIG_HUGETLBFS=y', 'CONFIG_PROC_SYSCTL=y', 'CONFIG_SECRETMEM=y',
                'CONFIG_ADVISE_SYSCALLS=y', 'CONFIG_ARM64_TAGGED_ADDR_ABI=y', 'CONFIG_ARM64_MTE=y',
                'CONFIG_IO_URING=y', 'CONFIG_USERFAULTFD=y', 'CONFIG_ARM64_GCS=y'}
    if sme:
        required.add('CONFIG_ARM64_SME=y')
    required.update(line for line in extra_settings.decode().splitlines()
                    if line.startswith('CONFIG_') and line.endswith('=y'))
    if missing := required - set(config.read_text().splitlines()):
        raise RuntimeError(f'Linux configuration missing {sorted(missing)}')
    jobs = os.environ.get('DIFF_JOBS', str(min(os.cpu_count() or 1, 12)))
    harness.run_logged(command + ['-j' + jobs, 'Image'], directory / 'build.log')
    saved = {'inputs': inputs, 'image_sha256': harness.digest(image), 'config_sha256': harness.digest(config)}
    metadata.write_text(json.dumps(saved, indent=2) + '\n')
    return image, saved


def run_guest(qemu, kernel, disk, cpus, memory, entry, linux, log, *, rtc, minimum_rtc_irqs,
              cpu='cortex-a57', gic_version=2, icount=False, mte=False, init='/init', timeout=45):
    machine = f'virt,gic-version={gic_version}' + (',virtualization=on' if entry == 2 else '')
    if mte:
        machine += ',mte=on'
    command = [qemu, '-machine', machine, '-cpu', cpu, '-smp', str(cpus), '-m', memory,
               '-kernel', str(kernel), '-nographic', '-no-reboot', '-nic', 'none',
               '-global', 'virtio-mmio.force-legacy=off', '-object', 'rng-random,id=entropy,filename=/dev/urandom',
               '-device', 'virtio-rng-device,rng=entropy', '-drive', f'file={disk},if=none,format=raw,id=root',
               '-device', 'virtio-blk-device,drive=root']
    if rtc:
        command += ['-rtc', rtc]
    if icount:
        command += ['-accel', 'tcg,thread=single', '-icount', 'shift=0,align=off,sleep=off']
    if linux:
        command += ['-append', f'root=/dev/vda rw rootwait console=ttyAMA0 init={init} loglevel=7 panic=-1']
    log.with_suffix('.command.json').write_text(json.dumps(command, indent=2) + '\n')
    harness.run_logged(command, log, timeout=timeout)
    output = log.read_text(errors='replace')
    if linux:
        if 'Kernel panic' in output or 'Power down' not in output:
            raise RuntimeError(f'Linux did not finish a normal poweroff: {log}')
        if not re.search(rf'Brought up \d+ nodes?, {cpus} CPUs?\b', output):
            raise RuntimeError(f'Linux did not bring up {cpus} CPUs: {log}')
    else:
        exits = re.findall(r'AArch64 PID 1 exited, reason=(0x[\da-f]+)\n'
                           r'AArch64 PID 1 exit status=(0x[\da-f]+)', output)
        if (len(exits) != 1 or tuple(int(value, 16) for value in exits[0]) not in ((1, 0), (1, 42), (4, 9)) or
                'AArch64 root and device owners released' not in output or 'AArch64 boot exception' in output or
                f'entry EL{entry}' not in output or f'AArch64 GICv{gic_version}\n' not in output or
                (cpus > 1 and (f'AArch64 SMP online={cpus}\n' not in output or
                               'AArch64 secondary CPUs parked' not in output))):
            raise RuntimeError(f'BoarOS did not finish a normal poweroff: {log}')
        if minimum_rtc_irqs:
            irqs = re.findall(r'AArch64 PL031 alarm interrupts=(0x[\da-f]+)', output)
            if len(irqs) != 1 or int(irqs[0], 16) < minimum_rtc_irqs:
                raise RuntimeError(f'BoarOS did not service the expected PL031 interrupts: {log}')
        harness.run_logged(['e2fsck', '-fn', str(disk)], log.with_suffix('.fsck.log'))
    return output


def compare_profile(source, manifest, cases, linux, boaros):
    """Keep the actual differential intact, including verified version differences."""
    same, delta = harness.compare(linux, boaros)
    # Upstream 675308db518e validates flags on empty paths. Our pinned
    # pre-fix reference accepts the flags on a valid descriptor instead.
    if (source != ['https://github.com/torvalds/linux.git', 'f4cdf7ca9a1fdcca413157df19753f388a5a224e'] or
            manifest.resolve() != HERE.parent / 'diff-abi' / 'path-cases.txt'):
        return same, delta, f'{len(cases)} ABI records match Linux'

    case = 'path.stat-empty-unknown-flags'
    if cases.count(case) != 1 or len(linux) != len(cases) or len(boaros) != len(cases):
        return False, delta + f'expected exactly one {case} in a complete path suite\n', ''
    row = cases.index(case)
    old = f'{case} 0 0 -1 -1 0 -\n'
    new = f'{case} -22 22 -1 -1 0 -\n'
    if linux[row] != old or boaros[row] != new:
        return False, delta + f'expected pinned Linux: {old}expected BoarOS: {new}', ''
    same = linux[:row] == boaros[:row] and linux[row + 1:] == boaros[row + 1:]
    return same, delta, (f'{len(cases) - 1} ABI records match Linux; '
                         f'{case} verified: pinned Linux 0, BoarOS -EINVAL')


def compare_profiles(args, linux, identity):
    args.output.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=args.program.name + '-', dir=args.output)).resolve()
    inputs = {'linux': linux, 'boaros-up': args.kernel, 'boaros-smp': args.smp_kernel, 'program': args.program,
              'cases.txt': args.manifest}
    for name, source in inputs.items():
        shutil.copyfile(source, work / name)
    seed = harness.fixture(work, work / 'program')
    metadata = {'linux_identity': identity, 'qemu': harness.output([args.qemu, '--version']),
                'qemu_sha256': harness.digest(shutil.which(args.qemu) or args.qemu),
                'cpu': args.cpu, 'gic_version': args.gic_version, 'icount': args.icount, 'mte': args.mte,
                'fixture_sha256': harness.digest(seed),
                'inputs': {name: harness.digest(work / name) for name in inputs}}
    (work / 'inputs.json').write_text(json.dumps(metadata, indent=2) + '\n')
    expected = [line for line in (work / 'cases.txt').read_text().splitlines()
                if line and not line.startswith('#')]
    errors = []
    print(f'AArch64 ABI evidence: {work}', flush=True)
    for cpus, memory, entry in PROFILES:
        profile = work / f'{cpus}cpu-el{entry}'
        profile.mkdir()
        normalized = {}
        for platform, kernel in (('linux', 'linux'), ('boaros', 'boaros-up' if cpus == 1 else 'boaros-smp')):
            disk = profile / (platform + '.img')
            shutil.copyfile(seed, disk)
            log = profile / (platform + '.log')
            try:
                output = run_guest(args.qemu, work / kernel, disk, cpus, memory, entry, platform == 'linux', log,
                                   rtc=args.rtc, minimum_rtc_irqs=args.minimum_rtc_irqs, cpu=args.cpu,
                                   gic_version=args.gic_version, icount=args.icount, mte=args.mte, timeout=args.timeout)
                normalized[platform] = harness.normalize(output, expected)
                log.with_suffix('.normalized').write_text(''.join(normalized[platform]))
            except (RuntimeError, ValueError, OSError) as error:
                errors.append(f'{log}: {error}')
        if len(normalized) != 2:
            continue
        same, delta, summary = compare_profile(identity['inputs']['source'], args.manifest, expected,
                                               normalized['linux'], normalized['boaros'])
        (profile / 'results.diff').write_text(delta)
        if same:
            for platform in normalized:
                (profile / (platform + '.img')).unlink()
            print(f'AArch64 {profile.name}, {memory}: {summary}', flush=True)
        else:
            errors.append(f'ABI mismatch: {profile / "results.diff"}')
    if errors:
        raise RuntimeError('\n'.join(errors))
    seed.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--linux-build', type=Path, required=True)
    parser.add_argument('--cross', default='aarch64-linux-gnu-')
    parser.add_argument('--prepare-linux', action='store_true')
    parser.add_argument('--linux-sme', action='store_true', help='use an SME-enabled reference build')
    parser.add_argument('--extra-linux-config', type=Path, help='reference config fragment for the workload')
    parser.add_argument('--qemu', default='qemu-system-aarch64')
    parser.add_argument('--gic-version', type=int, choices=(2, 3), default=2)
    parser.add_argument('--cpu', default='cortex-a57', help='QEMU CPU model for both kernels')
    parser.add_argument('--mte', action='store_true', help='enable allocation-tag memory on both guests')
    parser.add_argument('--icount', action='store_true', help='Enable precise QEMU simulated instruction counting')
    parser.add_argument('--rtc', help='QEMU real-time clock options')
    parser.add_argument('--minimum-rtc-irqs', type=int, default=0)
    parser.add_argument('--timeout', type=int, default=45, help='maximum seconds for each guest')
    for name in ('kernel', 'smp-kernel', 'program', 'manifest', 'output'):
        parser.add_argument('--' + name, type=Path)
    args = parser.parse_args()
    try:
        image, identity = linux_reference(args.linux_build, args.cross, prepare=args.prepare_linux,
                                          sme=args.linux_sme, extra_config=args.extra_linux_config)
        if args.prepare_linux:
            print(image)
        else:
            if not all((args.kernel, args.smp_kernel, args.program, args.manifest, args.output)):
                parser.error('comparison requires both BoarOS kernels, program, manifest and output')
            compare_profiles(args, image, identity)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
