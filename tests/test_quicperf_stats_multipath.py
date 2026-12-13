#!/usr/bin/env python3
import dataclasses
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from quicperf_stats import group_samples, load_samples, parse_client_log_samples, write_samples  # noqa: E402


# A picoperf 2-path download result line, shortened in adapter_features.
MULTIPATH_LINE = (
    "quicperf_result library=picoquic scenario=download role=client network=syscall address=loopback "
    "local_address=loopback remote_address=loopback threads=1 build_profile=native-lto window_profile=default "
    "congestion_profile=path-auto network_profile=syscall path_profile=loopback app_chunk=262144 "
    "server_connections=1 tls_verify_mode=disabled tls_cert_profile=ed25519 adapter_features=cc=cubic "
    "initial_cwnd_packets=0 ack_frequency_packets=0 socket_sndbuf_requested=67108864 "
    "socket_sndbuf_effective=8388608 socket_rcvbuf_requested=67108864 socket_rcvbuf_effective=8388608 "
    "scenario_profile=default loss_drop_every_packets=0 loss_warmup_packets=128 paths=2 path_settle_us=30000 "
    "multipath_status=all_paths_used minimum_path_share=0.122373 units_per_thread=4194304 "
    "total_units=4194304 wall_seconds=0.024736926 throughput_gbps=1.356451"
)
SINGLE_PATH_LINE = MULTIPATH_LINE.replace(
    "paths=2 path_settle_us=30000 multipath_status=all_paths_used minimum_path_share=0.122373 ", "paths=1 "
)


class QuicperfStatsMultipathTests(unittest.TestCase):
    def parse_line(self, line: str):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "picoperf-download-syscall-loopback-1.client.log"
            path.write_text(line + "\n", encoding="utf-8")
            return parse_client_log_samples(path)

    def test_path_fields_survive_a_samples_file(self):
        multipath, single = self.parse_line(MULTIPATH_LINE)[0], self.parse_line(SINGLE_PATH_LINE)[0]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "samples.tsv"
            write_samples(path, [multipath, single])
            loaded_multipath, loaded_single = load_samples(path)

        self.assertEqual(
            (loaded_multipath.paths, loaded_multipath.path_settle_us, loaded_multipath.multipath_status, loaded_multipath.minimum_path_share),
            (2, 30000, "all_paths_used", 0.122373),
        )
        self.assertEqual(
            (loaded_single.paths, loaded_single.path_settle_us, loaded_single.multipath_status, loaded_single.minimum_path_share),
            (1, None, "", None),
        )

    def test_a_row_never_mixes_path_settings(self):
        multipath = self.parse_line(MULTIPATH_LINE)[0]
        other_gap = dataclasses.replace(multipath, path_settle_us=5000)

        self.assertEqual(len(group_samples([multipath, dataclasses.replace(multipath)])), 1)
        with self.assertRaises(ValueError):
            group_samples([multipath, self.parse_line(SINGLE_PATH_LINE)[0]])
        with self.assertRaises(ValueError):
            group_samples([multipath, other_gap])


if __name__ == "__main__":
    unittest.main()
