"""Only the pinned path probe has a split empty-path expectation."""
import unittest

import harness
from aarch64 import abi


class EmptyPathTest(unittest.TestCase):
    manifest = harness.HERE / 'path-cases.txt'
    source = ['https://github.com/torvalds/linux.git', 'f4cdf7ca9a1fdcca413157df19753f388a5a224e']
    case = 'path.stat-empty-unknown-flags'

    def setUp(self):
        self.cases = [s for s in self.manifest.read_text().splitlines() if s and not s.startswith('#')]
        self.row = self.cases.index(self.case)
        self.old = [f'{name} 0 0 -1 -1 0 -\n' for name in self.cases]
        self.new = self.old.copy()
        self.new[self.row] = f'{self.case} -22 22 -1 -1 0 -\n'

    def test_exact_pair_keeps_the_diff(self):
        same, delta, summary = abi.compare_profile(self.source, self.manifest, self.cases, self.old, self.new)
        self.assertTrue(same)
        self.assertIn('-' + self.old[self.row], delta)
        self.assertIn('+' + self.new[self.row], delta)
        self.assertIn(self.case, summary)

    def test_both_expectations_and_all_other_records_are_strict(self):
        def check(linux, boaros):
            self.assertFalse(abi.compare_profile(self.source, self.manifest, self.cases, linux, boaros)[0])
        check(self.old, self.old)
        check(self.new, self.new)
        check(self.new, self.old)
        for i, record in enumerate(self.new):
            changed = self.new.copy()
            changed[i] = record.replace(' -1 -1 ', ' 1 -1 ')
            check(self.old, changed)

    def test_missing_or_duplicate_case(self):
        for count in (0, 2):
            def replace(rows):
                return rows[:self.row] + [rows[self.row]] * count + rows[self.row + 1:]
            self.assertFalse(abi.compare_profile(self.source, self.manifest, replace(self.cases),
                                                 replace(self.old), replace(self.new))[0])

    def test_other_references_and_suites_keep_plain_equality(self):
        for source, manifest in (([self.source[0], 'other'], self.manifest),
                                 (['other', self.source[1]], self.manifest),
                                 (self.source, harness.HERE / 'selected-cases.txt')):
            self.assertFalse(abi.compare_profile(source, manifest, self.cases, self.old, self.new)[0])
            self.assertTrue(abi.compare_profile(source, manifest, self.cases, self.new, self.new)[0])
