"""Bootstrap output must select the original target loader and helper ABI."""
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent


class BootstrapTests(unittest.TestCase):
    def test_final_profile_uses_public_glibc_rootfs_without_legacy_payload(self):
        with tempfile.TemporaryDirectory() as temporary:
            target=Path(temporary)/'init.json'
            result=subprocess.run(['python3', '-B', str(HERE/'prepare.py'), '--profile','final-2026',
                '--arch','loongarch','--groups','buildstorm','--output',str(target)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            profile=json.loads(target.read_text())
            self.assertEqual(profile['path'],'/glibc/busybox')
            self.assertIn('BOAROS_EVAL_GROUPS=buildstorm',profile['envp'])
            self.assertFalse(any('LD_PRELOAD' in item or 'SCHED_PRELOAD' in item for item in profile['envp']))
            self.assertNotIn('/boaros-tools',profile['argv'][3])
            self.assertNotIn('journal_only',profile['argv'][3])
            subprocess.run(['sh','-n','-c',profile['argv'][3]],check=True)

    def test_final_profile_rejects_old_group_before_publishing_config(self):
        with tempfile.TemporaryDirectory() as temporary:
            target=Path(temporary)/'init.json'
            result=subprocess.run(['python3','-B',str(HERE/'prepare.py'),'--profile','final-2026',
                '--groups','basic','--output',str(target)],capture_output=True,text=True)
            self.assertNotEqual(result.returncode,0)
            self.assertFalse(target.exists())

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def generate(self, arch, machine, *options):
        helper = self.root / ('case-' + arch)
        elf = bytearray(64)
        elf[:7] = b'\x7fELF\x02\x01\x01'
        struct.pack_into('<H', elf, 18, machine)
        helper.write_bytes(elf)
        target = self.root / (arch + '.json')
        runtime_options=[]
        if arch=='loongarch':
            runtime=self.root/'runtime.so'
            image=bytearray(80)
            image[:7]=b'\x7fELF\x02\x01\x01'
            struct.pack_into('<HH',image,16,3,258)
            struct.pack_into('<I',image,48,0x43)
            image[64:]=b'runtime-payload!\n'
            runtime.write_bytes(image)
            runtime_options=['--runtime',str(runtime)]
        result = subprocess.run(['python3', '-B', str(HERE / 'prepare.py'),
            '--arch', arch, '--case', str(helper), '--output', str(target),
            *runtime_options,*options], capture_output=True, text=True)
        return result, target

    def test_la_bootstrap_publishes_both_original_interpreter_paths(self):
        result, target = self.generate('loongarch', 258)
        self.assertEqual(result.returncode, 0, result.stderr)
        profile = json.loads(target.read_text())
        script = profile['argv'][3]
        self.assertIn('/lib/ld-linux-loongarch-lp64d.so.1', script)
        self.assertIn(' /lib64/ld-linux-loongarch-lp64d.so.1', script)
        self.assertIn('/usr/lib64/ld-linux-loongarch-lp64d.so.1', script)
        self.assertIn('/lib/ld-musl-loongarch64.so.1', script)
        self.assertIn('ln -s /musl/lib/libc.so /lib64/ld-musl-loongarch-lp64d.so.1', script)
        self.assertNotIn('ld-linux-riscv64', script)
        self.assertIn('BOAROS_EVAL_ARCH=loongarch', profile['envp'])
        subprocess.run(['sh', '-n', '-c', script], check=True)

    def test_rv_and_la_configuration_do_not_overwrite_each_other(self):
        result, rv = self.generate('riscv', 243, '--groups', 'basic')
        self.assertEqual(result.returncode, 0, result.stderr)
        before = rv.read_bytes()
        result, la = self.generate('loongarch', 258, '--groups', 'busybox')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(rv.read_bytes(), before)
        self.assertIn('BOAROS_EVAL_GROUPS=basic', json.loads(before)['envp'])
        self.assertIn('BOAROS_EVAL_GROUPS=busybox', json.loads(la.read_text())['envp'])
        self.assertIn('BOAROS_LTP_CASE_TIMEOUT=180', json.loads(before)['envp'])
        self.assertIn('BOAROS_LTP_CASE_TIMEOUT=180', json.loads(la.read_text())['envp'])
        script = json.loads(before)['argv'][3]
        self.assertIn('/lib/ld-linux-riscv64-lp64d.so.1', script)
        self.assertIn('ln -s /boaros-tools/ld-musl-riscv64.so.1 /lib/ld-musl-riscv64.so.1', script)
        self.assertIn('ln -s /musl/lib/libc.so /lib/ld-musl-riscv64-sf.so.1', script)

    def test_ltp_scopes_internal_timeout_to_test_group(self):
        for arch, machine in [('riscv', 243), ('loongarch', 258)]:
            result, target = self.generate(arch, machine)
            self.assertEqual(result.returncode, 0, result.stderr)
            config = json.loads(target.read_text())
            script = config['argv'][3]
            group = script.index('for group in $groups; do')
            mount = script.index('mount -t cgroup2 cgroup2 /tmp/cgroup_unified', group)
            loop = script.index('for libc in glibc musl; do', mount)
            start = script.index('if [ "$group" = ltp ]; then', loop)
            self.assertIn('if [ "$group" = ltp ]; then', script[group:mount])
            self.assertGreater(script.index('umount /tmp/cgroup_unified'), start)
            end = script.index('sh /tmp/boaros-ltp-hook.sh', start)
            self.assertIn('export LTP_TIMEOUT_MUL=3\n', script[start:end])
            self.assertNotIn('LTP_TIMEOUT_MUL=3', config['envp'])
            self.assertIn('BOAROS_LTP_CASE_TIMEOUT=180', config['envp'])

    def test_wrong_architecture_helper_is_rejected_before_output(self):
        result, target = self.generate('loongarch', 243)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('supervisor machine', result.stderr)
        self.assertFalse(target.exists())

    def test_explicit_budget_and_exclusions_remain_visible(self):
        result, target = self.generate('loongarch', 258, '--case-timeout', '17',
            '--diagnostic-exclude', 'finite-test')
        self.assertEqual(result.returncode, 0, result.stderr)
        env = json.loads(target.read_text())['envp']
        self.assertIn('BOAROS_LTP_CASE_TIMEOUT=17', env)
        self.assertIn('BOAROS_DIAGNOSTIC_EXCLUDE=finite-test', env)

    def test_la_bootstrap_uses_readonly_tools_runtime_for_all_musl_groups(self):
        result,target=self.generate('loongarch',258,'--groups','basic')
        self.assertEqual(result.returncode,0,result.stderr)
        profile=json.loads(target.read_text());script=profile['argv'][3]
        self.assertIn('BOAROS_LINUX_SCHED_PRELOAD=/boaros-tools/linux-sched.so',profile['envp'])
        self.assertIn('export LD_PRELOAD=',script)
        self.assertNotIn('BOAROS_RUNTIME_GZIP=',script)
        self.assertNotIn('if [ "$group" = cyclictest',script)

    def test_rv_bootstrap_does_not_publish_la_runtime(self):
        result,target=self.generate('riscv',243)
        self.assertEqual(result.returncode,0,result.stderr)
        profile=json.loads(target.read_text())
        self.assertIn('BOAROS_LINUX_SCHED_PRELOAD=',profile['envp'])
        self.assertNotIn('BOAROS_RUNTIME_GZIP=',profile['argv'][3])

    def test_local_profile_checks_real_disk_before_exporting_ltp_device(self):
        result, target = self.generate('riscv', 243)
        self.assertEqual(result.returncode, 0, result.stderr)
        script = json.loads(target.read_text())['argv'][3]
        self.assertIn('/dev/vdb b 252 16', script)
        self.assertIn('/dev/loop-control c 10 237', script)
        self.assertIn('/dev/loop7 b 7 7', script)
        self.assertLess(script.index('/boaros-tools/seed'), script.index('export LTP_DEV='))
        self.assertIn('export LTP_DEV=/dev/vdb3 LTP_DEV_FS_TYPE=ext4\n', script)
        self.assertNotIn('LTP_SINGLE_FS_TYPE', script)
        self.assertIn('/boaros-tools/mkfs.ext4 /bin/mkfs.ext4', script)
        self.assertIn('/boaros-tools/debugfs /bin/debugfs', script)
        self.assertNotIn('MKE2FS_PAYLOAD=', script)
        subprocess.run(['sh', '-n', '-c', script], check=True)

    def test_tools_are_readonly_mounted_before_seed_and_supervision(self):
        result, target = self.generate('riscv', 243)
        self.assertEqual(result.returncode, 0, result.stderr)
        script = json.loads(target.read_text())['argv'][3]
        self.assertLess(script.index('mount -t ext4 -o ro'), script.index('/boaros-tools/seed'))
        self.assertLess(script.index('/boaros-tools/seed'), script.index('ln -s /boaros-tools/case'))
        self.assertIn('ln -s /dev/vdb2 /dev/vda2', script)
        self.assertIn('/dev/vda2 already exists', script)
        self.assertNotIn("printf '%b'", script)

    def test_locale_data_is_available_before_groups_without_replacing_installed_data(self):
        for arch, machine in [('riscv', 243), ('loongarch', 258)]:
            result, target = self.generate(arch, machine)
            self.assertEqual(result.returncode, 0, result.stderr)
            script = json.loads(target.read_text())['argv'][3]
            start = script.index('for dir in /usr/lib/locale')
            end = script.index('\ndone', start) + len('\ndone')
            self.assertLess(script.index('mount -t ext4 -o ro'), start)
            self.assertLess(end, script.index('for group in $groups'))
            root = self.root / arch
            data = root / 'boaros-tools/C.utf8'
            data.mkdir(parents=True)
            (data / 'LC_CTYPE').write_text('tools')
            installed = root / 'usr/lib64/locale/C.utf8'
            installed.mkdir(parents=True)
            (installed / 'LC_CTYPE').write_text('existing')
            setup = script[start:end].replace('/usr/', f'{root}/usr/').replace(
                '/boaros-tools/', f'{root}/boaros-tools/')
            subprocess.run(['sh', '-ec', 'BB=\n' + setup], check=True)
            self.assertEqual((root / 'usr/lib/locale/C.utf8/LC_CTYPE').read_text(), 'tools')
            self.assertEqual((installed / 'LC_CTYPE').read_text(), 'existing')

    def test_known_busybox_mkfs_links_are_replaced_and_foreign_files_rejected(self):
        result, target = self.generate('riscv', 243)
        self.assertEqual(result.returncode, 0, result.stderr)
        script = json.loads(target.read_text())['argv'][3]
        links = script.split('install_e2fs_tool() {', 1)[1].split('export MKE2FS_CONFIG=', 1)[0]
        links = 'install_e2fs_tool() {' + links
        binary = self.root / 'bin'; binary.mkdir()
        tools = self.root / 'tools'; tools.mkdir()
        busybox = self.root / 'busybox'
        busybox.write_text('#!/bin/sh\nexec "$@"\n'); busybox.chmod(0o755)
        links = links.replace('/bin/', str(binary) + '/').replace('/boaros-tools/', str(tools) + '/')
        for name in ('mke2fs', 'mkfs.ext2'): (binary / name).symlink_to(busybox)
        command = 'set -e\nBB=' + str(busybox) + '\n' + links
        result = subprocess.run(['sh', '-c', command], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in ('mke2fs', 'debugfs', 'mkfs.ext2', 'mkfs.ext3', 'mkfs.ext4'):
            self.assertEqual((binary / name).readlink(), tools / name)
            (binary / name).unlink()
        foreign = binary / 'mke2fs'; foreign.write_text('existing external tool')
        result = subprocess.run(['sh', '-c', command], capture_output=True, text=True)
        self.assertEqual(result.returncode, 125)
        self.assertIn('unexpected tool', result.stderr)
        self.assertEqual(foreign.read_text(), 'existing external tool')
        foreign.unlink(); foreign.symlink_to('/external/mke2fs')
        result = subprocess.run(['sh', '-c', command], capture_output=True, text=True)
        self.assertEqual(result.returncode, 125)
        self.assertEqual(foreign.readlink(), Path('/external/mke2fs'))

    def test_runtime_with_wrong_machine_or_soft_float_is_rejected(self):
        runtime=self.root/'wrong.so'
        for machine,flags in [(243,0x43),(258,0x41)]:
            data=bytearray(64);data[:7]=b'\x7fELF\x02\x01\x01'
            struct.pack_into('<HH',data,16,3,machine)
            struct.pack_into('<I',data,48,flags);runtime.write_bytes(data)
            result,target=self.generate('loongarch',258,'--runtime',str(runtime))
            self.assertNotEqual(result.returncode,0)
            self.assertFalse(target.exists())


if __name__ == '__main__':
    unittest.main()
