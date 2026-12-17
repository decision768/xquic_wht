#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""双 5G GET 费用对比。500MiB 或 1GiB 聚合后，两条单链路各测 100MiB。

python 压测_CA三档_聚合算法对比.py -m 2 --file-size 500 --random-seed 123 --dry-run
python 压测_CA三档_聚合算法对比.py -m 10 --file-size 1000
默认 7 组聚合，每轮 21 次 GET。CA 基准取本次实验截至当前轮的成功基准算法 GET FCT 累计均值。
先随机测 original_minrtt、ecf、blest，再随机测 adaptive-900ms 和 CA 各档。
每次成功的基准聚合计入一次，失败及单链路不计入。新实验从零开始累计。
与同目录的 500MB 聚合算法对比入口及其配套模块一起使用。
"""
from __future__ import annotations

import csv
from dataclasses import replace
import importlib.util
import json
import math
from pathlib import Path
import secrets
import statistics
import sys
from collections import Counter


# 用户配置区。命令行参数优先。
DEFAULT_ROUNDS = 1
DEFAULT_FILE_SIZE = 500  # 500 = 500MiB，1000 = 1GiB
DEFAULT_RANDOM_SEED = None
DEFAULT_CA_SLACK_PCT = (5, 10, 15)  # 仅改变 CA 的 FCT 放宽比例
DEFAULT_CA_WARMUP_MS = 900
DEFAULT_OUTPUT_ROOT = str(Path(__file__).resolve().parent / "log_CA三档_聚合算法对比")

MIB = 1024 * 1024
FILES = {500: (500 * MIB, "/upload/1-500MiB", "500MiB"),
         1000: (1024 * MIB, "/upload/1-1GiB", "1GiB")}
CONTROL = "original_minrtt"
CA = "ca_adaptive"
INTERFACES = ("rmnet_data0", "usb0")


def _load_comparison():
    path = Path(__file__).with_name("压测_500MB_聚合算法对比.py")
    if not path.is_file():
        raise SystemExit(f"缺少配套聚合对比入口 {path}")
    spec = importlib.util.spec_from_file_location("xquic_ca_comparison_base", path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


comparison = _load_comparison()
base = comparison.base
engine = comparison.engine
warmup = engine.warmup_observability
BASELINE_PROFILES = (CONTROL, "ecf", "blest")
CONTROLS = ((CONTROL, CONTROL, None), ("ecf", "ecf", None), ("blest", "blest", None),
            ("adaptive-900ms", "adaptive", 900))


def _options(parser):
    comparison._add_arguments(parser)
    parser.set_defaults(random_seed=DEFAULT_RANDOM_SEED)
    parser._option_string_actions["--ca-baseline-seconds"].help = "本入口使用动态基准，不能指定固定秒数"
    parser._option_string_actions["--execution-mode"].help = "每轮先随机测三组基准，再随机测其余配置"
    parser._option_string_actions["--adaptive-warmup-seconds"].help = "CA 预热秒数，默认 0.9，对照组 Adaptive 固定 900ms"
    parser.add_argument("--file-size", type=int, choices=(500, 1000), default=DEFAULT_FILE_SIZE,
                        help="聚合文件 500=500MiB，1000=1GiB；单链路始终为100MiB")
    parser.add_argument("--ca-levels", nargs="+", type=int, default=DEFAULT_CA_SLACK_PCT,
                        help="放宽百分比列表，默认 5 10 15；所有 CA 组共用预热时间和基准")


def parse_args(argv=None):
    base._apply_defaults()
    schedulers = [item[1] for item in CONTROLS] + [CA]
    engine.DEFAULT_SCHEDULERS = tuple(schedulers)
    engine.DEFAULT_ITERATIONS = DEFAULT_ROUNDS
    engine.DEFAULT_RETRIES = 0
    engine.DEFAULT_OUTPUT_ROOT = DEFAULT_OUTPUT_ROOT
    engine.DEFAULT_MODE_ORDER = "agg,rmnet,usb"
    engine.DEFAULT_EXECUTION_MODE = "round-robin"
    engine.DEFAULT_SEQUENCE = "fixed"
    engine.DEFAULT_ALGORITHM_COOLDOWN_S = 0.0
    engine.DEFAULT_REMOTE_PATH = None
    args = base._parse_base_args(
        argv, get_only=True, description=__doc__, configure_parser=_options,
        iteration_options=("--rounds", "-m", "--iterations"),
        remote_path_help="聚合源文件，默认按 --file-size 选择已有的 500MiB 或 1GiB 文件",
        single_link_remote_path=base.DEFAULT_SINGLE_LINK_REMOTE_PATH)
    if args.scheduler or set(args.schedulers) != set(schedulers) or args.order != ["agg", "rmnet", "usb"]:
        raise SystemExit("本入口固定测试四组对照及 CA 档位，每次聚合后依次测 rmnet_data0 和 usb0")
    if args.execution_mode != "round-robin" or args.sequence != "fixed" or args.warmup_cycles or args.get_repeat != 1:
        raise SystemExit("本入口逐轮随机，要求 round-robin、fixed、--warmup-cycles 0、--repeat 1")
    if args.disable_observer or args.observer_interval_ms != 100:
        raise SystemExit("费用对比需要开启 P0 观测并保持 100ms 间隔")
    if args.ca_slack_pct is not None:
        raise SystemExit("此入口请使用 --ca-levels 5 10 15 指定各档放宽比例")
    if (not args.ca_levels or len(set(args.ca_levels)) != len(args.ca_levels)
            or any(type(p) is not int or not 0 <= p <= 100 for p in args.ca_levels)):
        raise SystemExit("放宽比例须为 0 到 100 之间的不重复整数")
    if args.cc and args.cc != "bbr":
        raise SystemExit("本实验使用 BBR，请保留 --cc bbr")
    args.file_bytes, default_path, args.file_size_label = FILES[args.file_size]
    args.remote_path = args.remote_path or default_path
    if args.remote_path == args.single_link_remote_path:
        raise SystemExit("聚合与单链路不能使用同一个源文件")
    if args.ca_baseline_seconds is not None:
        raise SystemExit("本入口根据本次实验累计 FCT 自动计算基准，不接受固定 --ca-baseline-seconds")
    args.baseline_source = "cumulative_successful_controls"
    args.round_baselines = {}
    args.resolve_case = resolve_case
    args.ca_settings = warmup.ca_configuration(args)
    args.ca_settings.pop("ca_slack_pct")
    args.ca_settings.pop("ca_baseline_us")
    ca_ms = DEFAULT_CA_WARMUP_MS
    if args.adaptive_warmup_seconds is not None:
        us = warmup.configuration(args, CA)["adaptive_warmup_us"]
        if us % 1000:
            raise SystemExit("此入口的 CA 预热时长请使用整毫秒")
        ca_ms = us // 1000
    if type(ca_ms) is not int or not 0 < ca_ms <= (2**64 - 1) // 1000:
        raise SystemExit("CA 预热毫秒数必须为有效正整数")
    args.ca_levels_by_label = {f"ca_adaptive-{p:02d}pct": p for p in args.ca_levels}
    args.configurations = CONTROLS + tuple((label, CA, ca_ms) for label in args.ca_levels_by_label)
    args.get_file_bytes_by_mode = dict(agg=args.file_bytes, rmnet=100*MIB, usb=100*MIB)
    engine.DEFAULT_GET_BYTES = args.file_bytes
    engine.DEFAULT_GET_MIB = args.file_bytes // MIB
    engine.DEFAULT_REMOTE_PATH = args.remote_path
    args.sweep_rounds = args.iterations
    args.show_sweep_round_progress = True
    args.benchmark_profile = f"GET_CA_{args.file_size_label}_randomized_after_each_100MiB"
    if args.random_seed is None:
        args.random_seed = secrets.randbits(64)
    args.audit_transport = audit_transport
    args.write_cost_progress = write_cost_tables
    return args


def build_test_plan(args):
    plan = comparison.build_test_plan(args, args.configurations, first_group=len(BASELINE_PROFILES))
    return [replace(c, **args.ca_settings, ca_slack_pct=args.ca_levels_by_label[c.profile])
            if c.server_scheduler == CA else c for c in plan]


def reference_us(baseline, pct):
    return baseline * (100 + pct) // 100


def write_experiment_plan(root, session, args, plan):
    base.write_experiment_plan(root, session, args, plan)
    path = Path(root) / "experiment_config.json"
    config = json.loads(path.read_text(encoding="utf-8"))
    groups = []
    for label, name, ms in args.configurations:
        group = dict(label=label, scheduler=name, warmup_ms=ms)
        if name == CA:
            pct = args.ca_levels_by_label[label]
            group.update(**args.ca_settings, ca_slack_pct=pct,
                         ca_ref_us=None, ca_baseline_us=None, baseline_source=args.baseline_source)
        groups.append(group)
    n = len(groups)
    config.update(
        script_entrypoint=Path(__file__).name, rounds=args.iterations, file_size_option=args.file_size,
        file_size_label=args.file_size_label, aggregate_file_bytes=args.file_bytes,
        ca_adaptive=dict(**args.ca_settings, baseline_source=args.baseline_source,
                         levels_pct=list(args.ca_levels), warmup_ms=args.configurations[-1][2]),
        adaptive_warmup=dict(mode="per_case", source="test_plan.csv"),
        algorithm_configurations=groups, random_seed=args.random_seed,
        round_algorithm_orders=args.round_algorithm_orders, algorithm_position_counts=None,
        execution_order="shuffle_controls_then_shuffle_adaptive_and_ca_each_followed_by_rmnet_usb",
        randomization_policy="no_identical_adjacent_round_orders",
        single_link_scope="rmnet_then_usb_after_every_aggregate_including_last",
        single_link_comparison_statistic="paired_after_only_sum_of_two_single_link_rates",
        scheduler_scope="GET aggregate receiver=adaptive; single-link both=original_minrtt",
        planned_transfers=len(plan), planned_aggregate_transfers=n*args.iterations,
        planned_single_link_transfers=2*n*args.iterations, cost_comparison_controls=["round_mean", CONTROL],
        baseline_profiles=BASELINE_PROFILES, baseline_weighting="one_per_successful_control_including_current_round",
        files_per_connection=1, get_fct_case_statistic="single_file_per_connection")
    path.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding="utf-8")
    engine.LOG.info("在线基准取本次累计成功的 original_minrtt、ecf、blest 聚合 GET FCT 均值，含当前轮")
    engine.LOG.info("随机种子=%s，每轮 %s 次 %s 聚合、%s 次 100MiB 单链路，共 %s 轮，CA 放宽档位=%s",
                    args.random_seed, n, args.file_size_label, 2*n, args.iterations, args.ca_levels)

def _valid_get(record, size):
    return (record.get("success") and record.get("get_fct_status") == "ok"
            and type(record.get("get_fct_us")) is int and record["get_fct_us"] > 0
            and all(record.get(field) == size
                    for field in ("filesize", "get_fct_expected_bytes", "get_fct_received_bytes")))


def round_inputs(args, number, records):
    # The engine appends one final business result per case, including after retries.
    by_profile = {r["profile"]: r for r in records if r["round"] == number
                  and r["mode"] == "agg" and r["profile"] in BASELINE_PROFILES}
    values = {name: by_profile[name]["get_fct_us"] for name in BASELINE_PROFILES
              if name in by_profile and _valid_get(by_profile[name], args.file_bytes)}
    # Integer microseconds, round to nearest before applying the slack once.
    mean = (sum(values.values()) + len(values)//2) // len(values) if values else None
    previous = args.round_baselines.get(number - 1, {})
    count = previous.get("cumulative_count", 0) + len(values)
    total = previous.get("cumulative_fct_us", 0) + sum(values.values())
    online = (total + count//2) // count if count else None
    return dict(round=number, participants=",".join(values), participant_count=len(values),
                **{name+"_fct_us": values.get(name) for name in BASELINE_PROFILES},
                round_mean_us=mean, cumulative_fct_us=total, cumulative_count=count,
                ca_baseline_us=online, baseline_source=args.baseline_source,
                skipped_reason="" if online else "no_successful_control")


def resolve_case(root, args, case, records):
    if case.algorithm_position <= len(BASELINE_PROFILES):
        return case
    if case.round not in args.round_baselines:
        info = round_inputs(args, case.round, records)
        args.round_baselines[case.round] = info
        _write_csv(root / "ca_round_baselines.csv", list(args.round_baselines.values()))
        engine.LOG.info("第 %s/%s 轮，参与算法=%s，累计 %s 次，CA 基准=%s us",
                        case.round, args.iterations, info["participants"] or "无",
                        info["cumulative_count"], info["ca_baseline_us"])
        if not info["ca_baseline_us"]:
            engine.LOG.warning("本次实验尚无有效基准 GET，跳过 CA 档位及对应单链路")
    baseline = args.round_baselines[case.round]["ca_baseline_us"]
    if case.server_scheduler == CA:
        return replace(case, ca_baseline_us=baseline) if baseline else None
    if case.after_algorithm in args.ca_levels_by_label and not baseline:
        return None
    return case



def _transport_rows(attempt, endpoint, rows, receipts):
    matches = [cp for cp in receipts if cp.get("attempt_id") == attempt and cp.get("endpoint") == endpoint]
    if len(matches) != 1 or matches[0].get("status") != "OK":
        raise ValueError(endpoint + "_checkpoint_invalid")
    cp = matches[0]
    data = sorted((r for r in rows if r.get("endpoint") == endpoint
                   and r.get("conn_uid") == cp["conn_uid"] and r.get("writer_prefix") == cp["writer_prefix"]
                   and r.get("sample_seq", 0) <= cp["transport_seq"]), key=lambda r: r["sample_seq"])
    if (not data or len(data) != cp["transport_seq"]
            or any(r["sample_seq"] != n or not r.get("checksum_valid") or r.get("file_incomplete")
                   or r.get("attempt_id") not in ("", None, attempt) or r.get("observer_valid") is False
                   for n, r in enumerate(data, 1))
            or data[-1].get("sample_kind") != "end" or data[-1].get("attempt_id") != attempt):
        raise ValueError(endpoint + "_transport_incomplete")
    return data


def _interfaces(board):
    mapping = {}
    for row in board:
        for path in row["paths"]:
            pid, name = path["path_id"], path.get("interface_name")
            if not name:
                continue  # A later binding can resolve the initial path.
            if name not in INTERFACES or mapping.setdefault(pid, name) != name:
                raise ValueError("ambiguous_path_mapping")
    if set(mapping.values()) != set(INTERFACES):
        raise ValueError("incomplete_path_mapping")
    return mapping


def _wire_totals(server, mapping):
    # mapping_generation can advance just because the address was filled in.
    # Only a closed path or the final checkpoint seals a counter lifetime.
    totals = Counter()
    last = {}
    for snapshot in server:
        seen = set()
        for path in snapshot["paths"]:
            pid, value = path["path_id"], path.get("wire_sent_bytes")
            if pid in seen or pid not in mapping or type(value) is not int or value < 0:
                raise ValueError("unmapped_or_invalid_wire_counter")
            seen.add(pid)
            previous = last.get(pid)
            if previous:
                if previous.get("path_state") == 4 and path.get("path_state") != 4:
                    if path.get("mapping_generation") == previous.get("mapping_generation"):
                        raise ValueError("unverified_counter_restart")
                    totals[mapping[pid]] += previous["wire_sent_bytes"]
                elif value < previous["wire_sent_bytes"]:
                    raise ValueError("wire_counter_reset_without_end")
            last[pid] = path
        for pid in set(last) - seen:
            if last[pid].get("path_state") != 4:
                raise ValueError("path_disappeared_without_end")
            totals[mapping[pid]] += last.pop(pid)["wire_sent_bytes"]
    for pid, path in last.items():
        totals[mapping[pid]] += path["wire_sent_bytes"]
    if any(name not in totals for name in INTERFACES):
        raise ValueError("missing_wire_counter")
    return [totals[name] for name in INTERFACES]


def _check_ca(meta, server, result):
    expected = dict(scheduler_name=CA, warmup_config_us=meta["warmup_ms"] * 1000,
                    ca_slack_pct=meta["ca_slack_pct"], ca_alpha_pct=meta["ca_alpha_pct"],
                    ca_cheap_price=meta["ca_cheap_price"], ca_high_price=meta["ca_expensive_price"],
                    ca_ref_us=reference_us(meta["ca_baseline_us"], meta["ca_slack_pct"]))
    samples = [r for r in server if r.get("ca_reason") != "no_get"]
    if not samples:
        result.update(ca_validation="NO_FEEDBACK", invalid_reason="ca_get_not_initialized")
        return
    mismatch = sorted({key for row in samples for key, value in expected.items() if row.get(key) != value})
    last = samples[-1]
    for k in ("ca_mode", "ca_reason", "ca_entries", "ca_waits", "ca_cheap_picks", "ca_high_picks",
              "ca_elapsed_us", "ca_body_bytes", "ca_conn_cost", "ca_cheap_id", "ca_expensive_id",
              "ca_ref_us", "ca_slack_pct", "warmup_config_us"):
        result[k] = last.get(k)
    if mismatch:
        result.update(ca_validation="CONFIG_ERROR", invalid_reason="ca_configuration_mismatch",
                      configuration_error="CA 实际配置与计划不符，停止测试：" + ", ".join(mismatch))
        return
    progress = [(r.get("ca_elapsed_us"), r.get("ca_body_bytes")) for r in samples]
    if (any(type(t) is not int or type(b) is not int or t < 0 or not 0 <= b <= meta["file_bytes"]
            for t, b in progress)
            or any(t2 < t1 or b2 < b1 for (t1, b1), (t2, b2) in zip(progress, progress[1:]))):
        result.update(ca_validation="INVALID_FEEDBACK", invalid_reason="invalid_ca_progress")
    elif not any(t2 > t1 and b2 > b1 and t1 > 0 for (t1, b1), (t2, b2) in zip(progress, progress[1:])):
        reason = "NO_FEEDBACK" if not any(t and b for t, b in progress) else "INSUFFICIENT_FEEDBACK"
        result.update(ca_validation=reason, invalid_reason=reason.lower())
    else:
        result["ca_validation"] = "OK"  # Zero entries is a valid outcome.


def audit_transport(attempt, meta, rows, receipts):
    """Evaluate just this attempt using P0's checksum-verified checkpoint segments."""
    result = {"ca_validation": "UNVERIFIED" if meta["scheduler"] == CA else "NOT_APPLICABLE"}
    try:
        server = _transport_rows(attempt, "server", rows, receipts)
        if meta["scheduler"] == CA:
            _check_ca(meta, server, result)
        elif server[-1].get("scheduler_name") != meta["server_scheduler"]:
            raise ValueError("unexpected_control_scheduler")
        board = _transport_rows(attempt, "board", rows, receipts)
        mapping = _interfaces(board)
        if result["ca_validation"] == "OK" and any(
                (mapping.get(r.get("ca_cheap_id")), mapping.get(r.get("ca_expensive_id"))) != INTERFACES
                for r in server if r.get("ca_elapsed_us") and r.get("ca_reason") != "no_get"):
            result.update(ca_validation="INVALID_MAPPING", invalid_reason="ca_path_mismatch")
        result["wire_5g1_bytes"], result["wire_5g2_bytes"] = _wire_totals(server, mapping)
        result["server_transport_seq"] = server[-1]["sample_seq"]
    except (ValueError, KeyError, TypeError) as exc:
        if result["ca_validation"] == "OK":
            result["ca_validation"] = "INCOMPLETE_OBSERVATION"
        result.setdefault("invalid_reason", str(exc))
    return result


