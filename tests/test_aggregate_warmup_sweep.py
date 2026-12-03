"""Verify the warmup sweep and periodic single-link checks without SSH."""
from contextlib import ExitStack, redirect_stdout, redirect_stderr
import csv
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("aggregate_warmup_sweep_tests", ROOT / "test_wht/压测_1GiB_聚合预热扫描.py")
entry = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = entry
spec.loader.exec_module(entry)
core = entry.engine


class WarmupSweep(unittest.TestCase):
    def test_copied_project_reports_missing_helper_then_runs_when_completed(self):
        with tempfile.TemporaryDirectory() as folder:
            directory = Path(folder) / "test"
            directory.mkdir()
            missing_helper = "adaptive_warmup_observability.py"
            source = ROOT / "test_wht"
            script_name = "压测_1GiB_聚合预热扫描.py"
            for name in (script_name, *entry.REQUIRED_RUNTIME_FILES):
                if name != missing_helper:
                    shutil.copy2(source / name, directory / name)
            command = [sys.executable, "-B", str(directory / script_name), "-m", "2", "-n", "3",
                       "--dry-run", "--output-root", str(Path(folder) / "logs")]
            environment = {**os.environ, "PYTHONIOENCODING": "utf-8", "PYTHONDONTWRITEBYTECODE": "1"}
            result = subprocess.run(command, cwd=folder, env=environment, capture_output=True,
                                    encoding="utf-8", timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("预热扫描缺少配套文件", result.stderr)
            self.assertIn(str(directory / missing_helper), result.stderr)
            self.assertNotIn("Traceback", result.stderr)
            self.assertFalse((Path(folder) / "logs").exists())

            shutil.copy2(source / missing_helper, directory / missing_helper)
            result = subprocess.run(command, cwd=folder, env=environment, capture_output=True,
                                    encoding="utf-8", timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            config_path = next((Path(folder) / "logs").glob("*/experiment_config.json"))
            config = json.loads(config_path.read_text(encoding="utf-8"))
            self.assertEqual(config["planned_transfers"], 80)

    def test_old_engine_reports_loaded_path_and_update_instructions_before_parsing(self):
        def old_parser(argv=None, *, get_only=False, description=None, remote_path_help=None,
                       single_link_remote_path=None):
            self.fail("旧版引擎不应继续解析或开始测试")

        def partial_parser(argv=None, *, get_only=False, description=None, remote_path_help=None,
                           aggregate_only=False, iteration_options=("--iterations",)):
            self.fail("缺少M轮参数接口时不应继续解析或开始测试")

        for parser, missing in ((old_parser, ("aggregate_only", "iteration_options", "configure_parser")),
                                (partial_parser, ("configure_parser",))):
            with self.subTest(parser=parser.__name__), patch.object(entry, "_parse_engine_args", parser), \
                    patch.object(core.SSHRemote, "connect") as connect, self.assertRaises(SystemExit) as result:
                entry.main(["--dry-run"])
            message = str(result.exception)
            self.assertIn("压测脚本版本不匹配", message)
            self.assertIn(str(Path(core.__file__).resolve()), message)
            self.assertIn("压测_1GiB_GET_FCT.py", message)
            for name in missing:
                self.assertIn(name, message)
            connect.assert_not_called()

    def test_plan_has_exactly_n_fresh_file_transfers_per_warmup(self):
        for option in ("-n", "--tests-per-warmup", "--iterations"):
            args = entry.parse_args([option, "3"])
            whole_plan = entry.build_test_plan(args)
            self.assertEqual(len(whole_plan), 40)
            plan = [case for case in whole_plan if case.mode == "agg"]
            self.assertEqual(len(plan), 30)
            self.assertEqual([case.warmup_ms for case in plan], [ms for ms in range(100, 1001, 100) for _ in range(3)])
            self.assertEqual(len({case.case_id for case in plan}), 30)
            self.assertTrue(all(case.mode == "agg" and case.direction == "get" and case.file_bytes == 524288000 for case in plan))
            self.assertTrue(all(not case.baseline_position and not case.baseline_before and not case.baseline_after for case in plan))
            self.assertEqual((args.get_repeat, args.retries, args.order), (1, 0, ["agg"]))
            self.assertTrue(all(core.warmup_observability.seconds(case.adaptive_warmup_seconds) == case.adaptive_warmup_seconds for case in plan))
        self.assertEqual(len(entry.build_test_plan(entry.parse_args([]))), 20)

    def test_m_rounds_repeat_the_entire_ten_value_sweep_in_order(self):
        for option in ("-m", "--rounds"):
            args = entry.parse_args([option, "2", "-n", "3"])
            plan = entry.build_test_plan(args)
            self.assertEqual(len(plan), 80)
            aggregates = [case for case in plan if case.mode == "agg"]
            self.assertEqual([(case.sweep_round, case.warmup_ms, case.repeat_index) for case in aggregates],
                             [(m, ms, n) for m in range(1, 3) for ms in range(100, 1001, 100) for n in range(1, 4)])
            self.assertEqual(len({case.case_id for case in plan}), 80)
            self.assertEqual(len({case.profile for case in plan}), 30)
            self.assertEqual({case.profile for case in plan[:40]} & {case.profile for case in plan[40:]}, set())
        with patch.object(entry, "DEFAULT_SWEEP_ROUNDS", 3):
            self.assertEqual(len(entry.build_test_plan(entry.parse_args([]))), 60)
        with redirect_stdout(io.StringIO()) as output, self.assertRaises(SystemExit) as result:
            entry.parse_args(["--help"])
        self.assertEqual(result.exception.code, 0)
        self.assertIn("--rounds", output.getvalue())

    def test_single_links_follow_each_two_complete_warmup_steps(self):
        plan = entry.build_test_plan(entry.parse_args(["-m", "10", "-n", "1"]))
        self.assertEqual(len(plan), 200)
        expected = []
        for sweep_round in range(1, 11):
            for milliseconds in range(100, 1001, 100):
                expected.append((sweep_round, "agg", milliseconds, 0))
                if milliseconds % 200 == 0:
                    expected.extend((sweep_round, mode, 0, milliseconds) for mode in ("rmnet", "usb"))
        self.assertEqual([(case.sweep_round, case.mode, case.warmup_ms, case.after_warmup_ms) for case in plan], expected)
        singles = [case for case in plan if case.mode != "agg"]
        self.assertEqual(len(singles), 100)
        self.assertTrue(all(case.file_bytes == 104857600 and case.remote_path == "/upload/1-100MiB"
                            and case.scheduler == "original_minrtt" and case.adaptive_warmup_seconds is None
                            and case.measurement_type == "single_link" for case in singles))
        self.assertEqual(len(entry.build_test_plan(entry.parse_args(["-m", "2", "-n", "3", "--single-link-every", "0"]))), 60)

    def test_rejects_options_that_would_change_the_requested_matrix(self):
        for argv in (["-n", "0"], ["-n", "-1"], ["-m", "0"], ["--rounds", "-1"], ["-m", "1.5"],
                     ["--single-link-every", "-1"], ["--single-link-every", "11"],
                     ["--direction", "post"], ["--repeat", "2"],
                     ["--order", "rmnet,agg,usb"], ["--scheduler", "ecf"], ["--warmup-cycles", "1"],
                     ["--adaptive-warmup-seconds", "0.5"]):
            with self.subTest(argv=argv), redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                entry.parse_args(argv)

    def test_dry_run_records_both_sizes_and_does_not_open_ssh(self):
        with tempfile.TemporaryDirectory() as folder, redirect_stdout(io.StringIO()), \
                patch.object(core.SSHRemote, "connect", side_effect=AssertionError("unexpected SSH")):
            self.assertEqual(entry.main(["-m", "3", "-n", "2", "--dry-run", "--output-root", folder]), 0)
            config_path = next(Path(folder).glob("*/experiment_config.json"))
            config = json.loads(config_path.read_text(encoding="utf-8"))
            self.assertEqual(config["warmup_values_ms"], list(range(100, 1001, 100)))
            self.assertEqual(config["tests_per_warmup"], 2)
            self.assertEqual(config["sweep_rounds"], 3)
            self.assertEqual(config["planned_transfers"], 90)
            self.assertTrue(config["single_link_baselines"])
            self.assertEqual(config["maximum_attempts"], 90)
            self.assertEqual((config["planned_aggregate_transfers"], config["planned_single_link_transfers"]), (60, 30))
            self.assertEqual(config["single_link_after_warmup_ms"], [200, 400, 600, 800, 1000])
            self.assertEqual(config["measured_planned_get_bytes"], 60 * 524288000 + 30 * 104857600)
            self.assertEqual(config["server_source_path"], "/root/test_xquic_server/upload/1-500MiB")
            self.assertEqual(config["file_bytes"], 524288000)
            self.assertEqual(config["file_size_label"], "aggregate: 500MiB (524288000 B); single_link: 100MiB (104857600 B)")
            self.assertEqual(config["single_link_file_bytes"], 104857600)
            self.assertEqual(config["script_entrypoint"], "压测_1GiB_聚合预热扫描.py")
            self.assertEqual(config["single_link_source_path"], "/root/test_xquic_server/upload/1-100MiB")
            with (config_path.parent / "test_plan.csv").open(encoding="utf-8-sig", newline="") as handle:
                plan = list(csv.DictReader(handle))
            self.assertEqual(len(plan), 90)
            self.assertTrue(all(row["files_per_connection"] == "1" for row in plan))
            self.assertEqual({int(row["warmup_ms"]) for row in plan if row["mode"] == "agg"}, set(range(100, 1001, 100)))
            self.assertEqual([int(row["sweep_round"]) for row in plan], [m for m in range(1, 4) for _ in range(30)])

    def test_startup_checks_the_real_server_warmup_value(self):
        args = entry.parse_args(["-n", "1"])
        args.adaptive_warmup_seconds = "0.100000"
        for actual in (100000, 200000, None):
            commands = []

            def run(command, **kwargs):
                commands.append(command)
                if "nohup " in command:
                    return core.CommandResult("__MINI_SERVER_PID__=123\n", 0, 0)
                if "kill -0" in command:
                    return core.CommandResult("__MINI_SERVER_READY__\n", 0, 0)
                startup = "listening address=0.0.0.0 port=18446 root=/srv scheduler=adaptive\n"
                if actual is not None:
                    startup += f"adaptive_warmup mode=fixed_duration configured_us={actual}\n"
                return core.CommandResult(startup, 0, 0)

            with patch.object(core, "stop_server", return_value=True), patch.object(core.LOG, "info") as log_info, \
                    patch.object(core, "observe", return_value=None):
                if actual == 100000:
                    self.assertEqual(core.start_server_quiet(SimpleNamespace(run=run), args, 20, "/tmp/state/server.pid", "test"), 123)
                    self.assertTrue(any("scheduler=adaptive-100ms" in call.args[0] % call.args[1:]
                                        for call in log_info.call_args_list))
                else:
                    with self.assertRaisesRegex(RuntimeError, "预热参数"):
                        core.start_server_quiet(SimpleNamespace(run=run), args, 20, "/tmp/state/server.pid", "test")
            self.assertIn("--adaptive-warmup-seconds 0.100000", commands[0])

    def test_aborted_sweep_preserves_not_run_rows_and_empty_metrics(self):
        args = entry.parse_args(["-m", "2", "-n", "2"])
        plan = entry.build_test_plan(args)
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            entry.write_experiment_results(root, "aborted_test", args, plan, [], {plan[0].case_id})
            with (root / "warmup_summary.csv").open(encoding="utf-8-sig", newline="") as handle:
                rows = list(csv.DictReader(handle))
            self.assertEqual((rows[0]["aborted"], rows[0]["not_run"]), ("1", "3"))
            self.assertTrue(all(row["not_run"] == "4" for row in rows[1:]))
            self.assertTrue(all(row["mean_get_fct_ms"] == "" and row["successful"] == "0" for row in rows))
            self.assertEqual(sum(int(row["aborted"])+int(row["not_run"]) for row in rows), 40)
            with (root / "warmup_round_summary.csv").open(encoding="utf-8-sig", newline="") as handle:
                round_rows = list(csv.DictReader(handle))
            self.assertEqual(len(round_rows), 20)
            self.assertEqual((round_rows[0]["aborted"], round_rows[0]["not_run"]), ("1", "1"))
            self.assertTrue(all(row["not_run"] == "2" for row in round_rows[10:]))
            with (root / "single_link_speed_summary.csv").open(encoding="utf-8-sig", newline="") as handle:
                single_rows = list(csv.DictReader(handle))
            self.assertEqual(len(single_rows), 20)
            self.assertTrue(all(row["not_run"] == "1" and row["mean_get_fct_mbps"] == "" for row in single_rows))

    def test_fake_two_round_sweep_alternates_aggregate_and_single_link_sources(self):
        client_argv, starts, beginnings = [], [], []

        class Remote:
            def __init__(self, **kwargs):
                self.board = kwargs["hostname"] == entry.base.DEFAULT_BOARD_SSH_HOST
            def is_connected(self): return True
            def close(self): pass
            def run(self, command, **kwargs):
                result = ""
                if self.board:
                    argv = client_argv[-1]
                    size = entry.FILE_BYTES if argv.count("--interface") == 2 else entry.SINGLE_LINK_FILE_BYTES
                    attempt = argv[argv.index("--attempt-id") + 1]
                    fct_us = (2000000 + beginnings[-1]["warmup_ms"] * 1000
                              + (beginnings[-1]["sweep_round"] - 1) * 1000000)
                    result = (f"transfer iteration=1/1 direction=GET bytes={size} fragments=256/256 "
                              f"elapsed_us=1000000 throughput_mbps={size*8/1000000:.3f} metric=first_body_to_last_body\n"
                              f"__MINI_LOCAL_SIZE__={size}\n__MINI_WALL_SECONDS__=3.000\n__MINI_CLIENT_RC__=0\n")
                    result += "[get_fct] " + json.dumps(dict(iteration=1, iterations=1, attempt_id=attempt,
                        received_bytes=size, expected_bytes=size,
                        first_get_submit_us=1000000, last_body_us=1000000+fct_us, get_fct_us=fct_us, status="ok")) + "\n"
                for key in ("output_path", "stderr_path"):
                    if kwargs.get(key):
                        path = Path(kwargs[key]);path.parent.mkdir(parents=True, exist_ok=True)
                        path.write_text(result if key == "output_path" else "", encoding="utf-8")
                return core.CommandResult(result, 0, 3)

        def observe(args, method, *values):
            if method == "client_arguments":
                return ["--attempt-id", values[0]]
            if method == "command" and values[0] == "board":
                client_argv.append(list(values[1]))
            if method == "begin":
                beginnings.append(dict(values[1]))
            if method == "end":
                return {"status": "OK", "errors": [], "adaptive_observation_complete": True}

        observer = SimpleNamespace(manifest={"cleanup": {"complete": True}}, cleanup_temporary=lambda **kwargs: True,
            _cleanup_idle=lambda endpoint: True, release_cleanup_lock=lambda: None)

        def create_observer(args, session, log_root, board, server):
            (Path(log_root) / "observability").mkdir(parents=True, exist_ok=True)
            return observer

        def start_server(server, args, *positional, **kwargs):
            starts.append((kwargs["scheduler"], args.adaptive_warmup_seconds))
            return 123

        replacements = dict(SSHRemote=Remote, connect_ssh_with_optional_prompt=Mock(), recover_pending_cleanup=Mock(),
            server_preflight=Mock(side_effect=lambda server, directory, executable, path, **kwargs:
                                  (directory + path, kwargs["expected_bytes"])),
            board_preflight=Mock(), validate_server_scheduler_support=Mock(), start_server_quiet=Mock(side_effect=start_server),
            stop_server=Mock(return_value=True), create_observer=create_observer, observe=observe,
            cleanup_board_attempt=Mock(return_value=True), cleanup_current_session_remote_artifacts=Mock(return_value=True),
            configure_console_logging=Mock())
        with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
            for name, value in replacements.items():
                stack.enter_context(patch.object(core, name, value))
            log_info = stack.enter_context(patch.object(core.LOG, "info"))
            stack.enter_context(patch.object(core.LOG, "error"))
            code = entry.main(["-m", "2", "-n", "2", "--cooldown-s", "0", "--algorithm-cooldown-s", "0", "--output-root", folder])
            self.assertEqual(code, 0)
            messages = [call.args[0] % call.args[1:] for call in log_info.call_args_list]
            for prefix in ("==========", "开始测试:", "GET FCT:", "测试成功:"):
                for milliseconds in range(100, 1001, 100):
                    self.assertTrue(any(message.startswith(prefix) and f"adaptive-{milliseconds}ms" in message
                                        for message in messages), (prefix, milliseconds))
            root = next(Path(folder).iterdir())
            expected_starts = []
            for milliseconds in range(100, 1001, 100):
                expected_starts.append(("adaptive", f"{milliseconds//1000}.{(milliseconds%1000)*1000:06d}"))
                if milliseconds % 200 == 0:
                    expected_starts.append(("original_minrtt", None))
            self.assertEqual(starts, expected_starts * 2)
            self.assertEqual(replacements["stop_server"].call_count, 30)
            self.assertEqual(replacements["server_preflight"].call_count, 2)
            self.assertEqual(replacements["cleanup_board_attempt"].call_count, 60)
            self.assertEqual(len(client_argv), 60)
            self.assertEqual(len(list(root.glob("*/raw_client/*/*.stdout.log"))), 60)
            self.assertFalse(list(root.rglob("aggregation_summary*.csv")))
            self.assertTrue(all(argv[argv.index("--repeat")+1] == "1" for argv in client_argv))
            self.assertEqual(sum(argv.count("--interface") == 2 for argv in client_argv), 40)
            self.assertEqual(sum(argv.count("--interface") == 1 for argv in client_argv), 20)
            for argv, info in zip(client_argv, beginnings):
                if info["mode"] == "agg":
                    self.assertEqual(info["adaptive_warmup_us"], info["warmup_ms"]*1000)
                    self.assertEqual(argv[argv.index("--remote")+1], "/upload/1-500MiB")
                    self.assertEqual(info["expected_bytes"], 524288000)
                    self.assertEqual(info["scheduler_label"], f"adaptive-{info['warmup_ms']}ms")
                else:
                    self.assertIsNone(info["adaptive_warmup_us"])
                    self.assertEqual(argv[argv.index("--remote")+1], "/upload/1-100MiB")
                    self.assertEqual(info["expected_bytes"], 104857600)
            self.assertEqual([info["sweep_round"] for info in beginnings], [1]*30 + [2]*30)
            with (root / "warmup_summary.csv").open(encoding="utf-8-sig", newline="") as handle:
                summaries = list(csv.DictReader(handle))
            self.assertEqual(len(summaries), 10)
            for row in summaries:
                self.assertEqual((int(row["planned"]), int(row["successful"])), (4, 4))
                self.assertEqual(float(row["mean_get_fct_ms"]), 2500+int(row["warmup_ms"]))
                self.assertEqual(int(row["adaptive_observation_complete_count"]), 4)
            with (root / "warmup_round_summary.csv").open(encoding="utf-8-sig", newline="") as handle:
                round_summaries = list(csv.DictReader(handle))
            self.assertEqual(len(round_summaries), 20)
            for row in round_summaries:
                self.assertEqual((int(row["planned"]), int(row["successful"])), (2, 2))
                self.assertEqual(float(row["mean_get_fct_ms"]), 2000+(int(row["sweep_round"])-1)*1000+int(row["warmup_ms"]))
                self.assertEqual(int(row["adaptive_observation_complete_count"]), 2)
            with (root / "single_link_speed_summary.csv").open(encoding="utf-8-sig", newline="") as handle:
                single_summaries = list(csv.DictReader(handle))
            self.assertEqual(len(single_summaries), 20)
            self.assertEqual([int(row["after_warmup_ms"]) for row in single_summaries],
                             [ms for _ in range(2) for ms in range(200, 1001, 200) for _ in range(2)])
            for row in single_summaries:
                self.assertEqual(row["successful"], "1")
                self.assertAlmostEqual(float(row["mean_get_fct_mbps"]), 104857600*8/(2000000+(int(row["sweep_round"])-1)*1000000))


if __name__ == "__main__":
    unittest.main()
