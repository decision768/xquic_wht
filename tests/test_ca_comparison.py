"""Offline regression tests for CA progress, pricing, and per-round baselines."""
from contextlib import ExitStack
import csv
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

SOURCE = Path(__file__).resolve().parents[1] / "test_wht/压测_CA三档_聚合算法对比.py"
spec = importlib.util.spec_from_file_location("ca_comparison_tests", SOURCE)
ca = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = ca
spec.loader.exec_module(ca)
core = ca.engine


def read(path):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        return list(csv.DictReader(stream))


def observation(meta, attempt):
    records, receipts = [], []
    for ep in ("board", "server"):
        ids = dict(attempt_id=attempt, endpoint=ep, conn_uid=ep+"-conn", writer_prefix=ep)
        receipts.append(dict(**ids, status="OK", transport_seq=3))
        for n, kind in enumerate(("start", "periodic", "end"), 1):
            paths = [dict(path_id=pid, path_state=2, wire_sent_bytes=n*amount*ca.MIB,
                          interface_name=name if ep == "board" else "")
                     for pid, name, amount in ((7, "rmnet_data0", 100), (0, "usb0", 300))]
            row = dict(**ids, paths=paths, checksum_valid=True, sample_seq=n, sample_kind=kind,
                       scheduler_name=meta["server_scheduler"], ca_reason="no_get")
            if n > 1 and meta["scheduler"] == ca.CA:
                row.update(ca_reason="behind", ca_mode="performance", ca_entries=0,
                           ca_elapsed_us=n*100000, ca_body_bytes=n*200, warmup_config_us=900000,
                           ca_slack_pct=meta["ca_slack_pct"], ca_alpha_pct=50, ca_high_price=3, ca_cheap_price=1,
                           ca_cheap_id=7, ca_expensive_id=0,
                           ca_ref_us=meta["ca_baseline_us"]*(100+meta["ca_slack_pct"])//100)
            records.append(row)
    return records, receipts


class CAComparison(unittest.TestCase):
    def test_plan_sizes_seed_and_pairing(self):
        for size, expected, url in ((500, 500*ca.MIB, "/upload/1-500MiB"), (1000, 2**30, "/upload/1-1GiB")):
            args = ca.parse_args(["--file-size", str(size), "-m", "2", "--random-seed", "123"])
            plan = ca.build_test_plan(args)
            self.assertEqual(plan, ca.build_test_plan(args))
            self.assertEqual(len(plan), 42)
            self.assertEqual(sum(c.ca_slack_pct is not None for c in plan), 6)
            self.assertNotEqual(*args.round_algorithm_orders)
            for order in args.round_algorithm_orders:
                self.assertEqual(set(order[:3]), set(ca.BASELINE_PROFILES))
                self.assertEqual(set(order[3:]), {"adaptive-900ms", *args.ca_levels_by_label})
            for a, b, c in zip(plan[::3], plan[1::3], plan[2::3]):
                self.assertEqual((a.file_bytes, a.remote_path), (expected, url))
                self.assertEqual([b.mode, c.mode], ["rmnet", "usb"])
                self.assertTrue(all(x.file_bytes == 100*ca.MIB and x.after_algorithm == a.profile
                                    and x.server_scheduler == x.client_scheduler == ca.CONTROL
                                    and not x.warmup_ms and x.ca_baseline_us is None for x in (b, c)))

    def test_partial_round_weights_successful_transfers_and_ignores_retries(self):
        args = ca.parse_args([])
        def record(name, n, fct):
            return dict(profile=name, mode="agg", round=n, success=bool(fct), get_fct_us=fct, get_fct_status="ok",
                        filesize=args.file_bytes, get_fct_received_bytes=args.file_bytes, get_fct_expected_bytes=args.file_bytes)
        rows = [record(ca.CONTROL, 1, 0), record(ca.CONTROL, 1, 10), record("ecf", 1, 20),
                record("blest", 1, 30), record("adaptive-900ms", 1, 9999)]
        args.round_baselines[1] = ca.round_inputs(args, 1, rows)
        rows += [record("ecf", 2, 40), record("blest", 2, 50), record(ca.CONTROL, 2, 0)]
        args.round_baselines[2] = ca.round_inputs(args, 2, rows)
        self.assertEqual(args.round_baselines[2]["participants"], "ecf,blest")
        self.assertEqual(args.round_baselines[2]["cumulative_count"], 5)
        self.assertEqual(args.round_baselines[2]["ca_baseline_us"], 30)
        self.assertEqual(ca.round_inputs(args, 3, rows)["ca_baseline_us"], 30)
        self.assertIsNone(ca.round_inputs(args, 1, [])["ca_baseline_us"])

    def test_checkpoint_feedback_mapping_and_cost(self):
        meta = dict(scheduler=ca.CA, server_scheduler=ca.CA, ca_baseline_us=17516950, ca_slack_pct=5,
                    ca_alpha_pct=50, ca_cheap_price=1, ca_expensive_price=3, warmup_ms=900, file_bytes=2**30)
        data, cp = observation(meta, "a")
        audit = ca.audit_transport("a", meta, data, cp)
        self.assertEqual(audit["ca_ref_us"], 18392797)
        self.assertEqual(audit["ca_validation"], "OK")
        self.assertEqual(audit["wire_5g1_bytes"], 300*ca.MIB)
        self.assertEqual(audit["wire_5g2_bytes"], 900*ca.MIB)
        self.assertIn("invalid_reason", ca.audit_transport("a", meta, data[:-1], cp))
        data[-1]["ca_cheap_id"] = 0
        self.assertEqual(ca.audit_transport("a", meta, data, cp)["ca_validation"], "INVALID_MAPPING")
        data[-1]["ca_cheap_id"] = 7
        data[-1]["ca_slack_pct"] = 15
        self.assertIn("configuration_error", ca.audit_transport("a", meta, data, cp))
        self.assertIn("configuration_error", ca.audit_transport("a", meta, data, cp[1:]))
        data[-1]["ca_slack_pct"] = 5
        for r in data[-2:]:
            r.update(ca_elapsed_us=0, ca_body_bytes=0)
        self.assertEqual(ca.audit_transport("a", meta, data, cp)["ca_validation"], "NO_FEEDBACK")
        data[-1]["paths"][0]["wire_sent_bytes"] = 0
        self.assertNotIn("wire_5g1_bytes", ca.audit_transport("a", meta, data, cp))

    def test_no_baseline_skips_only_ca_blocks(self):
        args = ca.parse_args(["-m", "1"])
        with tempfile.TemporaryDirectory() as d, patch.object(core.LOG, "warning"):
            actual = [ca.resolve_case(Path(d), args, case, []) for case in ca.build_test_plan(args)]
            self.assertEqual(sum(c is None for c in actual), 9)
            self.assertEqual({c.profile for c in actual if c and c.mode == "agg"},
                             {*ca.BASELINE_PROFILES, "adaptive-900ms"})
            self.assertEqual(read(Path(d)/"ca_round_baselines.csv")[0]["skipped_reason"],
                             "no_successful_control")

    def test_counter_lifetimes_and_ambiguous_reset(self):
        def sample(pid, generation, value, state):
            return dict(path_id=pid, mapping_generation=generation, wire_sent_bytes=value, path_state=state)
        mapping = {7: "rmnet_data0", 3: "usb0"}
        rows = [dict(paths=[sample(7, 1, 50, 2), sample(3, 1, 10, 2)]),
                dict(paths=[sample(7, 2, 80, 4), sample(3, 1, 15, 2)]),
                dict(paths=[sample(7, 3, 20, 2), sample(3, 1, 35, 2)])]
        self.assertEqual(ca._wire_totals(rows, mapping), [100, 35])
        rows[1]["paths"][0]["path_state"] = 2
        with self.assertRaises(ValueError):
            ca._wire_totals(rows, mapping)

    def test_two_round_engine_and_outputs(self):
        starts, attempts, commands = [], [], []

        class Remote:
            def __init__(self, **kw):
                self.board = kw["hostname"] == ca.base.DEFAULT_BOARD_SSH_HOST
            def is_connected(self): return True
            def close(self): pass
            def run(self, command, **kwargs):
                out = ""
                if self.board:
                    argv = commands[-1]
                    meta = attempts[-1]
                    size = meta["file_bytes"]
                    attempt = argv[argv.index("--attempt-id")+1]
                    fct = 2000000
                    if meta["profile"] in ca.BASELINE_PROFILES:
                        fct = (meta["round"]*10 + ca.BASELINE_PROFILES.index(meta["profile"]))*1000000
                    out = (f"transfer iteration=1/1 direction=GET bytes={size} fragments=128/128 "
                           f"elapsed_us=1000000 throughput_mbps={size*8/1000000:.3f} metric=first_body_to_last_body\n"
                           f"__MINI_LOCAL_SIZE__={size}\n__MINI_WALL_SECONDS__=30.000\n__MINI_CLIENT_RC__=0\n")
                    out += "[get_fct] " + json.dumps(dict(iteration=1, iterations=1, attempt_id=attempt,
                        received_bytes=size, expected_bytes=size, first_get_submit_us=1000000,
                        last_body_us=1000000+fct, get_fct_us=fct, status="ok")) + "\n"
                for key in ("output_path", "stderr_path"):
                    if kwargs.get(key):
                        Path(kwargs[key]).write_text(out if key == "output_path" else "", encoding="utf-8")
                return core.CommandResult(out, 0, 30)

        def observe(args, method, *values):
            if method == "client_arguments": return ["--attempt-id", values[0]]
            if method == "command" and values[0] == "board": commands.append(list(values[1]))
            if method == "begin": attempts.append(values[1])
            if method == "end":
                meta, tag = attempts[-1], values[0]
                result = dict(status="OK", errors=[], adaptive_observation_complete=True)
                if meta["mode"] == "agg":
                    result["transport_audit"] = args.audit_transport(tag, meta, *observation(meta, tag))
                return result

        def create_observer(args, session, root, *remotes):
            (Path(root) / "observability").mkdir()
            return SimpleNamespace(manifest={"cleanup": {"complete": True}}, cleanup_temporary=lambda **kw: True,
                                   _cleanup_idle=lambda endpoint: True, release_cleanup_lock=lambda: None)

        def start_server(*args, **kwargs):
            if kwargs["scheduler"] == ca.CA:
                starts.append(kwargs["ca_config"])
            else:
                self.assertIsNone(kwargs["ca_config"])
            return 123

        with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
            stack.enter_context(patch.multiple(core, SSHRemote=Remote, connect_ssh_with_optional_prompt=Mock(),
                recover_pending_cleanup=Mock(), server_preflight=lambda s, d, e, p, **kw: (d+p, kw["expected_bytes"]),
                board_preflight=Mock(), validate_server_scheduler_support=Mock(), start_server_quiet=start_server,
                stop_server=Mock(return_value=True), create_observer=create_observer, observe=observe,
                cleanup_board_attempt=Mock(return_value=True), cleanup_current_session_remote_artifacts=Mock(return_value=True),
                configure_console_logging=Mock()))
            stack.enter_context(patch.object(core.LOG, "info"))
            self.assertEqual(ca.main(["-m", "2", "--file-size", "1000", "--random-seed", "42", "--cooldown-s", "0",
                                      "--output-root", folder]), 0)
            root = next(Path(folder).iterdir())
            self.assertEqual(len(commands), 42)
            self.assertEqual([r["ca_baseline_us"] for r in starts], [11000000]*3 + [16000000]*3)
            self.assertEqual([r["cumulative_count"] for r in read(root/"ca_round_baselines.csv")], ["3", "6"])
            self.assertEqual(len(read(root/"get_transfers.csv")), 42)
            self.assertEqual(len(read(root/"aggregate_single_link_comparison.csv")), 14)
            cases = read(root/"ca_cost_cases.csv")
            self.assertEqual(len(cases), 14)
            self.assertTrue(all(float(r["cost"]) == 3000 for r in cases))
            summary = read(root/"ca_cost_summary.csv")
            self.assertEqual(len(summary), 3)
            for r in summary:
                self.assertEqual((r["round_mean_common_rounds"], r["original_minrtt_common_rounds"]), ("2","2"))
                self.assertEqual(float(r["round_mean_control_mean_get_fct_us"]), 16000000)
                self.assertEqual(float(r["original_minrtt_control_mean_get_fct_us"]), 15000000)
                self.assertEqual(r["zero_entries"], "2")


if __name__ == "__main__":
    unittest.main()
