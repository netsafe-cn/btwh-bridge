# -*- coding: utf-8 -*-
"""The C++ selftest suites, compiled and run on the host.

The board runs the same suites (serial command `selftest`); this closes the
window where a broken check - like the wrong "expand fits exactly" expectation
that shipped with the discovery suite - could sit unexecuted until the first
flash. Skipped, not failed, when no host C++ compiler is available: a machine
without g++/clang++/ziglang still gets the full Python suite.
"""
import pathlib
import subprocess
import sys
import unittest

TOOLS = pathlib.Path(__file__).resolve().parents[2] / "firmware" / "bridge" / "tools"
RUNNER = TOOLS / "host_selftest.py"


class HostSelftest(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.proc = subprocess.run(
            [sys.executable, str(RUNNER), "--force"],
            capture_output=True, text=True, timeout=300)
        if cls.proc.returncode == 2:
            raise unittest.SkipTest("no host C++ compiler (g++/clang++/ziglang)")

    def test_suites_pass(self):
        # Echo the per-suite lines: a green run used to say nothing about which suites executed,
        # so "the guard suite never ran" and "the guard suite passed" looked identical in CI.
        if self.proc.stdout:
            print(self.proc.stdout)
        self.assertEqual(self.proc.returncode, 0,
                         "host selftest exited %d\n%s%s"
                         % (self.proc.returncode, self.proc.stdout, self.proc.stderr))

    def test_totals_match_the_board(self):
        # proto 64 + net 16 + mqtt 45 + rules 76 + provision 19 + discovery 191 + recover 25
        # + wifistat 42 + guard 13 + ota command 14 = 516. If these drift, update this number AND the board result
        # in AGENTS.md - the two must stay in lockstep or one of them is no longer running what it
        # claims. A new suite that is reported but not added to the total keeps this number green,
        # which is how the guard suite (13 checks) was invisible for exactly one CI run.
        #
        # 471 -> 478 when min_free_heap became a published attribute: discovery checks seven
        # things per entity (topic, state topic, availability wiring, unit, device, and two
        # more), so one new entity adds seven. The previous jump, 453 -> 471, came from adding
        # fault_text and boot_reason (two entities, +14) plus a field each in net and mqtt (+4).
        # This case never fails locally because it skips when no host compiler is present -
        # which is exactly the machine a contributor runs `run_tests.py` on, so only CI sees it.
        self.assertIn("host selftest passed: 516 checks", self.proc.stdout)


if __name__ == "__main__":
    unittest.main()
