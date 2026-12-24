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

    def test_frame_deadline_and_edf(self):
        a = bench.parse_args(["1080p", "--schedulers", "damps", "cadamps", "ecf",
                              "--deadline-mode", "frame", "--damps-edf"])
        for case in bench.plan(a):
            cmd = bench.commands(a, case, "test")["client"]
            enabled = case["scheduler"] != "ecf"
            self.assertEqual("--deadline-mode frame --frame-deadline-ms 200" in cmd, enabled)
            self.assertEqual("--damps-edf" in cmd, enabled)
        a = bench.parse_args(["1080p", "--schedulers", "damps", "--deadline-mode", "random"])
        cmd = bench.commands(a, list(bench.plan(a))[0], "test")["client"]
        self.assertIn("--deadline-mode random", cmd)
        self.assertNotIn("--frame-deadline-ms", cmd)
        for args in (["--damps-edf"], ["1080p", "--frame-deadline-ms", "0"],
                     ["1080p", "--deadline-mode", "random", "--frame-deadline-ms", "100"]):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                bench.parse_args(args)

    def test_experiment_scope_and_diagnostics(self):
        a = bench.parse_args(["1080p", "--drop-policy", "predictive", "--frame-deadline-ms", "120",
                              "--cadamps-solver", "lp", "--damps-feedback", "timestamp"])
        for case in bench.plan(a):
            cmd = bench.commands(a, case, "example")["client"]
            self.assertIn("--drop-policy predictive --prediction-ms 120", cmd)
            self.assertEqual("--damps-feedback timestamp" in cmd, case["scheduler"] in ("damps", "cadamps"))
            self.assertEqual("--cadamps-solver lp --scheduler-seed 42" in cmd, case["scheduler"] == "cadamps")
        log = "[damps_rx] actual=2 estimated=4 uncertain=1 unavailable=5\n"
        log += "[cadamps_lp] solves=8 failed=0 draws=4 solve_us=10"
        row = bench.experiment_diagnostics(log, a, "cadamps")
        self.assertEqual(row["rx_coverage"], .25)
        self.assertEqual(row["lp_solves"], 8)
        self.assertEqual(bench.experiment_diagnostics(log.replace("actual=2", "actual=0"),
                         a, "damps")["feedback_used"], "estimate")
        self.assertEqual(row["feedback_used"], "mixed")
        self.assertEqual(bench.feedback_source(2, 0), "timestamp")
        self.assertEqual(bench.feedback_source(0, 0), "none")
        with self.assertRaises(ValueError):
            bench.experiment_diagnostics(log.replace("failed=0", "failed=1"), a, "cadamps")
        for args in (["--scheduler-seed", "5"], ["--prediction-ms", "400"],
                     ["--cadamps-solver", "lp"], ["--damps-feedback", "timestamp"]):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                bench.parse_args(args)

    def test_variable_window(self):
        args = ["1080p", "--schedulers", "damps", "cadamps", "ecf", "--damps-edf",
                "--damps-queue-size", "8", "--damps-batch-size", "4"]
        a = bench.parse_args(args)
        for case in bench.plan(a):
            cmd = bench.commands(a, case, "test")["client"]
            for option in ("--damps-queue-size 8", "--damps-batch-size 4"):
                self.assertEqual(option in cmd, case["scheduler"] != "ecf")
        with contextlib.redirect_stderr(io.StringIO()):
            for opts in (["--damps-queue-size", "12"], ["--damps-edf", "--damps-queue-size", "4"],
                         ["--damps-edf", "--damps-queue-size", "13"], ["--damps-batch-size", "0"],
                         ["--damps-batch-size", "7"]):
                with self.assertRaises(SystemExit):
                    bench.parse_args(["1080p", *opts])

    def test_scheduler_metrics(self):
        a = bench.parse_args(["1080p", "--damps-edf", "--damps-feedback", "timestamp",
                              "--cadamps-solver", "lp"])
        log = ("[damps_stats] plans=2 replans=0 tagged_only=0 bypassed=0 "
               "queue=12 batch=6 candidates=18 planned=9 calls=12 schedule_us=36 "
               "batch_us=18 arm0=1 arm1=2 arm2=1 arm3=0\n[damps_rx_met] actual_met=2\n")
        row = dict(damps_batches=2, damps_scheduled=8, damps_sampled=5, damps_on_time=3,
                   edf_windows=2, rx_actual=3, rx_estimated=2, rx_uncertain=1, rx_unavailable=3,
                   lp_solves=2, lp_solve_us=10, cadamps_slot_cost=22, cadamps_excess=2)
        m = bench.scheduler_metrics(log, a, row)
        self.assertEqual((m["mean_candidate_packets"], m["mean_planned_batch"], m["mean_actual_batch"]),
                         (9, 4.5, 4))
        self.assertEqual((m["mean_schedule_us"], m["mean_batch_us"], m["mean_lp_us"]), (3, 9, 5))
        self.assertEqual((m["deadline_meeting_ratio"], m["timestamp_dmr"]), (.6, 2/3))
        self.assertEqual((m["budget_utilization"], m["mean_packet_cost"]), (1.1, 2.75))
        self.assertEqual(m["ucb_10_ratio"], .5)
        self.assertEqual((m["feedback_used"], m["estimated_dmr"], m["rx_estimated_met"]),
                         ("mixed", .5, 1))
        for bad in ("", log+log, log.replace("planned=9", "planned=13"),
                    log.replace("actual_met=2", "actual_met=4"), log.replace("batch=6", "batch=5")):
            with self.assertRaises(ValueError):
                bench.scheduler_metrics(bad, a, row)

    def test_replan_keeps_one_budget(self):
        a = bench.parse_args(["1080p", "--frame-deadline-ms", "200", "--cadamps-solver", "lp",
                              "--cadamps-budget", "2"])
        log = ("[damps_stats] plans=2 replans=1 tagged_only=1 bypassed=3 "
               "queue=12 batch=6 candidates=0 planned=2 calls=2 schedule_us=6 "
               "batch_us=4 arm0=1 arm1=1 arm2=0 arm3=0\n")
        row = dict(damps_batches=1, damps_scheduled=1, damps_tagged=1, damps_sampled=1,
                   damps_on_time=1, lp_solves=2, lp_solve_us=2, cadamps_slot_cost=3, cadamps_excess=1)
        m = bench.scheduler_metrics(log, a, row)
        self.assertEqual((m["budget_utilization"], m["mean_actual_batch"], m["mean_batch_us"]),
                         (1.5, 1, 2))
        self.assertEqual((m["feedback_used"], m["estimated_dmr"], m["timestamp_dmr"]),
                         ("estimate", 1, None))
        self.assertEqual((m["damps_bypassed"], m["damps_replans"]), (3, 1))
        for bad in (dict(row, damps_tagged=0), dict(row, lp_solves=1)):
            with self.assertRaises(ValueError):
                bench.scheduler_metrics(log, a, bad)

    def test_mixed_only_one_real_ack(self):
        a = bench.parse_args(["1080p", "--schedulers", "damps", "--damps-feedback", "timestamp"])
        log = ("[damps_stats] plans=20 replans=0 tagged_only=0 bypassed=0 queue=12 batch=6 "
               "candidates=0 planned=100 calls=100 schedule_us=100 batch_us=50 "
               "arm0=5 arm1=5 arm2=5 arm3=5\n"
               "[damps] deadline_ms=50 batches=20 scheduled=100 fallback=0 sampled=100 on_time=99\n"
               "[damps_rx] actual=1 estimated=99 uncertain=0 unavailable=99\n"
               "[damps_rx_met] actual_met=0\n")
        row = bench.damps_diagnostics(log, 50)
        row.update(bench.experiment_diagnostics(log, a, "damps"))
        m = bench.scheduler_metrics(log, a, row)
        self.assertEqual((m["feedback_used"], m["timestamp_dmr"], m["estimated_dmr"],
                          m["deadline_meeting_ratio"]), ("mixed", 0, 1, .99))
        self.assertEqual(row["rx_coverage"], .01)
        self.assertNotIn("damps_estimated_on_time", row)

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

    def test_timestamp_runs_use_filtered_samples(self):
        rows = [dict(iteration=i, resolution="1080p", mode="agg", scheduler="damps", status="ok",
                     clock_valid=True, paths_match=dual, paths_complete=True, active_together=True,
                     dual_used=dual, effective_dual=dual, awaiting_keyframe=0, rx_actual=int(not dual),
                     feedback_used=mode)
                for i, (dual, mode) in enumerate([(False, "timestamp"), (False, "mixed"),
                                                  (True, "estimate")])]
        bench.summaries(self.root, rows)
        for name, expected in [("summary.csv", ("3", "2", "1", "1", "1")),
                               ("summary_dual.csv", ("1", "0", "0", "0", "1"))]:
            with (self.root/name).open(encoding="utf-8-sig") as f:
                row, = csv.DictReader(f)
            self.assertEqual(tuple(row[k] for k in ("included", "timestamp_runs", "timestamp_only_runs",
                                                    "mixed_runs", "estimate_runs")), expected)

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
