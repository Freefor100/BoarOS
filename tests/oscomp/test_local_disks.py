"""Official and local launches share immutable inputs and freshly seeded delivery disks."""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('local_disk_preparation', HERE / 'local_disks.py')
disks = importlib.util.module_from_spec(spec)
spec.loader.exec_module(disks)


class LocalDiskTests(unittest.TestCase):
    def test_manifest_and_actual_mbr_match_approved_geometry(self):
        facts = disks.INPUTS['local_disk']
        self.assertEqual(facts['bytes'], 2304 * 1024**2)
        mbr = disks.mbr()
        self.assertEqual(mbr[510:], b'\x55\xaa')
        for index, expected in enumerate(((131, 2048, 128*2048), (12, 129*2048, 64*2048), (131, 193*2048, 2048*2048))):
            self.assertEqual((mbr[450+index*16], *struct.unpack_from('<II', mbr, 454+index*16)), expected)
        self.assertEqual(mbr[494:510], bytes(16))
        self.assertNotIn('rng', disks.INPUTS['local_profile'])

    def test_partial_getrandom_is_completed_and_architectures_are_distinct(self):
        with patch.object(os, 'getrandom', side_effect=[b'a'*7,b'b'*57,b'c'*64]) as random:
            rv, la = disks.seed_envelope('riscv'), disks.seed_envelope('loongarch')
        self.assertEqual([call.args for call in random.call_args_list], [(64,), (57,), (64,)])
        self.assertEqual(struct.unpack_from('<I', la, 12)[0],258)
        self.assertNotEqual(rv[24:88],la[24:88])

    def test_both_architectures_use_two_disks_without_rng(self):
        for arch in ('riscv','loongarch'):
            with patch.object(sys,'argv',['local_disks.py','--arch',arch,'--qemu','qemu','--kernel','kernel','--output','run','--gdb']), \
                    patch.object(disks,'prepare_run',return_value=(Path('root.img'),Path('scratch.img'))), \
                    patch.object(disks.subprocess,'run') as launch, patch('builtins.print'):
                disks.main()
                command=launch.call_args.args[0]
                self.assertEqual(command.count('-drive'),2)
                self.assertNotIn('-object',command)
                self.assertIn('-S',command)

    def test_missing_native_toolchain_uses_same_offline_container_and_host_owner(self):
        with tempfile.TemporaryDirectory() as temporary, \
                patch.object(Path, 'is_file', return_value=False), \
                patch.object(disks.subprocess, 'run') as run:
            work = Path(temporary)
            destination = work / 'disk.img'
            self.assertEqual(disks.prepare_delivery(work, destination, 'riscv'), destination)
            command = run.call_args.args[0]
            self.assertIn('--pull=never', command)
            self.assertEqual(command[command.index('--network') + 1], 'none')
            self.assertEqual(command[command.index('--user') + 1], f'{os.getuid()}:{os.getgid()}')
            self.assertIn(disks.INPUTS['container']['reference'], command)
            self.assertIn(str(HERE / 'local_disks.py'), command)
            self.assertEqual(command[command.index('--delivery') + 1], str(destination))

    def test_real_guest_seed_program_failure_ordering(self):
        with tempfile.TemporaryDirectory() as temporary:
            binary=Path(temporary)/'seed-test'
            subprocess.run(['cc','-std=gnu11','-O2','-Wall','-Wextra','-Werror',str(HERE/'seed_test.c'),'-o',str(binary)],check=True)
            subprocess.run([binary],check=True,capture_output=True)


if __name__ == "__main__":
    unittest.main()
