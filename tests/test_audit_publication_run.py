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
        for reason in ("requires_multipath_adapter", "multipath_not_wired_for_scenario"):
            result = self.audit(f"picoperf\tconnect\tsyscall\tloopback\tunsupported\t{reason}\tconnections_per_second\t")

            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_other_unsupported_rows_still_fail(self):
        result = self.audit("picoperf\tdownload\tsyscall\tloopback\tunsupported\trequires_duration_mode_adapter_api\tthroughput_gbps\t")

        self.assertNotEqual(result.returncode, 0)


if __name__ == "__main__":
    unittest.main()
