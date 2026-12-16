#!/usr/bin/env python3
import importlib.util
import tempfile
import unittest
from unittest import mock
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MODULE_PATH = ROOT / "tools" / "quicperf_network_path.py"


def load_module():
    spec = importlib.util.spec_from_file_location("quicperf_network_path", MODULE_PATH)
    assert spec is not None
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


class NetworkProfileTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mod = load_module()

    def test_required_profiles_exist_and_validate(self):
        profiles = self.mod.load_profiles()
        for name in (
            "loopback",
            "dc-fabric-1ms",
            "lte-good",
            "5g-sub6-good",
            "5g-ucc-driving-replay",
            "5g-ucc-static-good",
            "5g-ucc-driving-good",
            "5g-ucc-driving-handover-heavy",
            "5g-ucc-driving-bursty-high",
            "5g-ucc-video-app-shaped",
            "5g-5gophers-walking-loop",
            "lte-ucc-static-good",
            "lte-ucc-pedestrian-replay",
            "lte-ucc-car-replay",
            "lte-ucc-tram-handover",
            "lte-ucc-train-adverse",
            "lte-ucc-congested",
        ):
            self.assertIn(name, profiles)
            profile = self.mod.profile_by_name(name)
            self.assertEqual(profile["name"], name)

    def test_loopback_plan_has_no_namespace_commands(self):
        profile = self.mod.profile_by_name("loopback")
        plan = self.mod.plan_commands(profile, "unit")
        self.assertEqual(plan["kind"], "loopback")
        self.assertEqual(plan["commands"], [])
        self.assertEqual(self.mod.bdp_window_bytes(profile), 0)

    def commands_in(self, plan, namespace):
        return [command[4:] for command in plan["commands"] if command[:4] == ["ip", "netns", "exec", namespace]]

    def test_namespace_plan_is_deterministic_and_shapes_both_directions(self):
        profile = self.mod.profile_by_name("lte-good")
        first = self.mod.plan_commands(profile, "unit")
        second = self.mod.plan_commands(profile, "unit")
        self.assertEqual(first, second)

        self.assertEqual(first["kind"], "namespace")
        router_ns = first["names"]["paths"][0]["router_ns"]
        downlink = self.mod.tc_replace_command(router_ns, "qprc0", profile, 50000000)
        uplink = self.mod.tc_replace_command(router_ns, "qprs0", profile, 12000000)
        self.assertIn("50000000bit", downlink)
        self.assertIn("12000000bit", uplink)
        self.assertIn(downlink, first["commands"])
        self.assertIn(uplink, first["commands"])
        self.assertGreaterEqual(self.mod.bdp_window_bytes(profile), 1024 * 1024)

    def test_two_path_plan_shapes_each_path_in_its_own_router(self):
        lte = self.mod.profile_by_name("lte-good")
        nr = self.mod.profile_by_name("5g-sub6-good")
        profile = self.mod.profile_by_name("lte-good+5g-sub6-good")
        plan = self.mod.plan_commands(profile, "unit")
        names = plan["names"]
        paths = names["paths"]
        self.assertEqual(len(paths), 2)
        self.assertNotEqual(paths[0]["router_ns"], paths[1]["router_ns"])
        self.assertEqual(names["client_address"], f"{paths[0]['client_address']},{paths[1]['client_address']}")

        for path, path_profile in zip(paths, (lte, nr)):
            shaping = [command for command in self.commands_in(plan, path["router_ns"]) if command[0] == "tc"]
            self.assertEqual(shaping, [
                self.mod.tc_replace_command(path["router_ns"], "qprc0", path_profile, int(path_profile["downlink_bps"]))[4:],
                self.mod.tc_replace_command(path["router_ns"], "qprs0", path_profile, int(path_profile["uplink_bps"]))[4:],
            ])
            # Forwarding is set once the router's interfaces are in place and up.
            router = self.commands_in(plan, path["router_ns"])
            forwarding = router.index(["sysctl", "-q", "-w", "net.ipv6.conf.all.forwarding=1"])
            self.assertGreater(forwarding, router.index(["ip", "link", "set", "qprc0", "up"]))
            self.assertGreater(forwarding, router.index(["ip", "link", "set", "qprs0", "up"]))

        client = self.commands_in(plan, names["client_ns"])
        routes = [command for command in client if command[:4] == ["ip", "-6", "route", "add"]]
        self.assertTrue(routes)
        # Only a socket bound to a path address reaches the server.
        self.assertTrue(all("table" in command for command in routes))
        for path in paths:
            self.assertIn(["ip", "-6", "rule", "add", "from", f"{path['client_address']}/128",
                           "table", path["table"], "pref", path["table"]], client)

        server = self.commands_in(plan, names["server_ns"])
        self.assertIn(["ip", "-6", "addr", "add", f"{names['server_address']}/128", "dev", "lo", "nodad"], server)
        for path in paths:
            self.assertIn(["ip", "-6", "route", "add", path["client_prefix"], "via", path["router_server_address"],
                           "dev", path["server_if"], "src", names["server_address"]], server)

        self.assertEqual(self.mod.rtt_us(profile), max(self.mod.rtt_us(lte), self.mod.rtt_us(nr)))
        self.assertEqual(self.mod.max_rate_bps(profile), self.mod.max_rate_bps(lte) + self.mod.max_rate_bps(nr))

    def test_failed_setup_stops_the_variation_processes_it_started(self):
        profile = self.mod.profile_by_name("lte-good+lte-good")
        started = mock.Mock(pid=4242)
        with tempfile.TemporaryDirectory() as directory, \
                mock.patch.object(self.mod.os, "geteuid", return_value=0), \
                mock.patch.object(self.mod, "run"), \
                mock.patch.object(self.mod.subprocess, "Popen", side_effect=[started, OSError("no fork")]), \
                mock.patch.object(self.mod, "cleanup_state") as cleanup:
            with self.assertRaises(OSError):
                self.mod.setup_namespace(profile, "unit", Path(directory) / "state.json", True, 1.0)
        self.assertEqual(cleanup.call_args.args[0]["variation_pids"], [4242])

    def test_multipath_profiles_refuse_loopback_and_too_many_paths(self):
        for name in ("loopback+lte-good", "+".join(["lte-good"] * 9)):
            with self.assertRaises(self.mod.NetworkPathError):
                self.mod.profile_by_name(name)

    def test_mobile_profiles_have_capacity_traces(self):
        for name in ("lte-good", "lte-congested", "5g-sub6-good", "5g-mmwave-bursty"):
            profile = self.mod.profile_by_name(name)
            self.assertGreater(len(profile.get("trace", [])), 1)
            self.assertGreater(self.mod.max_rate_bps(profile), int(profile["downlink_bps"]))

    def test_mobile_trace_steps_can_override_impairments(self):
        profile = self.mod.profile_by_name("lte-congested")
        step = profile["trace"][2]
        dynamic = self.mod.trace_step_profile(profile, step)
        self.assertEqual(dynamic["one_way_delay_us"], step["one_way_delay_us"])
        self.assertEqual(dynamic["loss_percent"], step["loss_percent"])
        command = self.mod.tc_replace_command("unit-ns", "qprc0", dynamic, int(step["downlink_bps"]))
        self.assertIn("85ms", command)
        self.assertIn("2.5000%", command)
        self.assertIn("2000000bit", command)

    def test_trace_sleep_seconds_preserves_default_and_supports_compressed_smoke(self):
        step = {"duration_ms": 2000}
        self.assertEqual(self.mod.trace_sleep_seconds(step, 1.0), 2.0)
        self.assertEqual(self.mod.trace_sleep_seconds(step, 0.001), 0.01)

    def test_public_cellular_profiles_are_loaded_from_secondary_profile_file(self):
        profile = self.mod.profile_by_name("5g-ucc-driving-replay")
        self.assertIn("source", profile)
        self.assertEqual(profile["source"]["name"], "UCC 5G production dataset")
        self.assertGreaterEqual(len(profile["trace"]), 30)
        self.assertTrue(any(step.get("event") == "handover-outage" for step in profile["trace"]))

        lte = self.mod.profile_by_name("lte-ucc-train-adverse")
        self.assertEqual(lte["source"]["name"], "UCC 4G LTE dataset")
        self.assertGreaterEqual(len(lte["trace"]), 30)
        self.assertTrue(any(step.get("event") == "handover-outage" for step in lte["trace"]))

        video = self.mod.profile_by_name("5g-ucc-video-app-shaped")
        self.assertIn("Netflix", video["source"]["input"])
        self.assertLessEqual(min(step["downlink_bps"] for step in video["trace"] if "downlink_bps" in step), 16000)

        walking = self.mod.profile_by_name("5g-5gophers-walking-loop")
        self.assertEqual(walking["source"]["name"], "5Gophers v1.0 dataset")
        self.assertIn("walking-trace.csv", walking["source"]["input"])
        self.assertTrue(any(step.get("event") == "handover-outage" for step in walking["trace"]))

    def test_public_cellular_switching_schedule_expands_every_requested_profile(self):
        requested = {
            "5g-5gophers-walking-loop",
            "5g-ucc-static-replay",
            "5g-ucc-static-good",
            "5g-ucc-driving-replay",
            "5g-ucc-driving-good",
            "5g-ucc-driving-congested",
            "5g-ucc-driving-bursty-high",
            "5g-ucc-driving-handover-heavy",
            "lte-ucc-static-good",
            "lte-ucc-pedestrian-replay",
            "lte-ucc-car-replay",
            "lte-ucc-tram-handover",
            "lte-ucc-train-adverse",
            "lte-ucc-congested",
        }
        profile = self.mod.profile_by_name("cellular-public-5g-lte-switching")
        self.assertEqual(profile["kind"], "namespace")
        self.assertEqual(profile["schedule"]["kind"], "sequence")
        segment_profiles = {segment["profile"] for segment in profile["schedule"]["segments"]}
        self.assertTrue(requested.issubset(segment_profiles))
        self.assertIn("5g-ucc-video-app-shaped", segment_profiles)

        trace_profiles = {step["segment_profile"] for step in profile["trace"]}
        self.assertTrue(requested.issubset(trace_profiles))
        expected_steps = 0
        for source_profile in segment_profiles:
            expected_steps += len(self.mod.profile_by_name(source_profile)["trace"])
        self.assertEqual(len(profile["trace"]), expected_steps)
        self.assertGreater(profile["schedule"]["total_duration_ms"], 0)

    def test_public_cellular_holdout_schedule_uses_same_profiles_in_different_order(self):
        primary = self.mod.profile_by_name("cellular-public-5g-lte-switching")
        holdout = self.mod.profile_by_name("cellular-public-5g-lte-holdout-switching")
        primary_order = [segment["profile"] for segment in primary["schedule"]["segments"]]
        holdout_order = [segment["profile"] for segment in holdout["schedule"]["segments"]]
        self.assertEqual(set(primary_order), set(holdout_order))
        self.assertNotEqual(primary_order, holdout_order)


if __name__ == "__main__":
    unittest.main()
