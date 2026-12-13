#!/usr/bin/env python3
import dataclasses
import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from quicperf_stats import parse_client_log_samples, write_samples  # noqa: E402
from test_quicperf_stats_multipath import MULTIPATH_LINE, SINGLE_PATH_LINE  # noqa: E402


def load_renderer():
    spec = importlib.util.spec_from_file_location("render_latest_results", ROOT / "tools" / "render-latest-results.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class RenderLatestResultsTests(unittest.TestCase):
    def render(self, line: str, sample_phase: str = "publication", stats_phase: str = "publication", extra_results: str = "") -> str:
        renderer = load_renderer()
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = Path(tmp)
            log = run_dir / "picoperf-download-syscall-loopback-1.client.log"
            log.write_text(line + "\n", encoding="utf-8")
            sample = dataclasses.replace(parse_client_log_samples(log)[0], phase=sample_phase, block_id="b1")
            below = dataclasses.replace(sample, sample_id="s2", multipath_status="path_below_share", minimum_path_share=0.009)
            write_samples(run_dir / "adaptive-samples.tsv", [sample, below] if sample.paths > 1 else [sample])
            (run_dir / "publication-results.tsv").write_text(
                "binary\tscenario\tnetwork\tpath_profile\tmetric\tselected_threads\tpublication_status\treason\n"
                "picoperf\tdownload\tsyscall\tloopback\tthroughput_gbps\t1\tpublishable\t\n" + extra_results,
                encoding="utf-8",
            )
            (run_dir / "row-stats.tsv").write_text(
                "binary\tscenario\tnetwork\tpath_profile\tmetric\tclient_threads\tphase\tsamples\tmedian\tp90\tp99\n"
                f"picoperf\tdownload\tsyscall\tloopback\tthroughput_gbps\t1\t{stats_phase}\t2\t1.3\t1.2\t1.1\n",
                encoding="utf-8",
            )
            return renderer.render_markdown(renderer.load_rows(run_dir), Path("results/test"), run_dir)

    def test_multipath_rows_name_paths_draft_and_status_counts(self):
        # The fixed suite publishes its publication samples; the adaptive
        # suite publishes a combined statistic over discovery and confirm.
        for sample_phase, stats_phase in (("publication", "publication"), ("discovery", "combined"), ("confirm", "combined")):
            markdown = self.render(MULTIPATH_LINE, sample_phase, stats_phase)

            self.assertIn("| Paths | Settle gap | Draft | Multipath status | Minimum path share |", markdown)
            self.assertIn("| 2 | 30 ms | draft-20 | all_paths_used 1, path_below_share 1 | 0.009 |", markdown)
            self.assertIn("no row ranks RFC 10069 implementations", markdown)

    def test_documented_multipath_gaps_are_listed_after_the_tables(self):
        markdown = self.render(
            MULTIPATH_LINE,
            extra_results="picoperf\tconnect\tsyscall\tloopback\tconnections_per_second\t\tunsupported\tmultipath_not_wired_for_scenario\n",
        )

        self.assertIn("Current run status: `complete`", markdown)
        self.assertNotIn("### Connect", markdown)
        self.assertIn("- connect: picoquic (`multipath_not_wired_for_scenario`)", markdown)
        self.assertLess(markdown.index("### Download"), markdown.index("## Unsupported Rows"))

    def test_other_unsupported_rows_leave_the_run_partial(self):
        markdown = self.render(
            MULTIPATH_LINE,
            extra_results="picoperf\tdownload\tiouring\tloopback\tthroughput_gbps\t\tunsupported\tmultipath_not_wired_for_scenario\n",
        )

        self.assertIn("Current run status: `partial`", markdown)

    def test_single_path_pages_have_no_path_columns(self):
        markdown = self.render(SINGLE_PATH_LINE)

        self.assertNotIn("Draft", markdown)
        self.assertIn("| picoquic |", markdown)


if __name__ == "__main__":
    unittest.main()
