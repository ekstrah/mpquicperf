#!/usr/bin/env python3
import argparse
import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
MODULE_PATH = ROOT / "tools" / "quicperf_network_validate.py"


def load_module():
    spec = importlib.util.spec_from_file_location("quicperf_network_validate", MODULE_PATH)
    assert spec is not None
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


class NetworkValidateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mod = load_module()

    def test_parse_ping_summary_with_rtt(self):
        output = """
64 bytes from 2001:db8::1: icmp_seq=1 ttl=63 time=45.1 ms
64 bytes from 2001:db8::1: icmp_seq=2 ttl=63 time=46.2 ms
--- 2001:db8::1 ping statistics ---
40 packets transmitted, 39 received, 2.5% packet loss, time 798ms
rtt min/avg/max/mdev = 30.100/45.250/80.500/9.125 ms
"""
        parsed = self.mod.parse_ping(output)
        self.assertEqual(parsed["transmitted"], 40)
        self.assertEqual(parsed["received"], 39)
        self.assertEqual(parsed["loss_percent"], 2.5)
        self.assertEqual(parsed["rtt_avg_ms"], 45.250)
        self.assertEqual(parsed["rtt_mdev_ms"], 9.125)
        self.assertEqual(parsed["rtt_samples"], 2)
        self.assertAlmostEqual(parsed["rtt_p50_ms"], 45.65)

    def test_profile_expectations_compute_roundtrip_loss_bdp_and_trace_average(self):
        profile = {
            "kind": "namespace",
            "name": "unit",
            "one_way_delay_us": 50000,
            "one_way_jitter_us": 25000,
            "loss_percent": 0.7,
            "downlink_bps": 8000000,
            "uplink_bps": 2000000,
            "queue_bdp": 2.0,
            "mtu_bytes": 1500,
            "trace": [
                {"duration_ms": 100, "downlink_bps": 10000000, "uplink_bps": 1000000},
                {"duration_ms": 300, "downlink_bps": 2000000, "uplink_bps": 500000},
            ],
        }
        exp = self.mod.profile_expectations(profile)
        self.assertAlmostEqual(exp["roundtrip_loss_percent"], 1.3951, places=3)
        self.assertEqual(exp["rtt_ms"], 100.0)
        self.assertEqual(exp["downlink_bdp_bytes"], 100000)
        self.assertEqual(exp["downlink_trace_avg_bps"], 4000000)
        self.assertGreaterEqual(exp["downlink_queue_packets"], 32)

    def test_classify_warns_on_large_rtt_deviation(self):
        profile = {
            "kind": "namespace",
            "name": "unit",
            "one_way_delay_us": 10000,
            "one_way_jitter_us": 1000,
            "loss_percent": 0.0,
            "downlink_bps": 100000000,
            "uplink_bps": 100000000,
            "queue_bdp": 1.0,
            "mtu_bytes": 1500,
            "trace": [],
        }
        exp = self.mod.profile_expectations(profile)
        ping = self.mod.ProbeResult("ok", {"received": 10, "loss_percent": 0.0, "rtt_avg_ms": 100.0}, "", "")
        good = [self.mod.ProbeResult("ok", {"throughput_bps": 1.0, "loss_percent": 0.0}, "", "")]
        qdisc = {"status": "ok", "reasons": []}
        status, reasons = self.mod.classify_profile(profile, exp, qdisc, qdisc, ping, good, good, good, good)
        self.assertEqual(status, "warn")
        self.assertTrue(any(reason.startswith("rtt_avg_outside_tolerance") for reason in reasons))

    def test_probe_summary_includes_tail_and_spread(self):
        results = [
            self.mod.ProbeResult("ok", {"throughput_bps": 10.0}, "", ""),
            self.mod.ProbeResult("ok", {"throughput_bps": 20.0}, "", ""),
            self.mod.ProbeResult("ok", {"throughput_bps": 30.0}, "", ""),
            self.mod.ProbeResult("ok", {"throughput_bps": 40.0}, "", ""),
        ]
        summary = self.mod.summarize_probe_results(results, "throughput_bps")
        self.assertEqual(summary["p50"], 25.0)
        self.assertEqual(summary["p90"], 10.0)
        self.assertEqual(summary["p99"], 10.0)
        self.assertGreater(summary["cv"], 0.0)

    def test_loss_summary_bad_tail_stays_high_tail(self):
        results = [
            self.mod.ProbeResult("ok", {"loss_percent": 1.0}, "", ""),
            self.mod.ProbeResult("ok", {"loss_percent": 2.0}, "", ""),
            self.mod.ProbeResult("ok", {"loss_percent": 3.0}, "", ""),
            self.mod.ProbeResult("ok", {"loss_percent": 4.0}, "", ""),
        ]
        summary = self.mod.summarize_probe_results(results, "loss_percent")
        self.assertEqual(summary["p90"], 4.0)
        self.assertEqual(summary["p99"], 4.0)

    def test_classify_fails_when_tcp_exceeds_shaped_rate(self):
        profile = {
            "kind": "namespace",
            "name": "unit",
            "one_way_delay_us": 10000,
            "one_way_jitter_us": 0,
            "loss_percent": 0.0,
            "downlink_bps": 1000000,
            "uplink_bps": 1000000,
            "queue_bdp": 1.0,
            "mtu_bytes": 1500,
            "trace": [],
        }
        exp = self.mod.profile_expectations(profile)
        ping = self.mod.ProbeResult("ok", {"received": 10, "loss_percent": 0.0, "rtt_avg_ms": 20.0}, "", "")
        too_fast = [self.mod.ProbeResult("ok", {"throughput_bps": 2000000.0, "loss_percent": 0.0, "target_bps": 500000.0}, "", "")]
        normal = [self.mod.ProbeResult("ok", {"throughput_bps": 500000.0, "loss_percent": 0.0, "target_bps": 500000.0}, "", "")]
        qdisc = {"status": "ok", "reasons": []}
        status, reasons = self.mod.classify_profile(profile, exp, qdisc, qdisc, ping, too_fast, normal, normal, normal)
        self.assertEqual(status, "fail")
        self.assertTrue(any(reason.startswith("tcp_downlink_above_shaped_rate") for reason in reasons))

    def test_qdisc_validation_matches_expected_netem_json(self):
        profile = {
            "kind": "namespace",
            "name": "unit",
            "one_way_delay_us": 22500,
            "one_way_jitter_us": 8000,
            "jitter_correlation_percent": 35,
            "loss_percent": 0.08,
            "loss_correlation_percent": 25,
            "downlink_bps": 50000000,
            "uplink_bps": 12000000,
            "queue_bdp": 1.5,
            "mtu_bytes": 1500,
            "trace": [],
        }
        qdisc = {
            "downlink": [
                {
                    "kind": "netem",
                    "options": {
                        "limit": self.mod.network_path.queue_packets(profile, 50000000),
                        "delay": {"delay": 0.0225, "jitter": 0.008},
                        "loss-random": {"loss": 0.0008},
                        "rate": {"rate": 6250000},
                    },
                }
            ],
            "uplink": [
                {
                    "kind": "netem",
                    "options": {
                        "limit": self.mod.network_path.queue_packets(profile, 12000000),
                        "delay": {"delay": 0.0225, "jitter": 0.008},
                        "loss-random": {"loss": 0.0008},
                        "rate": {"rate": 1500000},
                    },
                }
            ],
        }
        result = self.mod.validate_qdisc_snapshot(profile, qdisc)
        self.assertEqual(result["status"], "ok")

    def test_idle_host_gate_finds_this_repository_benchmarks(self):
        ps_output = "\n".join([
            "    PID    PPID    PGID STAT     ELAPSED CMD",
            "    100       1     100 S          01:00 bash tools/run-benchmarks.sh",
            "    101     100     100 S          00:10 taskset -c 2 /home/u/mpquicperf/build/bin/picoperf server syscall loopback download",
            "    102     100     100 S          00:10 ip netns exec qpc-1 build/bin/noqperf client iouring loopback download",
            "    103       1     103 S          00:30 python3 tools/run-adaptive-publication-suite.py",
            "    104       1     104 S          00:30 perf record -g",
            "    105       1     105 S          00:30 python3 tools/quicperf_network_validate.py --require-idle-host",
            "    106       1     106 S          00:30 vim notes-about-picoperf.txt",
        ])
        found = [line.split()[0] for line in self.mod.benchmark_process_lines(ps_output, 105)]
        self.assertEqual(found, ["100", "101", "102", "103"])

    def test_path_traffic_must_cross_its_own_router_only(self):
        before = [{"downlink": 0, "uplink": 0}, {"downlink": 5, "uplink": 5}]
        self.assertEqual(self.mod.path_traffic_reasons(0, before, [{"downlink": 1000, "uplink": 800}, {"downlink": 7, "uplink": 5}]), [])
        self.assertEqual(self.mod.path_traffic_reasons(0, before, [{"downlink": 0, "uplink": 800}, {"downlink": 1005, "uplink": 5}]),
                         ["downlink_missed_own_router"])
        self.assertEqual(self.mod.path_traffic_reasons(0, before, [{"downlink": 1000, "uplink": 800}, {"downlink": 5, "uplink": 405}]),
                         ["uplink_crossed_other_router"])

    def test_each_path_is_probed_from_its_own_address_through_its_own_router(self):
        mod = self.mod
        profile = mod.network_path.profile_by_name("lte-good+5g-sub6-good")
        names = mod.network_path.namespace_names(profile, "unit")
        state = {**names, "kind": "namespace"}
        probes = []
        client_of_router = {path["router_ns"]: path["client_address"] for path in names["paths"]}

        # A router counts the probes sent from or to its path's client address.
        def packets(router_ns):
            client = client_of_router[router_ns]
            count = sum(client in (kwargs.get("source"), kwargs.get("sender_addr"), kwargs.get("receiver_addr"))
                        for _, kwargs in probes)
            return {"downlink": count, "uplink": count}

        def probe(kind):
            def run(**kwargs):
                probes.append((kind, kwargs))
                return mod.ProbeResult("ok", {"loss_percent": 0.0}, "", "")
            return run

        with tempfile.TemporaryDirectory() as tmp:
            args = argparse.Namespace(
                out_dir=Path(tmp), no_variation=True, samples=1, ping_count=1, ping_interval=0.02,
                tcp_bytes=1000, tcp_target_seconds=1.0, tcp_min_bytes=1, tcp_max_bytes=1000,
                udp_seconds=1.0, udp_rate_fraction=0.25, udp_min_bps=1000, udp_max_bps=1000000,
                udp_payload_bytes=1200, probe_timeout=1.0,
            )
            with mock.patch.object(mod, "setup_profile", return_value=state), \
                    mock.patch.object(mod, "cleanup_profile") as cleanup, \
                    mock.patch.object(mod.network_path, "snapshot_state"), \
                    mock.patch.object(mod, "collect_qdisc_state", side_effect=lambda router_ns: {"router": router_ns}), \
                    mock.patch.object(mod, "router_packets", side_effect=packets), \
                    mock.patch.object(mod, "run", return_value=subprocess.CompletedProcess([], 2, "", "unreachable")), \
                    mock.patch.object(mod, "run_ping_probe", side_effect=probe("ping")), \
                    mock.patch.object(mod, "run_tcp_probe", side_effect=probe("tcp")), \
                    mock.patch.object(mod, "run_udp_probe", side_effect=probe("udp")):
                results = mod.validate_profile("lte-good+5g-sub6-good", args, "unit", 42000)

        cleanup.assert_called_once_with(state)
        self.assertEqual([result["profile"] for result in results],
                         ["lte-good+5g-sub6-good[0]", "lte-good+5g-sub6-good[1]"])
        self.assertEqual(len(probes), 10)
        for result in results:
            self.assertFalse([reason for reason in result["reasons"] if "router" in reason or "unbound" in reason])
        # Static paths are judged by their static values, on their own ports.
        lte = mod.network_path.profile_by_name("lte-good")
        self.assertEqual(results[0]["expectations"]["rtt_ms"], mod.network_path.rtt_us(lte) / 1000.0)
        ports = [{kwargs["port"] for kind, kwargs in path_probes if kind != "ping"} for path_probes in (probes[:5], probes[5:])]
        self.assertFalse(ports[0] & ports[1])
        server = names["server_address"]
        for path, path_probes in zip(names["paths"], (probes[:5], probes[5:])):
            client = path["client_address"]
            for kind, kwargs in path_probes:
                if kind == "ping":
                    self.assertEqual((kwargs["source"], kwargs["address"]), (client, server))
                else:
                    self.assertIn((kwargs["sender_addr"], kwargs["receiver_addr"]), {(client, server), (server, client)})
                    self.assertEqual(kwargs["receiver_ns"] == names["client_ns"], kwargs["receiver_addr"] == client)


if __name__ == "__main__":
    unittest.main()
