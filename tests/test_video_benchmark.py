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
        self.assertEqual(len(cases), 36)
        self.assertEqual(cases[19]["scheduler"], "original_minrtt")
        for case in cases:
            cmds = bench.commands(a, case, "video-id")
            self.assertEqual(cmds["client"].count("--interface"), 2 if case["mode"]=="agg" else 1)
            self.assertIn("--port 18470", cmds["server"])
            self.assertIn("--timeout-ms 300000", cmds["server"])
            self.assertIn("--loop", cmds["client"])

    def test_preview_and_validation(self):
        with patch.object(bench, "remote_for") as connect, contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(bench.main([]), 0)
            connect.assert_not_called()
        with contextlib.redirect_stderr(io.StringIO()):
            for args in (["--quic-port", "0"], ["--buffer-ms", "3100"],
                         ["--schedulers", "ecf", "ecf"], ["--price", "usb0=nan"],
                         ["--duration", "0"], ["--run", "--check"]):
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
                 missing_ratio=0, effective_fps=30, startup_us=466666, stalls=0, stall_ratio=0)
        n = dict(complete=True, source_mbps=20, receive_mbps=20, retrans_bytes=1,
                 reinjected_bytes=0, wire_bytes=2000, estimated_cost=None,
                 paths=[dict(interface="rmnet_data0", share_pct=20), dict(interface="usb0", share_pct=80)])
        m = dict(client=dict(planned=30, resolution="1080p", scheduler="adaptive", dropped=0),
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
