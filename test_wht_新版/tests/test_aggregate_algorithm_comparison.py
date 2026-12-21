"""Check randomized four-configuration GET plans and the mixed-size transfer wiring."""
from contextlib import ExitStack, redirect_stderr, redirect_stdout
import csv
import importlib.util
import io
import json
import logging
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from threading import Event
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch


SCRIPT_DIR = Path(__file__).resolve().parents[1]
SOURCE = SCRIPT_DIR / "压测_500MB_聚合算法对比_限时与日志高亮.py"


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


entry = load("aggregate_algorithm_comparison_tests", SOURCE)
core = entry.engine
LABELS = {"adaptive-900ms", "adaptive-q1", "ecf", "adaptive-q2"}


def read_csv(path):
    with path.open(encoding="utf-8-sig", newline="") as handle:
        return list(csv.DictReader(handle))


class AggregateAlgorithmComparison(unittest.TestCase):
    def test_console_highlights_fields_without_changing_log_text(self):
        samples = [
            ("========== measured 第 5/10 轮 算法=adaptive-q1 ==========",
             {"第 5/10 轮": 96, "adaptive-q1": 93}),
            ("========== measured 第 5 轮 算法=ecf ==========", {"第 5 轮": 96, "ecf": 93}),
            ("========== measured 第 5 轮 算法=original_minrtt ==========",
             {"第 5 轮": 96, "original_minrtt": 93}),
            ("云端API服务端已就绪: pid=42 scheduler=adaptive-q2-900ms max_connections=128", {}),
            ("开始测试: round=5 baseline_position=after_adaptive-q1 调度算法=original_minrtt 拥塞算法=bbr", {}),
            ("GET FCT: scheduler=adaptive-q1 round=5 get_fct_mbps=218.66275", {}),
            ("测试成功: scheduler=adaptive-q1 time_ms=19181.611 mbps=218.663 metric=fixture",
             {"218.663": 92}),
            ("测试失败: scheduler=adaptive-q2 round=5 reason=fixture", {}),
            ("measured_fixture: client_scheduler=adaptive cc=bbr server=adaptive-q2", {}),
        ]
        plain_formatter = logging.Formatter("%(asctime)s %(levelname)s %(message)s")
        formatter = entry._ComparisonConsoleFormatter(plain_formatter)
        for message, highlights in samples:
            with self.subTest(message=message):
                record = logging.LogRecord("fixture", logging.INFO, __file__, 1, message, (), None)
                colored = formatter.format(record)
                self.assertEqual(re.sub(r"\x1b\[[0-9;]+m", "", colored), plain_formatter.format(record))
                matches = re.findall(r"\x1b\[1;(\d+)m(.*?)\x1b\[0m", colored)
                self.assertEqual([(name, int(color)) for color, name in matches], list(highlights.items()))

    def test_redirected_console_keeps_plain_output(self):
        console = io.StringIO()
        handlers, level = core.LOG.handlers[:], core.LOG.level
        try:
            with redirect_stdout(console):
                core.configure_console_logging()
                core.LOG.info("测试成功: scheduler=%s mbps=%s", "adaptive-q1", "218.663")
            self.assertIn("INFO 测试成功: scheduler=adaptive-q1 mbps=218.663", console.getvalue())
            self.assertNotIn("\x1b[", console.getvalue())
        finally:
            core.LOG.handlers[:] = handlers
            core.LOG.setLevel(level)

    def test_copied_entry_reports_missing_dependency_then_runs_in_another_directory(self):
        with tempfile.TemporaryDirectory() as folder:
            directory = Path(folder) / "test"
            directory.mkdir()
            shutil.copy2(SOURCE, directory / SOURCE.name)
            for name in entry.REQUIRED_RUNTIME_FILES:
                if name != "adaptive_warmup_observability.py":
                    shutil.copy2(SOURCE.parent / name, directory / name)
            command = [sys.executable, "-B", str(directory / SOURCE.name), "-m", "10", "--dry-run",
                       "--random-seed", "123", "--output-root", str(Path(folder) / "logs")]
            environment = {**os.environ, "PYTHONIOENCODING": "utf-8"}
            result = subprocess.run(command, cwd=folder, env=environment,
                                    capture_output=True, encoding="utf-8", timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("adaptive_warmup_observability.py", result.stderr)
            self.assertNotIn("Traceback", result.stderr)
            self.assertFalse((Path(folder) / "logs").exists())
            shutil.copy2(SOURCE.parent / "adaptive_warmup_observability.py", directory)
            help_result = subprocess.run([sys.executable, "-B", str(directory / SOURCE.name), "--help"],
                                         cwd=folder, env=environment, capture_output=True, encoding="utf-8", timeout=30)
            self.assertEqual(help_result.returncode, 0)
            self.assertIn("500MiB", help_result.stdout)
            self.assertNotIn("1GiB", help_result.stdout)
            result = subprocess.run(command, cwd=folder, env=environment,
                                    capture_output=True, encoding="utf-8", timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            config_path = next((Path(folder) / "logs").glob("*/experiment_config.json"))
            config = json.loads(config_path.read_text(encoding="utf-8"))
            self.assertEqual(config["planned_transfers"], 120)
            self.assertEqual(config["planned_aggregate_transfers"], 40)
            self.assertEqual(config["planned_single_link_transfers"], 80)

    def test_every_configuration_has_its_own_following_single_link_pair(self):
        args = entry.parse_args(["-m", "3", "--random-seed", "123"])
        plan = entry.build_test_plan(args)
        self.assertEqual(len(plan), 36)
        self.assertEqual(len({case.case_id for case in plan}), 36)
        for number in range(1, 4):
            cases = [case for case in plan if case.round == number]
            self.assertEqual({case.scheduler_label for case in cases if case.mode == "agg"}, LABELS)
            for position in range(4):
                agg, rmnet, usb = cases[position*3:position*3+3]
                self.assertEqual([case.mode for case in (agg, rmnet, usb)], ["agg", "rmnet", "usb"])
                self.assertEqual(agg.file_bytes, 524288000)
                self.assertEqual(agg.remote_path, "/upload/1-500MiB")
                for single in (rmnet, usb):
                    self.assertEqual(single.file_bytes, 104857600)
                    self.assertEqual(single.remote_path, "/upload/1-100MiB")
                    self.assertEqual((single.client_scheduler, single.server_scheduler),
                                     ("original_minrtt", "original_minrtt"))
                    self.assertEqual(single.after_algorithm, agg.scheduler_label)
                    self.assertEqual(single.baseline_position, agg.baseline_after)
                    self.assertIsNone(single.adaptive_warmup_seconds)
                self.assertEqual(agg.adaptive_warmup_seconds, None if agg.scheduler == "ecf" else "0.900000")
                self.assertEqual(agg.adaptive_arrival_mode, "enforce" if agg.scheduler == "adaptive-q2" else "off")
                self.assertEqual(agg.warmup_ms, 0 if agg.scheduler == "ecf" else 900)
                self.assertEqual((agg.sweep_round, agg.algorithm_position), (number, position+1))

    def test_server_launch_passes_fixed_warmup_to_each_adaptive_variant(self):
        args = entry.parse_args(["-m", "1", "--random-seed", "42"])
        plan = entry.build_test_plan(args)
        for case in (case for case in plan if case.mode == "agg"):
            with self.subTest(scheduler=case.scheduler), patch.object(core, "observe", return_value=None):
                args.adaptive_warmup_seconds = case.adaptive_warmup_seconds
                remote = Mock()
                remote.run.side_effect = RuntimeError("captured server launch")
                with self.assertRaisesRegex(RuntimeError, "captured server launch"):
                    core.start_server_quiet(remote, args, 1, "/tmp/test/server.pid", "test",
                                            scheduler=case.server_scheduler)
                command = remote.run.call_args.args[0]
                if case.scheduler == "ecf":
                    self.assertIn("--scheduler ecf ", command)
                    self.assertNotIn("--adaptive-warmup-seconds", command)
                else:
                    self.assertIn("--adaptive-warmup-seconds 0.900000 ", command)
                if case.scheduler == "adaptive-q1":
                    self.assertIn("XQC_ADAPTIVE_Q1_US=10000 ", command)
                    self.assertIn("--scheduler adaptive-q2 ", command)
                    self.assertIn("--adaptive-arrival-mode off ", command)
                if case.scheduler == "adaptive-q2":
                    self.assertIn("XQC_ADAPTIVE_Q1_US=0 ", command)
                    self.assertIn("--scheduler adaptive-q2 ", command)
                    self.assertIn("--adaptive-arrival-mode enforce ", command)

    def test_shuffle_is_reproducible_and_changes_between_rounds(self):
        def plan(seed):
            args = entry.parse_args(["-m", "20", "--random-seed", str(seed)])
            entry.build_test_plan(args)
            return args.round_algorithm_orders
        orders = plan(123)
        self.assertEqual(orders, plan(123))
        self.assertNotEqual(orders, plan(456))
        self.assertTrue(all(set(order) == LABELS for order in orders))
        self.assertTrue(all(a != b for a, b in zip(orders, orders[1:])))
        with patch.object(entry.secrets, "randbits", return_value=12345):
            self.assertEqual(entry.parse_args([]).random_seed, 12345)
        with patch.object(entry, "DEFAULT_ROUNDS", 2):
            self.assertEqual(len(entry.build_test_plan(entry.parse_args([]))), 24)

    def test_rejects_options_that_silently_change_the_experiment(self):
        for argv in (["-m", "0"], ["--direction", "post"], ["--repeat", "2"],
                     ["--scheduler", "ecf"], ["--warmup-cycles", "1"],
                     ["--adaptive-warmup-seconds", "0.4"], ["--sequence", "balanced"],
                     ["--order", "rmnet,usb,agg"], ["--execution-mode", "sequential"],
                     ["--remote-path", "/upload/same", "--single-link-remote-path", "/upload/same"]):
            with self.subTest(argv=argv), redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                entry.parse_args(argv)

    def test_time_only_dry_run_previews_one_round_without_ssh(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(entry, "RUN_HOURS", 2.5), \
                patch.object(core, "connect_ssh_with_optional_prompt") as connect:
            self.assertEqual(entry.main(["--dry-run", "--output-root", folder]), 0)
            connect.assert_not_called()
            root = next(Path(folder).iterdir())
            config = json.loads((root / "experiment_config.json").read_text(encoding="utf-8"))
            self.assertEqual(config["run_hours"], 2.5)
            self.assertIsNone(config["round_limit"])
            self.assertEqual(len(read_csv(root / "test_plan.csv")), 12)
            self.assertFalse((root / "cleanup_status.json").exists())

    def test_invalid_hours_are_rejected(self):
        for value in (0, -1, True, "2.5", float("inf"), float("nan")):
            with self.subTest(value=value), patch.object(entry, "RUN_HOURS", value):
                with self.assertRaisesRegex(SystemExit, "RUN_HOURS"):
                    entry.parse_args([])

    def test_dry_run_saves_sizes_order_seed_and_no_ssh(self):
        with tempfile.TemporaryDirectory() as folder, redirect_stdout(io.StringIO()), \
                patch.object(core.SSHRemote, "connect", side_effect=AssertionError("unexpected SSH")):
            self.assertEqual(entry.main(["-m", "2", "--random-seed", "42", "--dry-run",
                                         "--output-root", folder]), 0)
            root = next(Path(folder).iterdir())
            config = json.loads((root / "experiment_config.json").read_text(encoding="utf-8"))
            self.assertEqual((config["planned_transfers"], config["maximum_attempts"]), (24, 24))
            self.assertEqual((config["planned_aggregate_transfers"], config["planned_single_link_transfers"]), (8, 16))
            self.assertEqual(config["measured_planned_get_bytes"], 8*524288000+16*104857600)
            self.assertEqual(config["single_link_comparison_statistic"], "paired_after_only_sum_of_two_single_link_rates")
            self.assertEqual(config["random_seed"], 42)
            rows = read_csv(root / "test_plan.csv")
            self.assertEqual([row["scheduler_label"] for row in rows if row["mode"] == "agg"],
                             [label for order in config["round_algorithm_orders"] for label in order])
            self.assertTrue(all(row["files_per_connection"] == "1" for row in rows))

    def test_partial_run_keeps_pairing_and_never_fills_missing_rates_with_zero(self):
        args = entry.parse_args(["--random-seed", "123"])
        plan = entry.build_test_plan(args)
        records = []
        for case, rate in zip(plan[:3], [150.0, 50.0, 100.0]):
            records.append({**core.case_metadata(case, "test"), "success": True, "get_fct_status": "ok",
                            "get_fct_us": 1000000, "get_fct_mbps": rate, "observation": {"status": "OK"}})
        with tempfile.TemporaryDirectory() as folder, patch.object(entry, "_write_engine_results"):
            root = Path(folder)
            entry.write_experiment_results(root, "test", args, plan, records,
                                           {case.case_id for case in plan[:4]})
            rows = read_csv(root / "aggregate_single_link_comparison.csv")
            self.assertEqual(len(rows), 4)
            self.assertEqual(rows[0]["aggregation_ratio_pct"], "100.0")
            self.assertEqual(rows[1]["aggregate_status"], "ABORTED")
            self.assertEqual(rows[1]["rmnet_status"], "NOT_RUN")
            self.assertEqual(rows[1]["aggregate_mbps"], "")
            self.assertEqual(rows[1]["aggregation_ratio_pct"], "")
            records[2]["observation"]["status"] = "INVALID"
            entry.write_experiment_results(root, "test", args, plan, records, set())
            self.assertEqual(read_csv(root / "aggregate_single_link_comparison.csv")[0]["comparison_status"],
                             "INCOMPLETE")

    def test_fake_transfer_flow_switches_parameters_and_preserves_both_single_links(self):
        self._check_fake_transfer_flow(rounds=2)

    def test_round_limit_can_finish_before_time_limit(self):
        self._check_fake_transfer_flow(rounds=2, hours=0.25)

    def test_time_only_run_adds_rounds_and_stops_during_a_transfer(self):
        self._check_fake_transfer_flow(hours=0.25, expire_on_transfer=14)

    def test_expiry_during_server_start_uses_session_pidfile(self):
        self._check_fake_transfer_flow(hours=0.25, expire_during_start=True)

    def test_expiry_during_initial_connection_does_not_reconnect(self):
        self._check_fake_transfer_flow(hours=0.25, expire_during_preflight=True)

    def test_watchdog_wakes_a_blocked_ssh_command(self):
        disconnected = Event()
        remote = core.SSHRemote("local-fixture", "fixture", None, None, 22, False, "fixture")
        channel = Mock()
        transport = remote.client = Mock()
        transport.get_transport.return_value = transport
        transport.open_session.return_value = channel

        def wait_for_disconnect(_command):
            if not disconnected.wait(timeout=2):
                raise AssertionError("watchdog did not close the socket")
            raise OSError("fixture socket gone")

        channel.exec_command.side_effect = wait_for_disconnect
        transport.sock.shutdown.side_effect = lambda _mode: disconnected.set()
        limit = core.RunTimeLimit(0.2, (remote,))
        try:
            limit.start()
            with self.assertRaises(core.RunTimeExpired):
                remote.run("fixture only", 30)
            transport.sock.shutdown.assert_called_once()
        finally:
            limit.stop()
        self.assertIsNone(remote.run_time_limit)

    def _check_fake_transfer_flow(self, rounds=None, hours=None, expire_on_transfer=None,
                                  expire_during_start=False, expire_during_preflight=False):
        commands, starts, beginnings, reconnected, pidfiles = [], [], [], [], []

        class Remote:
            def __init__(self, **kwargs):
                self.board = kwargs["hostname"] == entry.base.DEFAULT_BOARD_SSH_HOST
            def is_connected(self): return True
            def close(self): pass
            def connect(self):
                self_outer.assertIsNone(self.run_time_limit)
                reconnected.append(self.board)
            def run(self, command, **kwargs):
                output = ""
                if command.startswith("cat -- ") and command.rstrip().endswith("/server.pid"):
                    pidfiles.append(command.removeprefix("cat -- "))
                    return core.CommandResult("123 456\n", 0, 0)
                if self.board:
                    if len(commands) == expire_on_transfer:
                        expire(self)
                    argv = commands[-1]
                    size = entry.FILE_BYTES if argv.count("--interface") == 2 else entry.SINGLE_LINK_FILE_BYTES
                    attempt = argv[argv.index("--attempt-id")+1]
                    output = (f"transfer iteration=1/1 direction=GET bytes={size} fragments=128/128 "
                              f"elapsed_us=1000000 throughput_mbps={size*8/1000000:.3f} metric=first_body_to_last_body\n"
                              f"__MINI_LOCAL_SIZE__={size}\n__MINI_WALL_SECONDS__=3.000\n__MINI_CLIENT_RC__=0\n")
                    output += "[get_fct] " + json.dumps(dict(iteration=1, iterations=1, attempt_id=attempt,
                        received_bytes=size, expected_bytes=size, first_get_submit_us=1000000,
                        last_body_us=3000000, get_fct_us=2000000, status="ok")) + "\n"
                for name in ("output_path", "stderr_path"):
                    if kwargs.get(name):
                        path = Path(kwargs[name]);path.parent.mkdir(parents=True, exist_ok=True)
                        path.write_text(output if name == "output_path" else "", encoding="utf-8")
                return core.CommandResult(output, 0, 3)

        def observe(args, method, *values):
            if method == "client_arguments": return ["--attempt-id", values[0]]
            if method == "command" and values[0] == "board": commands.append(list(values[1]))
            if method == "begin": beginnings.append(dict(values[1]))
            if method == "end": return {"status": "OK", "errors": [], "adaptive_observation_complete": True}

        observer = SimpleNamespace(manifest={"cleanup": {"complete": True}},
            cleanup_temporary=lambda **kwargs: True, _cleanup_idle=lambda endpoint: True,
            release_cleanup_lock=lambda: None)

        def create_observer(args, session, root, *remotes):
            (Path(root) / "observability").mkdir(parents=True, exist_ok=True)
            return observer

        self_outer = self

        def expire(remote):
            limit = remote.run_time_limit
            limit.deadline = core.time.monotonic() - 1
            limit.remaining()

        def connect_initial(remote, _label):
            if expire_during_preflight:
                expire(remote)

        def start_server(server, args, *positional, **kwargs):
            starts.append((kwargs["scheduler"], args.adaptive_warmup_seconds))
            if expire_during_start:
                expire(server)
            return 123

        replacements = dict(SSHRemote=Remote, connect_ssh_with_optional_prompt=Mock(side_effect=connect_initial),
            recover_pending_cleanup=Mock(), server_preflight=Mock(side_effect=lambda server, directory, exe, path, **kw:
                (directory+path, kw["expected_bytes"])), board_preflight=Mock(),
            validate_server_scheduler_support=Mock(), start_server_quiet=Mock(side_effect=start_server),
            stop_server=Mock(return_value=True), create_observer=create_observer, observe=observe,
            cleanup_board_attempt=Mock(return_value=True), cleanup_current_session_remote_artifacts=Mock(return_value=True),
            configure_console_logging=Mock())
        with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
            for name, value in replacements.items(): stack.enter_context(patch.object(core, name, value))
            log = stack.enter_context(patch.object(core.LOG, "info"))
            stack.enter_context(patch.object(core.LOG, "error"))
            stack.enter_context(patch.object(entry, "RUN_HOURS", hours))
            argv = ["--random-seed", "42", "--cooldown-s", "0", "--output-root", folder]
            if rounds is not None:
                argv += ["-m", str(rounds)]
            timed_out = expire_on_transfer or expire_during_start or expire_during_preflight
            self.assertEqual(entry.main(argv), 124 if timed_out else 0)
            root = next(Path(folder).iterdir())
            status = json.loads((root / "cleanup_status.json").read_text(encoding="utf-8"))
            self.assertTrue(status["complete"])
            if hours is not None:
                self.assertEqual(status["stop_reason"], "time_limit" if timed_out else "round_limit")
            if timed_out:
                rows = read_csv(root / "aggregate_single_link_comparison.csv")
                if expire_on_transfer:
                    self.assertEqual(len(commands), 14)
                    self.assertEqual(len(rows), 8)
                    self.assertTrue(all(row["comparison_status"] == "OK" for row in rows[:4]))
                    self.assertEqual(rows[4]["aggregate_status"], "SUCCESS")
                    self.assertEqual(rows[4]["rmnet_status"], "ABORTED")
                    self.assertEqual(rows[4]["usb_status"], "NOT_RUN")
                    self.assertEqual(replacements["cleanup_board_attempt"].call_count, 14)
                else:
                    self.assertTrue(all(row["aggregate_status"] == "NOT_RUN" for row in rows))
                    self.assertEqual(len(commands), 0)
                if expire_during_start:
                    self.assertEqual(replacements["stop_server"].call_args.args[1], 123)
                    tracked_pidfile = replacements["stop_server"].call_args.args[3]
                    self.assertEqual(pidfiles, [tracked_pidfile])
                self.assertEqual(reconnected, [] if expire_during_preflight else [True, False])
                self.assertEqual(len(read_csv(root / "test_plan.csv")), len(rows) * 3)
                return
            self.assertEqual(len(commands), 24)
            expected_starts = []
            for info, argv in zip(beginnings, commands):
                key = (info["server_scheduler"], info["adaptive_warmup_seconds"])
                if not expected_starts or expected_starts[-1] != key: expected_starts.append(key)
                if info["mode"] == "agg" and info["scheduler"] != "ecf":
                    self.assertEqual(info["adaptive_warmup_seconds"], "0.900000")
                    self.assertEqual(info["adaptive_warmup_us"], 900000)
                # GET warmup belongs to the sending server, not the receiving client.
                self.assertNotIn("--adaptive-warmup-seconds", argv)
                self.assertEqual(argv[argv.index("--repeat")+1], "1")
                self.assertEqual(info["expected_bytes"], 524288000 if info["mode"] == "agg" else 104857600)
                if info["mode"] != "agg":
                    self.assertEqual(argv[argv.index("--scheduler")+1], "original_minrtt")
            self.assertEqual(starts, expected_starts)
            self.assertEqual(replacements["server_preflight"].call_count, 2)
            self.assertEqual(replacements["cleanup_board_attempt"].call_count, 24)
            rows = read_csv(root / "aggregate_single_link_comparison.csv")
            self.assertEqual(len(rows), 8)
            self.assertTrue(all(row["comparison_status"] == "OK" for row in rows))
            self.assertTrue(all(float(row["aggregation_ratio_pct"]) == 250 for row in rows))
            self.assertEqual(len(read_csv(root / "algorithm_summary.csv")), 6)
            self.assertFalse(list(root.rglob("aggregation_summary*.csv")))
            messages = [call.args[0] % call.args[1:] for call in log.call_args_list]
            self.assertTrue(any("第 2/2 轮" in message for message in messages))
            self.assertTrue(any("adaptive-900ms" in message for message in messages))
            self.assertTrue(any("adaptive-q1" in message for message in messages))
            self.assertTrue(any("adaptive-q2" in message for message in messages))

    def test_existing_entry_keeps_its_original_defaults(self):
        old = load("algorithm_comparison_old_500mb", SCRIPT_DIR / "压测_500MB_GET_FCT.py")
        entry.parse_args(["-m", "2"])
        args = old.parse_args(["--iterations", "1"])
        self.assertIn("adaptive-q2", args.schedulers)
        self.assertNotEqual(args.order, ["agg", "rmnet", "usb"])


if __name__ == "__main__":
    unittest.main()
