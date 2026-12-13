#!/usr/bin/env python3
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SUMMARY_HEADER = "binary\tscenario\tnetwork\tpath_profile\tstatus\treason\tmetric\tselected_threads\n"


class AuditPublicationRunTests(unittest.TestCase):
    def audit(self, row: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as tmp:
            sweep = Path(tmp) / "sweep"
            sweep.mkdir()
            (sweep / "saturation-summary.tsv").write_text(SUMMARY_HEADER + row + "\n", encoding="utf-8")
            (sweep / "saturation-samples.tsv").write_text("binary\tscenario\tnetwork\tpath_profile\tthreads\n", encoding="utf-8")
            return subprocess.run(
                [sys.executable, str(ROOT / "tools" / "audit-publication-run.py"), str(sweep), "--fail-on-unconverged"],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )

    def test_documented_multipath_unsupported_rows_pass(self):
        for binary, scenario, reason in (
            ("tcpperf", "download", "requires_multipath_adapter"),
            ("picoperf", "connect", "multipath_not_wired_for_scenario"),
            ("noqperf", "idle_footprint", "multipath_not_wired_for_scenario"),
        ):
            result = self.audit(f"{binary}\t{scenario}\tsyscall\tloopback\tunsupported\t{reason}\tmetric\t")

            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_other_unsupported_rows_still_fail(self):
        # A multipath reason on a binary or scenario that has multipath is a bug.
        for binary, scenario, reason in (
            ("picoperf", "download", "requires_duration_mode_adapter_api"),
            ("picoperf", "download", "requires_multipath_adapter"),
            ("picoperf", "download", "multipath_not_wired_for_scenario"),
        ):
            result = self.audit(f"{binary}\t{scenario}\tsyscall\tloopback\tunsupported\t{reason}\tmetric\t")

            self.assertNotEqual(result.returncode, 0, f"{binary} {scenario} {reason}")


if __name__ == "__main__":
    unittest.main()
