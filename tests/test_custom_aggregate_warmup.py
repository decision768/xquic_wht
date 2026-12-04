"""Exercise the custom aggregate entry without connecting to either endpoint."""
from contextlib import ExitStack, redirect_stderr, redirect_stdout
import csv
import importlib.util
import io
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


entry = load("custom_aggregate_warmup_tests", ROOT / "test_wht/压测_自定义预热_聚合.py")
core = entry.engine


def read_csv(path):
    with path.open(encoding="utf-8-sig", newline="") as handle:
        return list(csv.DictReader(handle))


class CustomAggregateWarmup(unittest.TestCase):
    def test_each_round_shuffles_without_missing_or_repeating_values(self):
        args = entry.parse_args(["-m", "10", "--warmup-ms", "300", "700", "800", "--random-seed", "123"])
        plan = entry.build_test_plan(args)
        self.assertEqual(len(plan), 30)
        orders = [[case.warmup_ms for case in plan if case.sweep_round == number] for number in range(1, 11)]
        self.assertTrue(all(sorted(order) == [300, 700, 800] for order in orders))
        self.assertTrue(all(before != after for before, after in zip(orders, orders[1:])))
        self.assertEqual(orders, args.round_warmup_orders_ms)
        self.assertEqual(len({case.case_id for case in plan}), 30)
        self.assertTrue(all(case.mode == "agg" and case.file_bytes == 524288000
                            and case.remote_path == "/upload/1-500MiB" and not case.baseline_position
                            and case.round == case.sweep_round and case.repeat_index == 1 for case in plan))
        self.assertEqual((args.get_repeat, args.retries, args.order), (1, 0, ["agg"]))
        args = entry.parse_args(["--warmup-ms", "800,300,700"])
        self.assertEqual(args.warmup_ms, [800, 300, 700])
        self.assertEqual(sorted(case.warmup_ms for case in entry.build_test_plan(args)), [300, 700, 800])

    def test_seed_reproduces_plan_and_default_seed_is_saved(self):
        arguments = ["-m", "10", "--warmup-ms", "300", "700", "1200", "4000"]
        first = entry.build_test_plan(entry.parse_args([*arguments, "--random-seed", "123"]))
        repeated = entry.build_test_plan(entry.parse_args([*arguments, "--random-seed", "123"]))
        different = entry.build_test_plan(entry.parse_args([*arguments, "--random-seed", "456"]))
        self.assertEqual(first, repeated)
        self.assertNotEqual([case.warmup_ms for case in first], [case.warmup_ms for case in different])
        with patch.object(entry.secrets, "randbits", return_value=987654321) as generate:
            args = entry.parse_args([])
        self.assertEqual(args.random_seed, 987654321)
        generate.assert_called_once_with(64)

    def test_single_and_two_value_lists_finish_with_valid_rounds(self):
        for values in ([700], [300, 700]):
            with self.subTest(values=values):
                args = entry.parse_args(["-m", "10", "--random-seed", "42", "--warmup-ms", *map(str, values)])
                plan = entry.build_test_plan(args)
                self.assertEqual(len(plan), 10*len(values))
                self.assertTrue(all(sorted(order) == values for order in args.round_warmup_orders_ms))
                if len(values) > 1:
                    self.assertTrue(all(before != after for before, after in
                                        zip(args.round_warmup_orders_ms, args.round_warmup_orders_ms[1:])))

    def test_file_size_1000_reuses_original_one_gib_source(self):
        args = entry.parse_args(["--file-size", "1000", "--warmup-ms", "50", "2000"])
        plan = entry.build_test_plan(args)
        self.assertTrue(all(case.file_bytes == 1073741824 and case.remote_path == "/upload/1-1GiB" for case in plan))
        self.assertEqual({case.warmup_ms: case.adaptive_warmup_seconds for case in plan}, {50: "0.050000", 2000: "2.000000"})
        custom = entry.parse_args(["--file-size", "1000", "--remote-path", "/upload/existing-large"])
        self.assertTrue(all(case.remote_path == "/upload/existing-large" and case.file_bytes == 1073741824
                            for case in entry.build_test_plan(custom)))

    def test_invalid_inputs_cannot_change_aggregate_only_profile(self):
        cases = (["-m", "0"], ["--file-size", "1001"], ["--warmup-ms", "0"],
                 ["--warmup-ms", "-1"], ["--warmup-ms", "300.5"], ["--warmup-ms", "300", "300"],
                 ["--warmup-ms", str(2**64)], ["--warmup-ms"], ["--single-link-every", "2"],
                 ["--order", "rmnet,agg,usb"], ["--direction", "post"], ["--repeat", "2"],
                 ["--scheduler", "ecf"], ["--warmup-cycles", "1"], ["--adaptive-warmup-seconds", "0.5"])
        for arguments in cases:
            with self.subTest(arguments=arguments), redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                entry.parse_args(arguments)

    def test_dry_run_records_selected_size_and_only_requested_warmups(self):
        for size, expected_bytes, source in ((500, 524288000, "/upload/1-500MiB"),
                                              (1000, 1073741824, "/upload/1-1GiB")):
            with self.subTest(size=size), tempfile.TemporaryDirectory() as folder, \
                    patch.object(core.SSHRemote, "connect", side_effect=AssertionError("unexpected SSH")), \
                    redirect_stdout(io.StringIO()):
                self.assertEqual(entry.main(["-m", "10", "--file-size", str(size), "--warmup-ms", "300", "700", "800",
                                             "--dry-run", "--output-root", folder]), 0)
                config_path = next(Path(folder).glob("*/experiment_config.json"))
                config = json.loads(config_path.read_text(encoding="utf-8"))
                self.assertEqual((config["planned_transfers"], config["maximum_attempts"]), (30, 30))
                self.assertEqual(config["file_bytes"], expected_bytes)
                self.assertEqual(config["measured_planned_get_bytes"], 30 * expected_bytes)
                self.assertEqual(config["server_source_path"], "/root/test_xquic_server" + source)
                self.assertEqual(config["warmup_values_ms"], [300, 700, 800])
                self.assertFalse(config["single_link_baselines"])
                self.assertEqual(config["file_bytes_by_mode"], {"agg": expected_bytes})
                self.assertNotIn("single_link_remote_path", config)
                rows = read_csv(config_path.with_name("test_plan.csv"))
                self.assertEqual(len(rows), 30)
                self.assertIsInstance(config["random_seed"], int)
                orders = config["round_warmup_orders_ms"]
                self.assertEqual(len(orders), 10)
                self.assertTrue(all(sorted(order) == [300, 700, 800] for order in orders))
                self.assertTrue(all(before != after for before, after in zip(orders, orders[1:])))
                self.assertEqual([int(row["warmup_ms"]) for row in rows], [ms for order in orders for ms in order])
                self.assertTrue(all(row["mode"] == "agg" and row["files_per_connection"] == "1"
                                    and int(row["file_bytes"]) == expected_bytes for row in rows))

    def test_direct_launch_prompts_and_keeps_500_as_default(self):
        with tempfile.TemporaryDirectory() as folder, redirect_stdout(io.StringIO()), \
                patch.object(entry, "DEFAULT_OUTPUT_ROOT", folder), patch.object(core, "DEFAULT_DRY_RUN", True), \
                patch("builtins.input", side_effect=["10", "", "300 700 800"]) as prompt, \
                patch.object(core.SSHRemote, "connect", side_effect=AssertionError("unexpected SSH")):
            self.assertEqual(entry.main([]), 0)
            self.assertEqual(prompt.call_count, 3)
            config = json.loads(next(Path(folder).glob("*/experiment_config.json")).read_text(encoding="utf-8"))
            self.assertEqual((config["sweep_rounds"], config["file_size_option"], config["planned_transfers"]), (10, 500, 30))

    def test_stopped_run_preserves_missing_measurements_for_custom_values(self):
        args = entry.parse_args(["-m", "2", "--warmup-ms", "700", "300", "800"])
        plan = entry.build_test_plan(args)
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            entry.write_experiment_results(root, "stopped", args, plan, [], {plan[0].case_id})
            rows = read_csv(root / "warmup_summary.csv")
            self.assertEqual([int(row["warmup_ms"]) for row in rows], [700, 300, 800])
            stopped_row = next(row for row in rows if int(row["warmup_ms"]) == plan[0].warmup_ms)
            self.assertEqual((stopped_row["aborted"], stopped_row["not_run"]), ("1", "1"))
            self.assertTrue(all(row["mean_get_fct_mbps"] == "" for row in rows))
            self.assertEqual(len(read_csv(root / "warmup_round_summary.csv")), 6)
            self.assertEqual(len(read_csv(root / "case_results.csv")), 6)
            self.assertFalse(list(root.rglob("single_link_speed_summary.csv")))

    def test_original_entry_keeps_its_ten_step_periodic_single_link_plan(self):
        original = load("custom_tests_original_sweep", ROOT / "test_wht/压测_1GiB_聚合预热扫描.py")
        entry.parse_args(["--file-size", "1000", "--warmup-ms", "300", "800"])
        original_plan = original.build_test_plan(original.parse_args([]))
        self.assertEqual(len(original_plan), 20)
        self.assertEqual(sum(case.mode != "agg" for case in original_plan), 10)
        self.assertTrue(all(case.file_bytes == 524288000 for case in original_plan if case.mode == "agg"))

    def test_transfer_flow_restarts_for_selected_values_and_writes_only_aggregate_results(self):
        for size, expected in ((500, 524288000), (1000, 1073741824)):
            with self.subTest(size=size), tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
                commands, starts, beginnings = [], [], []

                class Remote:
                    def __init__(self, **kwargs):
                        self.board = kwargs["hostname"] == entry.sweep.base.DEFAULT_BOARD_SSH_HOST
                    def is_connected(self): return True
                    def close(self): pass
                    def run(self, command, **kwargs):
                        result = ""
                        if self.board:
                            argv = commands[-1]
                            attempt = argv[argv.index("--attempt-id")+1]
                            fct = 2000000 + beginnings[-1]["warmup_ms"]*1000
                            result = (f"transfer iteration=1/1 direction=GET bytes={expected} fragments=256/256 "
                                      f"elapsed_us=1000000 throughput_mbps={expected*8/1000000:.3f} metric=first_body_to_last_body\n"
                                      f"__MINI_LOCAL_SIZE__={expected}\n__MINI_WALL_SECONDS__=3.000\n__MINI_CLIENT_RC__=0\n")
                            result += "[get_fct] " + json.dumps(dict(iteration=1, iterations=1, attempt_id=attempt,
                                received_bytes=expected, expected_bytes=expected, first_get_submit_us=1000000,
                                last_body_us=1000000+fct, get_fct_us=fct, status="ok")) + "\n"
                        for key in ("output_path", "stderr_path"):
                            if kwargs.get(key):
                                path = Path(kwargs[key])
                                path.parent.mkdir(parents=True, exist_ok=True)
                                path.write_text(result if key == "output_path" else "", encoding="utf-8")
                        return core.CommandResult(result, 0, 3)

                def observe(args, method, *values):
                    if method == "client_arguments": return ["--attempt-id", values[0]]
                    if method == "command" and values[0] == "board": commands.append(list(values[1]))
                    if method == "begin": beginnings.append(dict(values[1]))
                    if method == "end": return {"status": "OK", "errors": [], "adaptive_observation_complete": True}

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
                                          (directory+path, kwargs["expected_bytes"])), board_preflight=Mock(),
                    validate_server_scheduler_support=Mock(), start_server_quiet=Mock(side_effect=start_server),
                    stop_server=Mock(return_value=True), create_observer=create_observer, observe=observe,
                    cleanup_board_attempt=Mock(return_value=True), cleanup_current_session_remote_artifacts=Mock(return_value=True),
                    configure_console_logging=Mock())
                for name, value in replacements.items(): stack.enter_context(patch.object(core, name, value))
                log_info = stack.enter_context(patch.object(core.LOG, "info"))
                stack.enter_context(patch.object(core.LOG, "error"))
                self.assertEqual(entry.main(["-m", "2", "--file-size", str(size), "--warmup-ms", "700", "300", "800",
                                             "--random-seed", "123", "--cooldown-s", "0", "--output-root", folder]), 0)
                root = next(Path(folder).iterdir())
                config = json.loads((root / "experiment_config.json").read_text(encoding="utf-8"))
                orders = config["round_warmup_orders_ms"]
                expected_order = [ms for order in orders for ms in order]
                self.assertEqual(starts, [("adaptive", f"{ms//1000}.{(ms%1000)*1000:06d}")
                                          for index, ms in enumerate(expected_order)
                                          if index == 0 or ms != expected_order[index-1]])
                self.assertEqual(replacements["server_preflight"].call_count, 1)
                self.assertEqual(replacements["server_preflight"].call_args.kwargs["expected_bytes"], expected)
                self.assertEqual(replacements["cleanup_board_attempt"].call_count, 6)
                self.assertEqual(len(commands), 6)
                self.assertTrue(all(argv.count("--interface") == 2 and argv[argv.index("--repeat")+1] == "1" for argv in commands))
                self.assertEqual([row["warmup_ms"] for row in beginnings], expected_order)
                self.assertTrue(all(row["expected_bytes"] == expected for row in beginnings))
                messages = [call.args[0] % call.args[1:] for call in log_info.call_args_list]
                headers = [message for message in messages if message.startswith("==========")]
                self.assertEqual(headers, [
                    f"========== measured 第 {number}/2 轮 算法=adaptive-{ms}ms =========="
                    for number, order in enumerate(orders, 1) for ms in order
                ])
                self.assertEqual([message for message in messages if message.startswith("本轮预热顺序:")], [
                    f"本轮预热顺序: 第 {number}/2 轮，{' → '.join(map(str, order))} ms"
                    for number, order in enumerate(orders, 1)
                ])
                results = read_csv(root / "case_results.csv")
                self.assertEqual(len(results), 6)
                self.assertTrue(all(row["status"] == "SUCCESS" and row["mode"] == "agg" for row in results))
                summaries = read_csv(root / "warmup_summary.csv")
                self.assertEqual([int(row["warmup_ms"]) for row in summaries], [700, 300, 800])
                for row in summaries:
                    self.assertEqual((row["planned"], row["successful"]), ("2", "2"))
                    self.assertAlmostEqual(float(row["mean_get_fct_mbps"]), expected*8/(2000000+int(row["warmup_ms"])*1000))
                self.assertFalse(list(root.rglob("single_link_speed_summary.csv")))
                self.assertFalse(list(root.rglob("aggregation_summary*.csv")))
                self.assertEqual(len(list(root.glob("*/raw_client/*/*.stdout.log"))), 6)


if __name__ == "__main__":
    unittest.main()
