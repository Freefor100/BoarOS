#!/usr/bin/env python3
"""Verify native AArch64 user scheduling with static or dynamic executables."""

import argparse
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'smp'))
from user import results


CPU_RECORD = re.compile(
    r'^AArch64 user CPU (\d+)\n  traps=(0x[\da-f]+)\n  returns=(0x[\da-f]+)\n'
    r'  local IRQs=(0x[\da-f]+)\n  syscalls=(0x[\da-f]+)\n  instruction requests=(0x[\da-f]+)$', re.M)
INTERPRETERS = {'musl': '/lib/ld-musl-aarch64.so.1', 'glibc': '/lib/ld-linux-aarch64.so.1'}


def run(qemu, cpu, kernel, program, work, cpus, memory, entry, gic_version, code_sync=False, runtime=None, libraries=()):
    work.mkdir()
    tree = work / 'tree'
    tree.mkdir()
    init = tree / 'init'
    shutil.copyfile(program, init)
    init.chmod(0o755)
    if libraries:
        (tree / 'lib').mkdir()
        for name, source in libraries:
            destination = tree / 'lib' / name
            shutil.copyfile(source, destination)
            if f'/lib/{name}' == INTERPRETERS[runtime]:
                destination.chmod(0o755)
    disk = work / 'root.img'
    with disk.open('wb') as stream:
        stream.truncate(64 * 1024 * 1024)
    subprocess.run(['mkfs.ext4', '-q', '-F', '-b', '4096', '-d', str(tree), str(disk)], check=True)
    shutil.rmtree(tree)
    machine = f'virt,gic-version={gic_version}' + (',virtualization=on' if entry == 2 else '')
    command = [qemu, '-machine', machine, '-cpu', cpu, '-smp', str(cpus), '-m', memory,
               '-kernel', str(kernel), '-nographic', '-no-reboot', '-nic', 'none',
               '-global', 'virtio-mmio.force-legacy=off',
               '-drive', f'if=none,id=root,format=raw,file={disk}', '-device', 'virtio-blk-device,drive=root']
    log = work / 'guest.log'
    try:
        with log.open('wb') as out:
            subprocess.run(command, check=True, timeout=90, stdin=subprocess.DEVNULL,
                           stdout=out, stderr=subprocess.STDOUT)
        output = log.read_text(errors='replace')
        if f'entry EL{entry}' not in output or f'AArch64 GICv{gic_version}\n' not in output or \
                f'AArch64 SMP online={cpus}\n' not in output or \
                'AArch64 secondary CPUs parked\n' not in output or 'AArch64 root and device owners released\n' not in output:
            raise RuntimeError('CPU topology or root shutdown markers missing')
        if (' FAIL' in output or 'AArch64 boot exception:' in output or 'AArch64 root boot failed' in output or
                'AArch64 root cleanup failed' in output):
            raise RuntimeError('guest failed')
        rows = CPU_RECORD.findall(output)
        cpus_seen = {int(row[0]): tuple(int(value, 16) for value in row[1:]) for row in rows}
        if len(rows) != cpus or set(cpus_seen) != set(range(cpus)):
            raise RuntimeError('missing or duplicate per-CPU execution reports')
        exits = re.findall(r'^AArch64 PID 1 exited, reason=(0x[\da-f]+)\n'
                           r'AArch64 PID 1 exit status=(0x[\da-f]+)$', output, re.M)
        if len(exits) != 1 or tuple(int(value, 16) for value in exits[0]) not in ((1, 0), (1, 42), (4, 9)):
            raise RuntimeError('unexpected PID 1 termination')
        if code_sync:
            if output.splitlines().count('AArch64 CODE-SYNC PASS') != 1 or not cpus_seen[0][4]:
                raise RuntimeError('missing instruction execution or remote synchronization evidence')
            description = 'live code rewrite and remote context synchronization'
        else:
            results(output, cpus, runtime is not None, f'dynamic-{runtime}-dlopen-tls')
            if any(not all(values[:4]) for values in cpus_seen.values()):
                raise RuntimeError('a CPU did not observe user traps, returns, IRQs and syscalls')
            description = (f'all 14 {runtime} dynamic cases and per-CPU execution' if runtime
                           else 'all 13 native user-SMP cases and per-CPU execution')
        with (work / 'fsck.log').open('wb') as out:
            subprocess.run(['e2fsck', '-fn', str(disk)], check=True, stdout=out, stderr=subprocess.STDOUT)
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        raise SystemExit(f'AArch64 {work.name} failed: {error}. See {log}') from error
    disk.unlink()
    print(f'AArch64 {work.name}: {description} PASS', flush=True)


