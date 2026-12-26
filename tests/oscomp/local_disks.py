#!/usr/bin/env python3
"""Build the offline official delivery disk and independent local run copies."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import sys
import subprocess
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT / 'tests'))
from sdcard import directory as sdcard_directory

INPUTS = json.loads((HERE / 'inputs.json').read_text())


def sha(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def sync(path):
    with Path(path).open('rb') as stream:
        os.fsync(stream.fileno())


def copy_disk_image(source, destination, *, sparse=False):
    mode = 'always' if sparse else 'never'
    subprocess.run(['cp', '--reflink=never', f'--sparse={mode}', str(source), str(destination)], check=True)
    sync(destination)


def verify_target(path, arch, *, float_abis=None):
    data = Path(path).read_bytes()
    if (len(data) < 64 or data[:7] != b'\x7fELF\x02\x01\x01' or
            struct.unpack_from('<HH', data, 16) != (2, INPUTS['architectures'][arch]['elf_machine'])):
        raise RuntimeError('tool is not target ELF64 EXEC: ' + str(path))
    flags = struct.unpack_from('<I', data, 48)[0]
    actual_abi=flags & (6 if arch=='riscv' else 7)
    expected=float_abis if float_abis is not None else ((4,) if arch=='riscv' else (3,))
    if actual_abi not in expected:
        raise RuntimeError('tool has an unexpected floating-point ABI: ' + str(path))
    offset, size, count = struct.unpack_from('<Q', data, 32)[0], *struct.unpack_from('<HH', data, 54)
    if size < 56 or not count or offset + size * count > len(data):
        raise RuntimeError('invalid ELF program headers: ' + str(path))
    for index in range(count):
        entry = offset + index * size
        kind = struct.unpack_from('<I', data, entry)[0]
        if kind in (2, 3):
            raise RuntimeError('target tool must be statically linked: ' + str(path))
        if kind == 1 and arch == 'loongarch':
            file_offset, address = struct.unpack_from('<QQ', data, entry + 8)
            alignment = struct.unpack_from('<Q', data, entry + 48)[0]
            if alignment < 16384 or (address - file_offset) % 16384:
                raise RuntimeError('LA load segment must support 16 KiB pages: ' + str(path))


def extract_source(archive, directory):
    subprocess.run(['tar', '-xf', ROOT / archive, '-C', directory], check=True)


def fixed_source(work):
    facts = INPUTS['e2fsprogs']
    extract_source(facts['archive'], work)
    source = work / ('e2fsprogs-' + facts['version'])
    for name in ('portability_patch', 'debugfs_patch'):
        subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', ROOT / facts[name]],
                       cwd=source, check=True)
    return source


def run_logged(command, cwd, log, environment=None):
    try:
        with log.open('ab') as stream:
            subprocess.run(command, cwd=cwd, env=environment, stdout=stream,
                           stderr=subprocess.STDOUT, check=True)
    except subprocess.CalledProcessError:
        with log.open('rb') as stream:
            stream.seek(max(0, log.stat().st_size - 8192))
            print(stream.read().decode(errors='replace'), file=sys.stderr)
        raise


def build_ltp_tools(work, arch, target, environment, host):
    recipes = {
        'file': (['--disable-shared', '--disable-zlib', '--disable-bzlib', '--disable-xzlib',
                  '--disable-zstdlib', '--disable-lzlib', '--disable-libseccomp'],
                 ['src/file'] if host else ['src/file', 'magic/magic.mgc']),
    }
    if host:
        recipes.update({
            'coreutils': (['--disable-nls', '--disable-acl', '--disable-libcap',
                       '--without-gmp', '--without-openssl', '--without-selinux'],
                       ['src/stat', 'src/df', 'src/date']),
            'binutils': (['--disable-gas', '--disable-ld', '--disable-gold', '--disable-gprof',
                          '--disable-gprofng', '--disable-gdb', '--disable-sim', '--disable-nls',
                          '--disable-werror', '--disable-shared', '--without-zstd'],
                         ['binutils/ar', 'binutils/nm-new', 'binutils/readelf']),
            'gawk': (['--disable-extensions', '--disable-nls', '--without-readline', '--without-mpfr'],
                     ['gawk']),
            'iproute2': ([], ['misc/ss']),
            'shadow': (['--disable-nls', '--disable-shared', '--disable-man', '--disable-logind',
                        '--disable-subordinate-ids', '--without-libpam', '--without-audit',
                        '--without-selinux', '--without-acl', '--without-attr', '--without-nscd',
                        '--without-sssd', '--without-libbsd'],
                       ['src/useradd', 'src/userdel', 'src/groupdel']),
        })
    if arch == 'loongarch':
        recipes['dash'] = ([], ['src/dash'])
    for package, (options, programs) in recipes.items():
        facts = INPUTS[package]
        source = work / facts['source']
        build = target / facts['source']
        if not source.is_dir():
            extract_source(facts['archive'], work)
        product_names = {'nm-new': 'nm', 'gawk': 'awk'}
        if package == 'iproute2':
            shutil.copytree(source, build)
            shutil.copy2(ROOT / facts['parser'], build / 'misc/ssfilter.tab.c')
        else:
            build.mkdir()
        log = build / 'build.log'
        print('Building LTP tools:', arch, package, flush=True)
        tool_env = dict(environment, FORCE_UNSAFE_CONFIGURE='1', CC_FOR_BUILD='/usr/bin/cc')
        if package == 'iproute2':
            run_logged([build / 'configure'], build, log, tool_env)
        else:
            run_logged([source / 'configure', *host, *options], build, log, tool_env)
        if package == 'coreutils':
            # Automake generates the portability headers before its "all"
            # target. A direct executable target needs that prerequisite too.
            (build / 'ltp-headers.mk').write_text('ltp-headers: $(BUILT_SOURCES)\n')
            run_logged(['make', '-j8', '-f', 'Makefile', '-f', 'ltp-headers.mk', 'ltp-headers'],
                       build, log, tool_env)
            run_logged(['make', '-j8', *programs], build, log, tool_env)
        elif package == 'binutils':
            run_logged(['make', '-j8', 'configure-binutils', 'all-libiberty', 'all-bfd',
                       'all-libctf', 'all-libsframe'], build, log, tool_env)
            run_logged(['make', '-C', 'binutils', '-j8', 'ar', 'nm-new', 'readelf',
                       'LDFLAGS=' + environment['LDFLAGS'] + ' -all-static'], build, log, tool_env)
        elif package == 'file':
            options = ['pkgdatadir=/boaros-tools',
                       'LDFLAGS=' + environment['LDFLAGS'] + ' -all-static'] if host else []
            run_logged(['make', '-C', 'src', '-j8', *options], build, log, tool_env)
            if not host:
                run_logged(['make', '-C', 'magic', 'magic.mgc'], build, log, tool_env)
        elif package == 'shadow':
            run_logged(['make', '-C', 'lib', '-j8'], build, log, tool_env)
            run_logged(['make', '-C', 'src', '-j8', 'useradd', 'userdel', 'groupdel',
                       'LDFLAGS=' + environment['LDFLAGS'] + ' -all-static'], build, log, tool_env)
        elif package == 'gawk':
            run_logged(['make', '-C', 'support', '-j8'], build, log, tool_env)
            run_logged(['make', '-j8', 'gawk'], build, log, tool_env)
        elif package == 'iproute2':
            run_logged(['make', '-j8', 'SUBDIRS=lib misc', 'TARGETS=ss', 'SHARED_LIBS=n',
                        'CC=' + environment['CC'], 'AR=' + environment['AR'],
                        'LDFLAGS=' + environment['LDFLAGS']], build, log, tool_env)
        else:
            run_logged(['make', '-j8'], build, log, tool_env)
        for program in programs:
            name = Path(program).name
            shutil.copy2(build / program, target / product_names.get(name, name))


def build_tools(work, source, arch):
    target = work / arch
    target.mkdir()
    environment = os.environ.copy()
    for name in ('MAKEFLAGS', 'MFLAGS', 'MAKEOVERRIDES', 'CFLAGS', 'CPPFLAGS', 'LDFLAGS', 'LIBS', 'REALGCC'):
        environment.pop(name, None)
    flags = ['-O2', '-g0', '-fno-pie']
    link = ['-static', '-no-pie']
    host = []
    if arch == 'host':
        cc = Path('/usr/bin/cc')
    else:
        prefix = INPUTS['architectures'][arch]['tools_prefix']
        cc = Path(prefix + 'gcc')
        if arch == 'riscv':
            flags += ['-march=rv64gc', '-mabi=lp64d']
        else:
            flags += ['-march=loongarch64', '-mabi=lp64d', '-fno-tree-vectorize',
                      '-fno-tree-slp-vectorize']
            link += ['-Wl,-z,max-page-size=16384']
        host = ['--host=' + subprocess.check_output([cc, '-dumpmachine'], text=True).strip()]
        environment.update({name.upper(): prefix + name for name in
                            ('ar', 'ranlib', 'ld', 'strip', 'nm', 'objcopy', 'objdump')})
    environment.update(CC=str(cc), CFLAGS=' '.join(flags), LDFLAGS=' '.join(link + flags),
                       BUILD_CC='/usr/bin/cc', PKG_CONFIG='false')
    build_ltp_tools(work, arch, target, environment, host)
    options = ['--enable-libuuid', '--enable-libblkid', '--disable-nls',
               '--disable-elf-shlibs', '--disable-uuidd', '--disable-fuse2fs',
               '--without-libarchive', '--without-pthread', '--disable-rpath', *host]
    build = target / 'build'
    build.mkdir()
    log = target / 'build.log'
    print('Building filesystem tools:', arch, flush=True)
    run_logged([source / 'configure', *options], build, log, environment)
    run_logged(['make', '-j8', 'libs'], build, log, environment)
    run_logged(['make', '-C', 'misc', '-j8', 'mke2fs'], build, log, environment)
    shutil.copy2(build / 'misc/mke2fs', target / 'mke2fs')
    shutil.copy2(build / 'misc/mke2fs.conf', target / 'mke2fs.conf')
    if arch != 'host':
        run_logged(['make', '-C', 'debugfs', '-j8', 'debugfs'], build, log, environment)
        shutil.copy2(build / 'debugfs/debugfs', target / 'debugfs')
        run_logged([cc, *flags, *link, '-Wall', '-Wextra', '-Werror',
                    '-DSEED_ARCH=' + str(INPUTS['architectures'][arch]['elf_machine']),
                    '-Wl,--build-id=none', '-o', target / 'seed', HERE / 'seed.c'],
                   target, log, environment)
    return target


def mbr():
    block = bytearray(512)
    for index, partition in enumerate(INPUTS['local_disk']['partitions']):
        struct.pack_into('<B3sB3sII', block, 446 + index * 16, 0, b'\xfe\xff\xff',
                         partition['type'], b'\xfe\xff\xff', partition['start_mib'] * 2048,
                         partition['size_mib'] * 2048)
    block[510:] = b'\x55\xaa'
    return block


def payload_files(arch):
    build = ROOT / ('build/riscv' if arch == 'riscv' else 'build/loongarch') / 'oscomp'
    result = {'case': build / 'case', 'tst_device': HERE / 'ltp-device.sh'}
    for name in ('ltp-hook.sh', 'libctest-hook.sh', 'ltp-case.sh', 'ltp-skips.tsv',
                 'ltp-net-tools.sh'):
        result[name] = HERE / name
    if arch == 'loongarch': result['linux-sched.so'] = build / 'linux-sched.so'
    return result


def seed_envelope(arch):
    # getrandom waits for the host CRNG; each delivery draws its own fresh 64 bytes.
    seed = bytearray()
    while len(seed) < 64:
        chunk = os.getrandom(64 - len(seed))
        if not chunk: raise RuntimeError('host getrandom returned no bytes')
        seed.extend(chunk)
    prefix = struct.pack('<8sIII', b'BOARSEED', 1, INPUTS['architectures'][arch]['elf_machine'], 64)
    slot = prefix + struct.pack('<I', zlib.crc32(prefix + seed)) + seed
    return slot + bytes(INPUTS['local_disk']['seed_bytes'] - len(slot))


def write_delivery(work, destination, arch, host, target, libgcc_s, fat):
    files = payload_files(arch)
    files['libgcc_s.so.1'] = libgcc_s
    for name in ('mke2fs', 'mke2fs.conf', 'debugfs', 'seed', 'stat', 'df',
                 'ar', 'nm', 'readelf', 'file', 'useradd', 'userdel', 'groupdel', 'ss'):
        files[name] = target / name
    files['magic.mgc'] = host / 'magic.mgc'
    for name in ('date', 'awk'):
        files['archive-support/' + name] = target / name
    if arch == 'loongarch':
        files['dash'] = target / 'dash'
    elif arch == 'riscv':
        gcc = INPUTS['architectures'][arch]['tools_prefix'] + 'gcc'
        libc = Path(subprocess.check_output([gcc, '-print-file-name=libc.so'], text=True).strip())
        # RISC-V e_flags encodes the floating-point calling convention in bits 1–2.
        with libc.open('rb') as stream:
            header = stream.read(64)
        if header[:4] != b'\x7fELF' or header[48] & 6 != 4:
            raise RuntimeError(f'RISC-V musl requires the LP64D runtime: {libc}')
        files['ld-musl-riscv64.so.1'] = libc

    tree = work / 'tools'
    tree.mkdir()
    shutil.copytree('/usr/lib/locale/C.utf8', tree / 'C.utf8')
    for name, path in files.items():
        tool = tree / name
        tool.parent.mkdir(exist_ok=True)
        shutil.copy2(path, tool)
        tool.chmod(0o644 if name.endswith(('.conf', '.tsv', '.mgc')) else 0o755)
    for name in ('mkfs.ext2', 'mkfs.ext3', 'mkfs.ext4'):
        (tree / name).symlink_to('mke2fs')

    facts = INPUTS['local_disk']
    environment = dict(os.environ, MKE2FS_CONFIG=str(host / 'mke2fs.conf'))
    with tempfile.TemporaryDirectory(prefix='.' + destination.name + '-', dir=destination.parent) as temporary:
        fresh = Path(temporary) / 'disk.img'
        fresh.touch(mode=0o600)
        with fresh.open('wb') as stream:
            stream.truncate(facts['bytes'])
            stream.write(mbr())
        for index, part in enumerate(facts['partitions']):
            image = work / f'part{index + 1}.img'
            with image.open('wb') as stream:
                stream.truncate(part['size_mib'] * 1024**2)
            if part['filesystem'] == 'ext4':
                command = [host / 'mke2fs', '-q', '-F', '-t', 'ext4', '-b', str(part['block_bytes']),
                           '-E', 'lazy_itable_init=0,lazy_journal_init=0,root_owner=0:0']
                if index == 0:
                    command += ['-d', tree]
                subprocess.run([*command, image], env=environment, check=True)
            else:
                subprocess.run([fat, '-F', '32', '-S', '512', '-s', '1', image], check=True)
            subprocess.run(['dd', 'if=' + str(image), 'of=' + str(fresh), 'bs=1M',
                            'seek=' + str(part['start_mib']), 'conv=notrunc,sparse', 'status=none'],
                           check=True)
        with fresh.open('r+b') as stream:
            stream.seek(facts['seed_offset'])
            stream.write(seed_envelope(arch))
            stream.flush()
            os.fsync(stream.fileno())
        fresh.replace(destination)


def prepare_delivery(work_directory, destination, arch):
    work_directory = Path(work_directory).resolve()
    destination = Path(destination).absolute()
    destination.parent.mkdir(parents=True, exist_ok=True)
    work_directory.mkdir(parents=True, exist_ok=True)
    facts = INPUTS['architectures'][arch]
    compiler = Path(facts['tools_prefix'] + 'gcc')
    libgcc_s = Path(facts['glibc_libgcc_s'])
    fat = Path(INPUTS['dosfstools']['path'])
    if not all(path.is_file() for path in (compiler, fat, libgcc_s, Path('/usr/lib/locale/C.utf8/LC_CTYPE'))):
        mounts = [ROOT]
        for path in (work_directory, destination.parent.resolve()):
            if not any(path.is_relative_to(mount) for mount in mounts):
                mounts.append(path)
        command = ['docker', 'run', '--rm', '--pull=never', '--network', 'none',
                   '--user', f'{os.getuid()}:{os.getgid()}', '-w', str(ROOT)]
        for mount in mounts:
            command += ['-v', f'{mount}:{mount}']
        command += [INPUTS['container']['reference'], 'python3', '-B', str(HERE / 'local_disks.py'),
                    '--arch', arch, '--cache', str(work_directory), '--delivery', str(destination)]
        subprocess.run(command, check=True)
    else:
        with tempfile.TemporaryDirectory(prefix=arch + '-', dir=work_directory) as temporary:
            work = Path(temporary)
            source = fixed_source(work)
            host = build_tools(work, source, 'host')
            target = build_tools(work, source, arch)
            write_delivery(work, destination, arch, host, target, libgcc_s, fat)
    return destination


def prepare_run(images, work_directory, destination, arch):
    root_source = Path(images) / INPUTS['architectures'][arch]['image']
    destination = Path(destination)
    root, scratch = destination / 'root.img', destination / 'scratch.img'
    if root.exists() or scratch.exists():
        raise RuntimeError('run disk already exists; use a fresh directory')
    destination.mkdir(parents=True, exist_ok=True)
    copy_disk_image(root_source, root)
    prepare_delivery(work_directory, scratch, arch)
    return root, scratch


def disk_arguments(arch, root, scratch):
    devices = []
    for index, disk in enumerate((root, scratch)):
        if arch == 'riscv':
            device = f'virtio-blk-device,drive=x{index},bus=virtio-mmio-bus.{index}'
        else:
            device = f'virtio-blk-pci,drive=x{index}'
        devices += ['-drive', f'file={disk},if=none,format=raw,id=x{index}', '-device', device]
    return devices


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('--arch', choices=('riscv', 'loongarch'), required=True)
    parser.add_argument('--cache', type=Path, default=Path(os.environ.get('OSCOMP_LOCAL_CACHE', ROOT / 'build/tools/oscomp-local')),
                        help='parent directory for temporary tool builds')
    parser.add_argument('--images-dir', type=Path, help='preliminary raw disks; default sdcard/pre-20250615/')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--qemu')
    parser.add_argument('--kernel', type=Path)
    parser.add_argument('--memory', default='1G')
    parser.add_argument('--gdb', action='store_true', help='start QEMU paused with its GDB stub')
    parser.add_argument('--delivery', type=Path, help='write a fresh seeded delivery disk')
    args = parser.parse_args()
    if bool(args.qemu) != bool(args.kernel):
        parser.error('--qemu and --kernel require each other')
    if args.gdb and not args.qemu:
        parser.error('--gdb requires --qemu and --kernel')
    if args.delivery:
        prepare_delivery(args.cache, args.delivery, args.arch)
    if args.qemu and args.output is None:
        (ROOT / 'build').mkdir(exist_ok=True)
        args.output = Path(tempfile.mkdtemp(prefix='oscomp-' + args.arch + '-run.', dir=ROOT / 'build'))
    if args.output:
        images = args.images_dir or sdcard_directory(INPUTS['release'])
        root, scratch = prepare_run(images, args.cache, args.output, args.arch)
        if args.qemu:
            command = [args.qemu, '-machine', 'virt', '-m', args.memory, '-smp', '1',
                       '-kernel', str(args.kernel), '-nographic', '-no-reboot']
            if args.arch == 'riscv': command += ['-bios', 'default']
            else: command += ['-cpu', 'la464']
            command += disk_arguments(args.arch, root, scratch)
            if args.gdb: command += ['-S', '-s']
            print('Local two-disk profile:', ' '.join(command), flush=True)
            subprocess.run(command, check=True)


if __name__ == '__main__':
    main()