def _case_row(args, session, case, record, started):
    status = comparison._status(case, record, started)
    r = record or {}
    obs = r.get("observation") or {}
    audit = obs.get("transport_audit") or {}
    row = dict(experiment_id=session, round=case.round, case_id=case.case_id, profile=case.profile,
               algorithm_position=case.algorithm_position, attempt_id=r.get("attempt_id"),
               attempt=r.get("attempt"), status=status, success=bool(r.get("success")),
               file_bytes=case.file_bytes, get_fct_status=r.get("get_fct_status"),
               get_fct_us=r.get("get_fct_us"), warmup_ms=case.warmup_ms,
               planned_slack_pct=case.ca_slack_pct, ca_baseline_us=case.ca_baseline_us,
               baseline_source=args.baseline_source, p0_status=obs.get("status"),
               cheap_price=args.ca_settings["ca_cheap_price"], high_price=args.ca_settings["ca_expensive_price"],
               **audit)
    fct = row["get_fct_us"]
    good = bool(_valid_get(r, case.file_bytes))
    info = args.round_baselines.get(case.round, {})
    row.update(fct_valid=good, baseline_participants=info.get("participants"),
               cumulative_count=info.get("cumulative_count"), cumulative_fct_us=info.get("cumulative_fct_us"))
    if case.scheduler == CA:
        baseline = r.get("ca_baseline_us") or info.get("ca_baseline_us")
        ref = reference_us(baseline, case.ca_slack_pct) if baseline else None
        row.update(ca_baseline_us=baseline, planned_ref_us=ref,
                   within_reference=bool(good and ref and fct <= ref))
    reason = audit.get("invalid_reason")
    if case.scheduler == CA and info.get("skipped_reason"):
        reason = info["skipped_reason"]
    if status != "SUCCESS":
        reason = reason or status
    elif not good:
        reason = reason or "invalid_file_or_fct"
    elif obs.get("status") != "OK":
        reason = reason or "p0_invalid"
    elif case.scheduler == CA and audit.get("ca_validation") != "OK":
        reason = reason or "missing_ca_validation"
    if all(type(row.get(k)) is int and row[k] >= 0 for k in ("wire_5g1_bytes", "wire_5g2_bytes")):
        row["cost"] = (row["wire_5g1_bytes"] * row["cheap_price"]
                       + row["wire_5g2_bytes"] * row["high_price"]) / MIB
        if row["cost"] <= 0:
            reason = reason or "invalid_wire_cost"
        if isinstance(row.get("ca_conn_cost"), (int, float)):
            row["ca_cost_delta"] = round(row["cost"] - row["ca_conn_cost"], 6)
    else:
        reason = reason or "missing_wire_counters"
    row.update(valid=not reason, invalid_reason=reason or "")
    return row



