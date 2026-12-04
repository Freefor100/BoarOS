#!/usr/bin/env python3
"""Run the shared native user-SMP suite and the Arm instruction sync probe."""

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


def run(qemu, kernel, program, work, cpus, memory, entry, code_sync=False):
    work.mkdir()
    tree = work / 'tree'
    tree.mkdir()
    init = tree / 'init'
    shutil.copyfile(program, init)
    init.chmod(0o755)
    disk = work / 'root.img'
    with disk.open('wb') as stream:
        stream.truncate(64 * 1024 * 1024)
    subprocess.run(['mkfs.ext4', '-q', '-F', '-b', '4096', '-d', str(tree), str(disk)], check=True)
    shutil.rmtree(tree)
    machine = 'virt,gic-version=2' + (',virtualization=on' if entry == 2 else '')
    command = [qemu, '-machine', machine, '-cpu', 'cortex-a57', '-smp', str(cpus), '-m', memory,
               '-kernel', str(kernel), '-nographic', '-no-reboot', '-nic', 'none',
               '-global', 'virtio-mmio.force-legacy=off',
               '-drive', f'if=none,id=root,format=raw,file={disk}', '-device', 'virtio-blk-device,drive=root']
    log = work / 'guest.log'
    try:
        with log.open('wb') as out:
            subprocess.run(command, check=True, timeout=90, stdin=subprocess.DEVNULL,
                           stdout=out, stderr=subprocess.STDOUT)
        output = log.read_text(errors='replace')
        if f'entry EL{entry}' not in output or f'AArch64 SMP online={cpus}\n' not in output or \
                'AArch64 secondary CPUs parked\n' not in output or 'AArch64 root and device owners released\n' not in output:
            raise RuntimeError('CPU topology or root shutdown markers missing')
        if ' FAIL' in output or 'AArch64 boot exception:' in output or 'AArch64 root cleanup failed' in output:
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
            results(output, cpus)
            if any(not all(values[:4]) for values in cpus_seen.values()):
                raise RuntimeError('a CPU did not observe user traps, returns, IRQs and syscalls')
            description = 'all 13 native user-SMP cases and per-CPU execution'
        with (work / 'fsck.log').open('wb') as out:
            subprocess.run(['e2fsck', '-fn', str(disk)], check=True, stdout=out, stderr=subprocess.STDOUT)
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        raise SystemExit(f'AArch64 {work.name} failed: {error}. See {log}') from error
    disk.unlink()
    print(f'AArch64 {work.name}: {description} PASS', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--program', type=Path, required=True)
    parser.add_argument('--code-sync', type=Path, required=True)
    parser.add_argument('--qemu', required=True)
    args = parser.parse_args()
    output = Path(tempfile.mkdtemp(prefix='run-', dir=args.program.parent))
    print(f'AArch64 user-SMP logs: {output}', flush=True)
    for cpus, memory, entry in ((2, '512M', 1), (4, '1G', 2), (8, '1G', 1)):
        run(args.qemu, args.kernel, args.program, output / f'{cpus}cpu-el{entry}', cpus, memory, entry)
    run(args.qemu, args.kernel, args.code_sync, output / 'code-sync', 2, '512M', 2, code_sync=True)


if __name__ == '__main__':
    main()
