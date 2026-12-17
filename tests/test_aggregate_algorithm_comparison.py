"""Check randomized five-configuration GET plans and the mixed-size transfer wiring."""
from contextlib import ExitStack, redirect_stderr, redirect_stdout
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
SOURCE = ROOT / "test_wht/压测_500MB_聚合算法对比.py"


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


entry = load("aggregate_algorithm_comparison_tests", SOURCE)
core = entry.engine
LABELS = {"ecf", "blest", "original_minrtt", "adaptive-900ms", "adaptive-100ms"}


def read_csv(path):
    with path.open(encoding="utf-8-sig", newline="") as handle:
        return list(csv.DictReader(handle))


class AggregateAlgorithmComparison(unittest.TestCase):
    def test_ca_get_sender_options_and_single_link_isolation(self):
        base = load("ca_get_test", SOURCE.with_name("压测_500MB_GET_FCT.py"))
        engine = base.engine
        for pct in (5, 10, 15):
            args = base.parse_args(["--iterations", "1", "--scheduler", "ca_adaptive",
                                    "--adaptive-warmup-seconds", "1.2", "--ca-slack-pct", str(pct),
                                    "--ca-baseline-seconds", "17.000019", "--ca-alpha-pct", "0",
                                    "--ca-cheap-price", "2", "--ca-expensive-price", "7"])
            plan = engine.build_test_plan(args)
            agg, = [case for case in plan if case.mode == "agg"]
            self.assertEqual(agg.client_scheduler, "adaptive")
            self.assertEqual(agg.server_scheduler, "ca_adaptive")
            self.assertEqual(agg.scheduler_label, f"ca_adaptive-1200ms-{pct:02d}pct")
            self.assertEqual(agg.ca_baseline_us, 17000019)
            self.assertTrue(all(c.ca_slack_pct is None for c in plan if c.mode != "agg"))
            config = engine.warmup_observability.ca_configuration(args, agg)
            for name, warmup in (("ca_adaptive", 1200000), ("original_minrtt", 0)):
                remote = Mock()
                remote.run.side_effect = [
                    engine.CommandResult("__MINI_SERVER_PID__=123\n", 0, 0),
                    engine.CommandResult("__MINI_SERVER_READY__\n", 0, 0),
                    engine.CommandResult(f"listening address=test scheduler={name}\n"
                                         f"adaptive_warmup mode=fixed_duration configured_us={warmup}\n", 0, 0)]
                with patch.object(engine, "observe", return_value=""):
                    engine.start_server_quiet(remote, args, 12, "/tmp/test/server.pid", "test",
                                              scheduler=name, ca_config=config)
                command = remote.run.call_args_list[0].args[0]
                if not warmup:
                    self.assertNotIn("--ca-", command)
                    self.assertNotIn("--adaptive-warmup-seconds", command)
                    continue
                for key, value in (("--scheduler", name), ("--adaptive-warmup-seconds", "1.200000"),
                                   ("--ca-slack-pct", str(pct)), ("--ca-baseline-seconds", "17.000019"),
                                   ("--ca-alpha-pct", "0"), ("--ca-cheap-price", "2"),
                                   ("--ca-expensive-price", "7")):
                    self.assertEqual(command.count(key), 1)
                    self.assertIn(f"{key} {value} ", command)

    def test_ca_defaults_and_rejected_options(self):
        engine = load("ca_engine_test", SOURCE.with_name("压测_100MB_FCT.py"))
        args = engine.parse_gx_args(["--schedulers", "ca_adaptive,ecf", "--iterations", "1"])
        agg = [c for c in engine.build_test_plan(args) if c.mode == "agg" and c.phase == "measured"]
        self.assertEqual([c.scheduler_label for c in agg], ["ca_adaptive-900ms-05pct", "ecf"])
        remote = Mock()
        remote.run.return_value = engine.CommandResult("  --scheduler NAME\n", 0, 0)
        with self.assertRaisesRegex(RuntimeError, "ca_adaptive"):
            engine.validate_server_scheduler_support(remote, args)
        for options in (["--ca-slack-pct", "101"], ["--ca-alpha-pct", "-1"],
                        ["--ca-cheap-price", "3"], ["--direction", "post"]):
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                engine.parse_gx_args(["--scheduler", "ca_adaptive", *options])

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
            self.assertEqual(config["planned_transfers"], 150)
            self.assertEqual(config["planned_aggregate_transfers"], 50)
            self.assertEqual(config["planned_single_link_transfers"], 100)

    def test_every_configuration_has_its_own_following_single_link_pair(self):
        args = entry.parse_args(["-m", "3", "--random-seed", "123"])
        plan = entry.build_test_plan(args)
        self.assertEqual(len(plan), 45)
        self.assertEqual(len({case.case_id for case in plan}), 45)
        for number in range(1, 4):
            cases = [case for case in plan if case.round == number]
            self.assertEqual({case.scheduler_label for case in cases if case.mode == "agg"}, LABELS)
            for position in range(5):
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
                expected = {"adaptive-900ms": "0.900000", "adaptive-100ms": "0.100000"}
                self.assertEqual(agg.adaptive_warmup_seconds, expected.get(agg.scheduler_label))
                self.assertEqual((agg.sweep_round, agg.algorithm_position), (number, position+1))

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
            self.assertEqual(len(entry.build_test_plan(entry.parse_args([]))), 30)

    def test_rejects_options_that_silently_change_the_experiment(self):
        for argv in (["-m", "0"], ["--direction", "post"], ["--repeat", "2"],
                     ["--scheduler", "ecf"], ["--warmup-cycles", "1"],
                     ["--adaptive-warmup-seconds", "0.4"], ["--sequence", "balanced"],
                     ["--order", "rmnet,usb,agg"], ["--execution-mode", "sequential"],
                     ["--remote-path", "/upload/same", "--single-link-remote-path", "/upload/same"]):
            with self.subTest(argv=argv), redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                entry.parse_args(argv)

    def test_dry_run_saves_sizes_order_seed_and_no_ssh(self):
        with tempfile.TemporaryDirectory() as folder, redirect_stdout(io.StringIO()), \
                patch.object(core.SSHRemote, "connect", side_effect=AssertionError("unexpected SSH")):
            self.assertEqual(entry.main(["-m", "2", "--random-seed", "42", "--dry-run",
                                         "--output-root", folder]), 0)
            root = next(Path(folder).iterdir())
            config = json.loads((root / "experiment_config.json").read_text(encoding="utf-8"))
            self.assertEqual((config["planned_transfers"], config["maximum_attempts"]), (30, 30))
            self.assertEqual((config["planned_aggregate_transfers"], config["planned_single_link_transfers"]), (10, 20))
            self.assertEqual(config["measured_planned_get_bytes"], 10*524288000+20*104857600)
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
            self.assertEqual(len(rows), 5)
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
        commands, starts, beginnings = [], [], []

        class Remote:
            def __init__(self, **kwargs):
                self.board = kwargs["hostname"] == entry.base.DEFAULT_BOARD_SSH_HOST
            def is_connected(self): return True
            def close(self): pass
            def run(self, command, **kwargs):
                output = ""
                if self.board:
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

        def start_server(server, args, *positional, **kwargs):
            starts.append((kwargs["scheduler"], args.adaptive_warmup_seconds))
            return 123

        replacements = dict(SSHRemote=Remote, connect_ssh_with_optional_prompt=Mock(),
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
            self.assertEqual(entry.main(["-m", "2", "--random-seed", "42", "--cooldown-s", "0",
                                         "--output-root", folder]), 0)
            root = next(Path(folder).iterdir())
            self.assertEqual(len(commands), 30)
            expected_starts = []
            for info, argv in zip(beginnings, commands):
                key = (info["server_scheduler"], info["adaptive_warmup_seconds"])
                if not expected_starts or expected_starts[-1] != key: expected_starts.append(key)
                if info["mode"] == "agg" and info["scheduler"] == "adaptive":
                    seconds = {100: "0.100000", 900: "0.900000"}[info["warmup_ms"]]
                    self.assertEqual(info["adaptive_warmup_seconds"], seconds)
                    self.assertEqual(info["adaptive_warmup_us"], info["warmup_ms"]*1000)
                # GET warmup belongs to the sending server, not the receiving client.
                self.assertNotIn("--adaptive-warmup-seconds", argv)
                self.assertEqual(argv[argv.index("--repeat")+1], "1")
                self.assertEqual(info["expected_bytes"], 524288000 if info["mode"] == "agg" else 104857600)
                if info["mode"] != "agg":
                    self.assertEqual(argv[argv.index("--scheduler")+1], "original_minrtt")
            self.assertEqual(starts, expected_starts)
            self.assertEqual(replacements["server_preflight"].call_count, 2)
            self.assertEqual(replacements["cleanup_board_attempt"].call_count, 30)
            rows = read_csv(root / "aggregate_single_link_comparison.csv")
            self.assertEqual(len(rows), 10)
            self.assertTrue(all(row["comparison_status"] == "OK" for row in rows))
            self.assertTrue(all(float(row["aggregation_ratio_pct"]) == 250 for row in rows))
            self.assertEqual(len(read_csv(root / "algorithm_summary.csv")), 7)
            self.assertFalse(list(root.rglob("aggregation_summary*.csv")))
            messages = [call.args[0] % call.args[1:] for call in log.call_args_list]
            self.assertTrue(any("第 2/2 轮" in message for message in messages))
            self.assertTrue(any("adaptive-900ms" in message for message in messages))
            self.assertTrue(any("adaptive-100ms" in message for message in messages))

    def test_existing_entry_keeps_its_original_defaults(self):
        old = load("algorithm_comparison_old_500mb", ROOT / "test_wht/压测_500MB_GET_FCT.py")
        entry.parse_args(["-m", "2"])
        args = old.parse_args(["--iterations", "1"])
        self.assertIn("adaptive-v2", args.schedulers)
        self.assertNotEqual(args.order, ["agg", "rmnet", "usb"])


if __name__ == "__main__":
    unittest.main()