def runtime_libraries(runtime, specs):
    files = {}
    for spec in specs:
        name, sep, source = spec.partition('=')
        if not sep or not name or Path(name).name != name or name in ('.', '..') or name in files:
            raise ValueError(f'expected a distinct library filename and host path, got {spec!r}')
        path = Path(source)
        if not path.is_file():
            raise ValueError(f'library unavailable: {path}')
        files[name] = path
    mandatory = {Path(INTERPRETERS[runtime]).name, 'libboaros-tls.so'}
    if runtime == 'glibc':
        mandatory |= {'libc.so.6', 'libgcc_s.so.1'}
    if missing := mandatory - files.keys():
        raise ValueError(f'{runtime} runtime missing {", ".join(sorted(missing))}')
    return files.items()


def check_elf(program, runtime, elf_type):
    headers = subprocess.check_output(['readelf', '-hlW', str(program)], text=True)
    if f'Requesting program interpreter: {INTERPRETERS[runtime]}]' not in headers or \
            not re.search(rf'^\s*Type:\s+{elf_type}\b', headers, re.M):
        raise ValueError(f'{program} must be a {runtime} {elf_type} executable with PT_INTERP')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--program', type=Path, required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--code-sync', type=Path)
    mode.add_argument('--runtime', choices=INTERPRETERS)
    parser.add_argument('--exec-program', type=Path)
    parser.add_argument('--library', action='append', default=[])
    parser.add_argument('--qemu', required=True)
    parser.add_argument('--cpu', default='cortex-a57')
    parser.add_argument('--gic-version', type=int, choices=(2, 3), default=2)
    args = parser.parse_args()
    if args.runtime:
        try:
            libraries = runtime_libraries(args.runtime, args.library)
            check_elf(args.program, args.runtime, 'DYN')
            if args.exec_program:
                check_elf(args.exec_program, args.runtime, 'EXEC')
        except (ValueError, OSError, subprocess.CalledProcessError) as error:
            parser.error(str(error))
    else:
        if args.library or args.exec_program:
            parser.error('--library and --exec-program require --runtime')
        libraries = ()
    output = Path(tempfile.mkdtemp(prefix=f'run-gicv{args.gic_version}-', dir=args.program.parent))
    print(f'AArch64 user-SMP CPU {args.cpu}, logs: {output}', flush=True)
    for cpus, memory, entry in ((2, '512M', 1), (4, '1G', 2), (8, '1G', 1)):
        run(args.qemu, args.cpu, args.kernel, args.program, output / f'{cpus}cpu-el{entry}', cpus, memory, entry, args.gic_version,
            runtime=args.runtime, libraries=libraries)
    if args.code_sync:
        run(args.qemu, args.cpu, args.kernel, args.code_sync, output / 'code-sync', 2, '512M', 2, args.gic_version, code_sync=True)
    if args.exec_program:
        run(args.qemu, args.cpu, args.kernel, args.exec_program, output / 'non-pie-2cpu-el2', 2, '512M', 2, args.gic_version,
            runtime=args.runtime, libraries=libraries)


if __name__ == '__main__':
    main()
