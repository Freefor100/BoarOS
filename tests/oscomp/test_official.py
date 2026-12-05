"""Check the official script hook and the owned-child time limit."""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest


HERE = Path(__file__).resolve().parent


class OfficialFlowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.temp.name) / 'case'
        subprocess.run(['cc', '-DCASE_HOST', '-O2', '-Wall', '-Wextra', '-Werror',
                        str(HERE / 'case.c'), '-o', str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_case(self, command, limit='3'):
        return subprocess.run([str(self.binary), limit, '/bin/sh', '/bin/sh', '-c', command],
                              text=True, capture_output=True, timeout=6)

    def test_native_exit_and_output_are_preserved(self):
        result = self.run_case('printf "native output\\n"; exit 7')
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertEqual(result.stdout, 'native output\n')
        self.assertRegex(result.stderr, r'BOAROS-CASE START command=/bin/sh monotonic_ms=\d+\n')
        self.assertRegex(result.stderr, r'BOAROS-CASE END command=/bin/sh status=7 elapsed_ms=\d+\n')

    def test_bad_budget_reports_setup_failure_without_running_command(self):
        result = self.run_case('printf SHOULD-NOT-RUN', limit='-1')
        self.assertEqual(result.returncode, 125)
        self.assertEqual(result.stdout, '')
        self.assertIn('BOAROS-CASE SETUP-ERROR stage=arguments', result.stderr)
        self.assertRegex(result.stderr, r'BOAROS-CASE END command=/bin/sh status=125 elapsed_ms=\d+')

    def test_disabled_timeout_waits_for_native_completion(self):
        result = self.run_case('sleep 1.2; printf "completed without deadline\\n"; exit 7', limit='0')
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertEqual(result.stdout, 'completed without deadline\n')
        self.assertNotIn('BOAROS-CASE TIMEOUT', result.stderr)
        elapsed = re.search(r'BOAROS-CASE END command=/bin/sh status=7 elapsed_ms=(\d+)', result.stderr)
        self.assertIsNotNone(elapsed, result.stderr)
        self.assertGreaterEqual(int(elapsed.group(1)), 1200)

    def test_timeout_is_not_success_and_next_case_runs(self):
        result = self.run_case('while :; do :; done', limit='1')
        self.assertEqual(result.returncode, 124, result.stderr)
        self.assertRegex(result.stderr, r'BOAROS-CASE END command=/bin/sh status=124 elapsed_ms=\d+')
        self.assertIn('BOAROS-CASE TIMEOUT', result.stderr)
        self.assertIn('wait_status=', result.stderr)
        context = re.search(r'child_pid=(\d+) test_pgid=(\d+) deadline_elapsed_ms=(\d+) total_elapsed_ms=(\d+)', result.stderr)
        self.assertIsNotNone(context, result.stderr)
        child, group, deadline, total = map(int, context.groups())
        self.assertGreater(child, 0)
        self.assertGreater(group, 0)
        self.assertGreaterEqual(deadline, 1000)
        self.assertGreaterEqual(total, deadline)
        self.assertEqual(self.run_case('exit 0').returncode, 0)

    def test_signal_result_and_shell_text_fallback(self):
        self.assertEqual(self.run_case('kill -TERM $$').returncode, 143)
        script = Path(self.temp.name) / 'no-shebang'
        script.write_text('printf "shell fallback\\n"\nexit 9\n')
        script.chmod(0o755)
        result = subprocess.run([str(self.binary), '3', '/bin/sh', str(script)],
                                text=True, capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 9, result.stderr)
        self.assertEqual(result.stdout, 'shell fallback\n')

    def test_ignored_term_is_killed_and_reaped(self):
        result = self.run_case('trap "" TERM; while :; do :; done', limit='1')
        self.assertEqual(result.returncode, 124, result.stderr)
        self.assertIn('wait_status=9', result.stderr)

    def test_group_signal_cannot_kill_the_official_wrapper(self):
        # A separate session protects the host even when the unfixed helper kills PGID 0.
        result = subprocess.run(
            ['/bin/sh', '-c', '"$@" & job=$!; wait "$job"; exit $?', 'official-wrapper',
             str(self.binary), '3', '/bin/sh', '/bin/sh', '-c',
             'trap ":" USR1; kill -USR1 0; printf "native group survived\\n"; exit 7'],
            start_new_session=True, text=True, capture_output=True, timeout=6)
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertEqual(result.stdout, 'native group survived\n')

    def test_native_case_can_still_create_a_session(self):
        source = Path(self.temp.name) / 'setsid.c'
        binary = Path(self.temp.name) / 'setsid'
        source.write_text('#include <unistd.h>\nint main(void) { return setsid() < 0; }\n')
        subprocess.run(['cc', str(source), '-o', str(binary)], check=True)
        result = subprocess.run([str(self.binary), '3', '/bin/sh', str(binary)],
                                text=True, capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_background_descendant_is_stopped_with_its_case(self):
        result = self.run_case('(trap "" TERM; while :; do :; done) & echo "$!"; exit 0')
        self.assertEqual(result.returncode, 0, result.stderr)
        pid = int(result.stdout)
        stat = Path(f'/proc/{pid}/stat')
        try:
            state = stat.read_text().rsplit(')', 1)[1].split()[0]
        except (FileNotFoundError, ProcessLookupError):
            return  # 已由宿主reaper归还；不存在与zombie都不能继续执行。
        self.assertEqual(state, 'Z')

    def test_daemonized_descendant_is_reaped_after_success(self):
        root = Path(self.temp.name)
        ready = root / 'detached-pid'
        case = root / 'detached-session'
        case.write_text("""#!/bin/sh
setsid sh -c 'echo $$ >"$1"; while :; do sleep 1; done' daemon "$1" &
while [ ! -s "$1" ]; do sleep 0.01; done
""")
        case.chmod(0o755)
        result = subprocess.run([str(self.binary), '-r', '3', '/bin/sh', str(case), str(ready)],
                                text=True, capture_output=True, timeout=6)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(ready.exists(), result.stderr)
        self.assertFalse(Path('/proc', ready.read_text().strip()).exists())

    def test_hook_preserves_case_order_and_report_markers(self):
        original = '#!/bin/bash\nfor file in ltp/testcases/bin/*; do\n    "$file"\n    ret=$?\n    echo "FAIL LTP CASE $(basename "$file") : $ret"\ndone\n'
        source = Path(self.temp.name) / 'official.sh'
        target = Path(self.temp.name) / 'adapted.sh'
        source.write_text(original)
        command = ['sh', str(HERE / 'ltp-hook.sh'), str(source), str(target),
                   str(HERE / 'ltp-case.sh'), str(HERE / 'ltp-skips.tsv'), 'glibc']
        subprocess.run(command, check=True)
        generated = target.read_text()
        hook = '    boaros_ltp_dispatch "$file"'
        loop = generated[generated.index('for file in ltp/testcases/bin/*; do'):]
        restored_loop = loop.replace(hook, '    "$file"').replace('${file##*/}', '$(basename "$file")')
        self.assertEqual(generated.splitlines()[0] + '\n' + restored_loop, original)
        self.assertIn("boaros_ltp_report_skip", generated)
        subprocess.run(['sh', '-n', str(target)], check=True)
        for malformed in (original.replace('    "$file"', '    echo "$file"'),
                          original + '    "$file"\n'):
            source.write_text(malformed)
            result = subprocess.run(command, capture_output=True)
            self.assertEqual(result.returncode, 125)

    def test_skip_policy_uses_exact_names_and_libc_scope(self):
        root = Path(self.temp.name) / 'signal-wait-scope'
        root.mkdir()
        source = root / 'official.sh'
        target = root / 'adapted.sh'
        source.write_text('#!/bin/sh\nfile=$1\n    "$file"\n'
                          'echo "FAIL LTP CASE $(basename "$file") : $?"\n')
        musl_only = ('sigwaitinfo01', 'sigtimedwait01')
        global_skips = ('openfile', 'dio_truncate')
        names = (*musl_only, *global_skips, 'copy_file_range01', 'dio_read', 'fallocate04')
        for libc in ('glibc', 'musl'):
            shell = root / libc / 'busybox'
            shell.parent.mkdir()
            shell.symlink_to('/bin/sh')
            subprocess.run(['sh', str(HERE / 'ltp-hook.sh'), str(source), str(target),
                            str(HERE / 'ltp-case.sh'), str(HERE / 'ltp-skips.tsv'), libc], check=True)
            target.write_text(target.read_text().replace('/tmp/boaros-case', str(self.binary)))
            for name in names:
                program = root / name
                program.write_text('#!/bin/sh\necho WORKLOAD-RAN\n')
                program.chmod(0o755)
                skip = name in global_skips or (libc == 'musl' and name in musl_only)
                env = {**os.environ, 'BOAROS_CASE_SHELL': str(shell),
                       'BOAROS_LTP_CASE_TIMEOUT': '3'}
                commands = (
                    ['sh', str(target), str(program)],
                    ['sh', str(HERE / 'ltp-case.sh'), str(self.binary), str(HERE / 'ltp-skips.tsv'),
                     '3', str(shell), str(program)],
                )
                for command in commands:
                    with self.subTest(libc=libc, name=name, script=command[1]):
                        run = subprocess.run(command, capture_output=True, text=True, timeout=5, env=env)
                        self.assertEqual('BOAROS-CASE SKIP' in run.stderr, skip, run.stderr)
                        self.assertEqual('WORKLOAD-RAN' in run.stdout, not skip, run.stdout)
                        status = 125 if skip else 0
                        if command == commands[0]:
                            self.assertIn(f'FAIL LTP CASE {name} : {status}', run.stdout)
                        else:
                            self.assertEqual(run.returncode, status)

    def test_confirmed_controller_helper_is_skipped_without_success(self):
        helpers = (('cgroup_fj_proc', 'controller-SIGUSR1-required'),
                   ('netstress', 'controller-client-and-termination-required'))
        for libc in ('glibc', 'musl'):
            for name, reason in helpers:
                with self.subTest(libc=libc, helper=name):
                    program = Path(self.temp.name) / 'controller-helpers' / libc / name
                    program.parent.mkdir(parents=True, exist_ok=True)
                    program.write_text('#!/bin/sh\necho SHOULD-NOT-RUN\n')
                    program.chmod(0o755)
                    result = subprocess.run(['sh', str(HERE / 'ltp-case.sh'), str(self.binary),
                        str(HERE / 'ltp-skips.tsv'), '3', '/bin/sh', str(program)],
                        capture_output=True, text=True, timeout=5)
                    self.assertEqual(result.returncode, 125, result.stderr)
                    self.assertEqual(result.stdout, '')
                    self.assertIn('BOAROS-CASE SKIP', result.stderr)
                    self.assertIn('command=' + str(program), result.stderr)
                    self.assertIn('reason=' + reason, result.stderr)

    def test_budget_policy_skips_selected_programs_for_both_libcs(self):
        cases = {
            'fs_fill': 'evaluation-time-budget',
            'sched_datafile': 'scheduler-input-data-not-executable',
            'mknod07': 'evaluation-no-score-without-summary',
            'ebizzy': 'evaluation-benchmark-without-score',
            'epoll-ltp': 'evaluation-no-score-without-summary',
            'openfile': 'evaluation-no-score-without-summary',
            'mc_member.sh': 'evaluation-no-score-without-summary',
            'mmap2': 'evaluation-no-score-without-summary',
            'mmstress': 'evaluation-no-score-without-summary',
            'hackbench': 'evaluation-benchmark-without-score',
            'semop05': 'evaluation-no-score-without-summary',
            'linkat02': 'evaluation-no-score-without-summary',
            'recvfrom01': 'evaluation-no-score-without-summary',
            'getresuid01_16': 'architecture-no-legacy-16bit-id-syscall',
            'proc01': 'evaluation-no-score-without-summary',
            'keyctl02': 'evaluation-time-budget-low-score',
            'fork14': 'evaluation-time-budget-low-score',
            'mallocstress': 'evaluation-time-budget-low-score',
            'mmapstress01': 'evaluation-time-budget-low-score',
            'fallocate05': 'evaluation-time-budget-low-score',
            'fanotify05': 'evaluation-time-budget-low-score',
            'mcast-pktfld02.sh': 'evaluation-time-budget-low-score',
            'swapon01': 'kernel-no-swap-backend',
            'swapon02': 'kernel-no-swap-backend',
            'swapon03': 'kernel-no-swap-backend',
        }
        for libc in ('glibc', 'musl'):
            for name, reason in cases.items():
                with self.subTest(libc=libc, name=name):
                    program = Path(self.temp.name) / libc / name
                    program.parent.mkdir(exist_ok=True)
                    program.write_text('#!/bin/sh\necho WORKLOAD-RAN\n')
                    program.chmod(0o755)
                    result = subprocess.run(['sh', str(HERE / 'ltp-case.sh'), str(self.binary),
                        str(HERE / 'ltp-skips.tsv'), '3', '/bin/sh', str(program)],
                        capture_output=True, text=True, timeout=5)
                    self.assertEqual(result.returncode, 125, result.stderr)
                    self.assertEqual(result.stdout, '')
                    self.assertIn('BOAROS-CASE SKIP', result.stderr)
                    self.assertIn('reason=' + reason + ' ', result.stderr)

    def test_interface_scripts_use_dash_on_loongarch(self):
        runner = Path(self.temp.name) / 'record-shell-arguments'
        runner.write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n')
        runner.chmod(0o755)
        allow = Path(self.temp.name) / 'no-skips.tsv'
        allow.write_text('')
        for arch in ('riscv', 'loongarch'):
            for libc in ('glibc', 'musl'):
                for name in ('if-route-addlarge.sh', 'if-updown.sh',
                             'route-redirect.sh', 'mcast-group-multiple-socket.sh'):
                    with self.subTest(arch=arch, libc=libc, name=name):
                        shell = f'/{libc}/busybox'
                        script = f'/{libc}/ltp/testcases/bin/{name}'
                        result = subprocess.run(['sh', str(HERE / 'ltp-case.sh'), str(runner),
                            str(allow), '90', shell, script],
                            env=dict(os.environ, BOAROS_EVAL_ARCH=arch),
                            capture_output=True, text=True, timeout=5)
                        expected = ['-i', '90', '/boaros-tools/dash', script] if arch == 'loongarch' else [
                            '90', shell, script]
                        if name in ('route-redirect.sh', 'mcast-group-multiple-socket.sh'):
                            expected.insert(0, '-r')
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(result.stdout.splitlines(), expected)

    def test_unlisted_case_keeps_native_exit_and_output(self):
        for name in ('ordinary-test', 'getegid01_16', 'getegid02_16', 'setgid02',
                     'swapoff01', 'swapoff02', 'execveat03', 'mmap20'):
            with self.subTest(name=name):
                program = Path(self.temp.name) / name
                program.write_text('#!/bin/sh\necho real-result\nexit 7\n')
                program.chmod(0o755)
                result = subprocess.run(['sh', str(HERE / 'ltp-case.sh'), str(self.binary),
                    str(HERE / 'ltp-skips.tsv'), '3', '/bin/sh', str(program)],
                    capture_output=True, text=True, timeout=5)
                self.assertEqual(result.returncode, 7, result.stderr)
                self.assertEqual(result.stdout, 'real-result\n')

    def test_keyctl02_config_is_scoped_to_that_case(self):
        root = Path(self.temp.name)
        env = dict(os.environ, TMPDIR=str(root))
        env.pop('KCONFIG_PATH', None)
        selected_skips = root / 'selected-skips.tsv'
        selected_skips.write_text('')
        base = ['sh', str(HERE / 'ltp-case.sh'), str(self.binary),
                str(selected_skips), '3', '/bin/sh']
        for name, profile, expected in (
                ('keyctl02', None, '# CONFIG_PREEMPT_RT is not set\n'
                                   '# CONFIG_PREEMPT_RT_FULL is not set\n'),
                ('keyctl02-other', None, 'config unset\n'),
                ('keyctl02', HERE / 'ltp-kconfig', (HERE / 'ltp-kconfig').read_text())):
            with self.subTest(name=name, profile=profile):
                program = root / name
                program.write_text('#!/bin/sh\n[ "$#" = 0 ] || exit 125\n'
                                   'if [ -n "${KCONFIG_PATH:-}" ]; then cat "$KCONFIG_PATH"; '
                                   'else echo "config unset"; fi\nexit 7\n')
                program.chmod(0o755)
                case_env = {**env, 'KCONFIG_PATH': str(profile)} if profile else env
                result = subprocess.run(base + [str(program)], env=case_env, text=True,
                                        capture_output=True, timeout=5)
                self.assertEqual(result.returncode, 7, result.stderr)
                self.assertEqual(result.stdout, expected)

    def test_published_input_skips_are_limited_to_exact_names(self):
        names = ('float_bessel', 'float_exp_log', 'float_iperb', 'float_power',
                 'float_trigo', 'io_setup01', 'io_setup02')
        for name in names:
            with self.subTest(name=name):
                program = Path(self.temp.name) / name
                program.write_text('#!/bin/sh\necho PROGRAM-RAN\n')
                program.chmod(0o755)
                result = subprocess.run(['sh', str(HERE / 'ltp-case.sh'), str(self.binary),
                    str(HERE / 'ltp-skips.tsv'), '3', '/bin/sh', str(program)],
                    capture_output=True, text=True, timeout=5)
                if name == 'io_setup02':
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, 'PROGRAM-RAN\n')
                else:
                    self.assertEqual(result.returncode, 125, result.stderr)
                    self.assertEqual(result.stdout, '')
                    self.assertIn('BOAROS-CASE SKIP', result.stderr)

    def test_diagnostic_exclusion_is_explicit_and_never_passes(self):
        program = Path(self.temp.name) / 'finite-workload'
        program.write_text('#!/bin/sh\necho real-work\nexit 7\n')
        program.chmod(0o755)
        command = ['sh', str(HERE / 'ltp-case.sh'), str(self.binary),
            str(HERE / 'ltp-skips.tsv'), '0', '/bin/sh', str(program)]
        env = dict(os.environ, BOAROS_DIAGNOSTIC_EXCLUDE='')
        native = subprocess.run(command, env=env, capture_output=True, text=True, timeout=5)
        self.assertEqual(native.returncode, 7, native.stderr)
        self.assertEqual(native.stdout, 'real-work\n')
        env['BOAROS_DIAGNOSTIC_EXCLUDE'] = 'other-workload finite-workload'
        excluded = subprocess.run(command, env=env, capture_output=True, text=True, timeout=5)
        self.assertEqual(excluded.returncode, 125, excluded.stderr)
        self.assertEqual(excluded.stdout, '')
        self.assertIn('BOAROS-CASE EXCLUDE', excluded.stderr)
        self.assertIn('reason=user-requested-diagnostic-exclusion', excluded.stderr)
        self.assertNotIn('Summary', excluded.stderr)


if __name__ == '__main__':
    unittest.main()
