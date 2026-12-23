"""Network-free tests for the video POST controller."""
import contextlib
import csv
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import MagicMock, patch

import video_api_benchmark as bench


class FakeRemote:
    def __init__(self, role):
        self.label = role
        self.downloads = []

    def is_connected(self):
        return True

    def download(self, src, dst):
        self.downloads.append(src)
        marker = "role=server " if self.label == "server" else ""
        dst.write_text(f"[video_result] {marker}success=1 frames=30\n", encoding="utf8")


class Benchmark(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.a = bench.parse_args(["--duration", "1", "--cooldown-s", "0"])
        self.cases = list(bench.plan(self.a))
        self.remotes = {role: FakeRemote(role) for role in ("client", "server")}
        self.dirs = dict(client="/board dir", server="/server")

    def test_plan(self):
        a = bench.parse_args(["--iterations", "2", "--resolutions", *bench.PROFILES,
                              "--modes", "rmnet", "agg", "usb", "--schedulers", *bench.SCHEDULERS])
        cases = list(bench.plan(a))
        per_round = len(bench.SCHEDULERS) + 2
        self.assertEqual([(c["resolution"], c["iteration"]) for c in cases],
                         [(p, i) for p in bench.PROFILES for i in (1, 2) for _ in range(per_round)])
        self.assertEqual(cases[per_round+1]["scheduler"], "original_minrtt")
        self.assertEqual(sum(c["scheduler"] == "damps" for c in cases), 6)
        for case in cases:
            cmds = bench.commands(a, case, "video-id")
            self.assertEqual(cmds["client"].count("--interface"), 2 if case["mode"]=="agg" else 1)
            self.assertIn("--port 18470", cmds["server"])
            self.assertIn("--timeout-ms 300000", cmds["server"])
            self.assertIn("--loop", cmds["client"])
            self.assertEqual("--damps-deadline-ms 50" in cmds["client"], case["scheduler"] in bench.DEADLINE_SCHEDULERS)
            self.assertIn("--max-backlog-ms 500", cmds["client"])

    def test_resolution_shortcut(self):
        for profiles in (["1080p"], ["2k", "4k"], ["4k", "2k"]):
            a = bench.parse_args([*profiles, "--iterations", "2"])
            sched = list(bench.SCHEDULERS)
            expected = [(p, s) for p in profiles for s in sched + sched[1:] + sched[:1]]
            self.assertEqual([(c["resolution"], c["scheduler"]) for c in bench.plan(a)], expected)
        self.assertEqual(bench.parse_args(["--resolutions", "2k"]).schedulers, ["adaptive"])
        self.assertEqual(bench.parse_args(["2K", "--schedulers", "ecf"]).schedulers, ["ecf"])
        with contextlib.redirect_stderr(io.StringIO()):
            for args in (["2k", "2K"], ["720p"], ["4k", "--resolutions", "2k"]):
                with self.assertRaises(SystemExit):
                    bench.parse_args(args)

    def test_cadamps(self):
        a = bench.parse_args(["--schedulers", "cadamps", "damps", "--price", "usb0=0.2",
                              "--price", "rmnet_data0=2", "--cadamps-budget", "4"])
        ca, d = list(bench.plan(a))
        cmd = bench.commands(a, ca, "test")["client"]
        self.assertIn("--price rmnet_data0=2.0 --price usb0=0.2", cmd)
        self.assertIn("--cadamps-budget 4.0", cmd)
        self.assertNotIn("--price", bench.commands(a, d, "test")["client"])
        self.assertEqual(bench.parse_args(["--schedulers", "cadamps"]).prices,
                         {"rmnet_data0": 1, "usb0": 3})
        with patch.object(bench, "checked") as check:
            bench.preflight(a, {"client": MagicMock()}, self.dirs)
            self.assertIn("--cadamps-budget", check.call_args.args[2])
        log = ("[cadamps] deadline_ms=50 batches=4 scheduled=20 fallback=2 sampled=18 estimated_on_time=16 "
               "price0=2 price1=0.2 budget=4 deferred=2 over_budget=1 slot_cost=15.2 excess=0.2 unmapped=0")
        self.assertEqual(bench.cadamps_diagnostics(log, a)["cadamps_deferred"], 2)
        for bad in ("", log.replace("price0=2", "price0=3"), log.replace("budget=4", "budget=3"),
                    log.replace("unmapped=0", "unmapped=1"), log.replace("cadamps", "damps")):
            with self.assertRaises(ValueError):
                bench.cadamps_diagnostics(bad, a)
        with contextlib.redirect_stderr(io.StringIO()):
            for args in (["--price", "usb0=1"], ["--cadamps-budget", "0"],
                         ["--cadamps-budget", "nan"], ["--price", "usb0=3", "--price", "other=1"]):
                with self.assertRaises(SystemExit):
                    bench.parse_args(["--schedulers", "cadamps", *args])

    def test_damps(self):
        a = bench.parse_args(["--schedulers", "damps", "ecf", "--damps-deadline-ms", "35"])
        damps, ecf = list(bench.plan(a))
        self.assertIn("--damps-deadline-ms 35", bench.commands(a, damps, "test")["client"])
        self.assertNotIn("damps", bench.commands(a, ecf, "test")["client"])
        with patch.object(bench, "checked") as check:
            bench.preflight(a, {"client": MagicMock()}, self.dirs)
            self.assertIn("--damps-deadline-ms", check.call_args.args[2])
        invalid = dict(client=dict(scheduler="damps", resolution="1080p", damps_deadline_ms=50),
                       network={}, playback={})
        with patch.object(bench.video_metrics, "write_metrics", return_value=(invalid, 0)):
            with self.assertRaisesRegex(ValueError, "planned settings"):
                bench.measure(a, damps, self.root)

    def test_damps_transport_confirmation(self):
        log = "[damps] deadline_ms=35 batches=4 scheduled=20 fallback=2 sampled=18 estimated_on_time=16"
        self.assertEqual(bench.damps_diagnostics(log, 35)["damps_fallback"], 2)
        for stale in ("", log + "\n" + log, log.replace("=35", "=50"),
                      log.replace("scheduled=20", "scheduled=0")):
            with self.assertRaises(ValueError):
                bench.damps_diagnostics(stale, 35)

    def test_preview_and_validation(self):
        with patch.object(bench, "remote_for") as connect, contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(bench.main([]), 0)
            connect.assert_not_called()
        with contextlib.redirect_stderr(io.StringIO()):
            for args in (["--quic-port", "0"], ["--buffer-ms", "3100"],
                         ["--schedulers", "ecf", "ecf"], ["--price", "usb0=nan"],
                         ["--damps-deadline-ms", "0"], ["--damps-deadline-ms", "10001"],
                         ["--duration", "0"], ["--max-backlog-ms", "0"],
                         ["--effective-share-pct", "nan"], ["--run", "--check"]):
                with self.assertRaises(SystemExit):
                    bench.parse_args(args)

    def transfer(self):
        bench.transfer(self.a, self.remotes, self.dirs, "video-123",
                       bench.commands(self.a, self.cases[0], "video-123"), self.root)

    def test_preflight_needs_sftp(self):
        for remote in self.remotes.values():
            remote.client = MagicMock()
        self.remotes["client"].client.open_sftp.side_effect = OSError("disabled")
        with patch.object(bench, "checked") as check:
            with self.assertRaisesRegex(RuntimeError, "client SFTP preflight"):
                bench.preflight(self.a, self.remotes, self.dirs)
        self.assertIn("1080p.idx", check.call_args.args[2])
        self.assertIn("usb0", check.call_args.args[2])

    def test_interrupt_stops_both(self):
        with patch.object(bench, "launch"), patch.object(bench, "stop") as stop, \
                patch.object(bench, "status", side_effect=["ready", KeyboardInterrupt]):
            with self.assertRaises(KeyboardInterrupt):
                self.transfer()
        self.assertEqual({call.args[0].label for call in stop.call_args_list}, {"client", "server"})

    def test_transfer_order(self):
        events = []
        def record(remote, *args):
            events.append(remote.label)
        def state(remote, *args):
            if len(events) == 1:
                events.append("ready")
                return "ready"
            return 0
        with patch.object(bench, "launch", record), patch.object(bench, "status", state):
            self.transfer()
        self.assertEqual(events, ["server", "ready", "client"])
        self.assertTrue((self.root/"server"/"stall_events.csv").exists())
        self.assertTrue((self.root/"client"/"client_result.json").exists())

    def test_server_timeout(self):
        with patch.object(bench, "launch") as launch, patch.object(bench, "stop") as stop, \
                patch.object(bench, "status", return_value="running"), \
                patch.object(bench.time, "monotonic", side_effect=[0, 16]):
            with self.assertRaisesRegex(RuntimeError, "readiness timeout"):
                self.transfer()
        self.assertEqual(launch.call_count, 1)
        self.assertEqual(stop.call_args.args[0].label, "server")
        self.assertFalse(self.remotes["client"].downloads)

    def test_client_failure(self):
        with patch.object(bench, "launch"), patch.object(bench, "stop") as stop, \
                patch.object(bench, "status", side_effect=["ready", 2]):
            with self.assertRaisesRegex(RuntimeError, "client exited 2"):
                self.transfer()
        self.assertEqual(stop.call_args.args[0].label, "server")
        self.assertTrue(all(r.downloads for r in self.remotes.values()))

    def test_retry_and_grouping(self):
        self.a.retries = 1
        p = dict(buffer_ms=500, resume_ms=200, stall_threshold_ms=100, max_buffer_ms=3000,
                 decodable_fps=30, dependency_lost=0, keyframe_loss_ratio=0,
                 mean_keyframe_recovery_us=None, awaiting_keyframe=0,
                 missing_ratio=0, effective_fps=30, startup_us=466666, stalls=0, stall_ratio=0)
        n = dict(complete=True, source_mbps=20, receive_mbps=20, retrans_bytes=1,
                 reinjected_bytes=0, wire_bytes=2000, estimated_cost=None,
                 paths=[dict(interface="rmnet_data0", stream_packet_bytes=20), dict(interface="usb0", stream_packet_bytes=80)])
        m = dict(client=dict(planned=30, max_backlog_ms=500, expired=0, inflight_peak=3, resolution="1080p", scheduler="adaptive", dropped=0),
                 playback=p, network=n, latency=dict(delivery_us=None), delivery_deadlines_ms=None,
                 clock=dict(valid=False, reasons=["unsynchronized"]),
                 resources={role: dict(cpu_pct=10) for role in self.remotes})
        with patch.object(bench, "transfer", side_effect=[RuntimeError("retry"), None]), \
                patch.object(bench.video_metrics, "write_metrics", return_value=(m, 30)):
            self.assertEqual(bench.batch(self.a, self.cases, self.remotes, self.dirs, self.root), 0)
            n["paths"].pop()
            self.assertFalse(bench.measure(self.a, self.cases[0], self.root)["paths_match"])
            m["client"]["planned"] = 100
            with self.assertRaisesRegex(ValueError, "planned settings"):
                bench.measure(self.a, self.cases[0], self.root)
        with (self.root/"summary.csv").open(encoding="utf-8-sig") as f:
            row, = csv.DictReader(f)
        self.assertEqual((row["cases"], row["attempts"], row["successful"]), ("1", "2", "1"))
        self.assertEqual(row["mean_effective_fps"], "30")
        self.assertEqual(row["mean_delivery_p99_us"], "")
        self.assertEqual(row["clock_and_paths_valid"], "0")
        tokens = {json.loads(f.read_text())["remote_prefix"] for f in self.root.glob("*/commands.json")}
        self.assertEqual(len(tokens), 2)

    def test_raw_bytes_and_effective_threshold(self):
        n = dict(complete=True, active_interface_sets=[["usb0", "rmnet_data0"]],
                 paths=[dict(interface="rmnet_data0", stream_packet_bytes=3000000000),
                        dict(interface="usb0", stream_packet_bytes=1200)])
        result = bench.classify_paths(n, "agg", 1)
        self.assertEqual(result["usb_pct"], 0)
        self.assertTrue(result["dual_used"])
        self.assertFalse(result["effective_dual"])
        n["paths"].append(dict(interface="usb0", stream_packet_bytes=50000000))
        self.assertTrue(bench.classify_paths(n, "agg", 1)["effective_dual"])
        n["complete"] = False
        self.assertIsNone(bench.classify_paths(n, "agg", 1)["dual_used"])

    def test_all_successes_and_dual_only(self):
        from collections import defaultdict
        rows = []
        for i, (delay, used) in enumerate([(40000, True), (200000, False), (None, None)]):
            rows.append(defaultdict(lambda: None, iteration=i+1, resolution="1080p", mode="agg",
                        scheduler="ecf", status="ok", delivery_p95_us=delay, clock_valid=delay is not None,
                        paths_match=bool(used), active_together=True, paths_complete=used is not None,
                        dual_used=used, effective_dual=used, effective_fps=30-i, awaiting_keyframe=0))
        bench.summaries(self.root, rows)
        def read(name):
            with (self.root/name).open(encoding="utf-8-sig") as f:
                row, = csv.DictReader(f)
            return row
        all_cases, dual = read("summary.csv"), read("summary_dual.csv")
        self.assertEqual(all_cases["mean_delivery_p95_us"], "120000")
        self.assertEqual(all_cases["mean_effective_fps"], "29")
        self.assertEqual(all_cases["dual_ratio"], "0.5")
        self.assertEqual(all_cases["incomplete_paths"], "1")
        self.assertEqual(dual["mean_delivery_p95_us"], "40000")
        self.assertEqual(dual["included"], "1")

    def test_watchdog_locally(self):
        bash = os.getenv("VIDEO_TEST_BASH") or (shutil.which("bash") if os.name != "nt" else None)
        if not bash:
            self.skipTest("set VIDEO_TEST_BASH to a Git Bash executable on Windows")
        for name, cmd, expected in [("early", "exit 7", 7), ("late", "exec sleep 15", 124),
                                    ("success", "echo done", 0)]:
            folder = self.root/name
            folder.mkdir()
            result = subprocess.run([bash, "-c", bench.WATCHDOG, "video", name, "1", "bash", "-c", cmd],
                                    cwd=self.root, capture_output=True, timeout=10)
            self.assertEqual(result.returncode, expected, result.stderr)
            self.assertEqual(int((folder/"status").read_text()), expected)


if __name__ == "__main__":
    unittest.main()