def _paired_stats(by_label, profiles, rounds, prefix):
    def values(label, key):
        return [by_label[label][n][key] for n in rounds]

    def mean_profile(label, key):
        return statistics.mean(values(label, key)) if rounds else None

    # A round with one successful control has the same weight as a round with three.
    result = {}
    for label, pct in profiles.items():
        fct, base_fct = mean_profile(label, "get_fct_us"), mean_profile(prefix, "get_fct_us")
        cost, base_cost = mean_profile(label, "cost"), mean_profile(prefix, "cost")
        fcts = sorted(values(label, "get_fct_us"))
        result[label] = dict(
            common_rounds=len(rounds), common_round_ids=",".join(map(str, sorted(rounds))),
            mean_get_fct_us=fct, control_mean_get_fct_us=base_fct,
            p95_get_fct_us=fcts[math.ceil(.95*len(fcts))-1] if rounds else None,
            fct_increase_pct=100 * (fct / base_fct - 1) if rounds else None,
            fct_within_slack=fct * 100 <= base_fct * (100+pct) if rounds else None,
            mean_cost=cost, control_mean_cost=base_cost,
            cost_saving_pct=100 * (1 - cost / base_cost) if rounds else None)
    return result


def _summary(args, session, cases):
    by_label = {label: {} for label in [*BASELINE_PROFILES, *args.ca_levels_by_label, "round_mean"]}
    for r in cases:
        if r["profile"] in by_label:
            by_label[r["profile"]][r["round"]] = r
    for n, info in args.round_baselines.items():
        group = [by_label[name][n] for name in BASELINE_PROFILES if info[name+"_fct_us"] is not None]
        if group and all(r["valid"] for r in group):
            by_label["round_mean"][n] = dict(valid=True, get_fct_us=statistics.mean(r["get_fct_us"] for r in group),
                                              cost=statistics.mean(r["cost"] for r in group))
    common = {n for n in range(1, args.iterations+1)
              if all(by_label[label][n]["valid"] for label in args.ca_levels_by_label)}
    stats = {}
    for control in ("round_mean", CONTROL):
        paired = common & {n for n, r in by_label[control].items() if r["valid"]}
        stats[control] = _paired_stats(by_label, args.ca_levels_by_label, paired, control)
        for r in cases:
            r[control+"_common_round"] = r["round"] in paired
    for label, pct in args.ca_levels_by_label.items():
        group = by_label[label]
        planned = len(group)
        started = [r for r in group.values() if r["status"] != "NOT_RUN"]
        completed = sum(r["within_reference"] for r in started)
        rate = 100 * completed / len(started) if started else None
        reasons = Counter(r["invalid_reason"] for r in started if not r["valid"])
        yield dict(experiment_id=session, profile=label, ca_slack_pct=pct,
                   baseline_source=args.baseline_source, planned=planned, started=len(started),
                   not_run=planned-len(started), skipped_no_baseline=sum(
                       r["invalid_reason"] == "no_successful_control" for r in group.values()),
                   failed=sum(not r["success"] for r in started),
                   valid_rounds=sum(r["valid"] for r in started),
                   invalid_reasons=json.dumps(reasons, ensure_ascii=False, sort_keys=True),
                   no_feedback=sum(r.get("ca_validation") == "NO_FEEDBACK" for r in started),
                   zero_entries=sum(r.get("ca_entries") == 0 and r["valid"] for r in started),
                   within_reference_count=completed, within_reference_pct=rate,
                   reaches_95pct=rate >= 95 if started else None,
                   **{control+"_"+field: value for control, table in stats.items()
                      for field, value in table[label].items()})


def _write_csv(path, rows):
    fields = list(dict.fromkeys(key for row in rows for key in row))
    tmp = path.with_suffix(".csv.tmp")
    with tmp.open("w", encoding="utf-8-sig", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)
    tmp.replace(path)


def write_cost_tables(root, session, args, plan, records, started_cases):
    # The engine has already selected the final attempt of each case.
    by_id = {record["case_id"]: record for record in records}
    rows = [_case_row(args, session, c, by_id.get(c.case_id), started_cases)
            for c in plan if c.mode == "agg"]
    summary = list(_summary(args, session, rows))
    _write_csv(Path(root) / "ca_cost_cases.csv", rows)
    _write_csv(Path(root) / "ca_cost_summary.csv", summary)


def write_experiment_results(root, session, args, plan, records, started_cases):
    write_cost_tables(root, session, args, plan, records, started_cases)
    comparison.write_experiment_results(root, session, args, plan, records, started_cases)


engine.parse_gx_args = parse_args
engine.build_test_plan = build_test_plan
engine.write_experiment_plan = write_experiment_plan
engine.write_experiment_results = write_experiment_results


def main(argv=None):
    return engine.gx_main(argv)


if __name__ == "__main__":
    sys.exit(main())
