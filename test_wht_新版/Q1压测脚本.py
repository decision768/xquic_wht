#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Q1 多档队列上限和对照组：每次聚合500MiB，随后两条单链路各传100MiB。

默认测试 Q1 5、10、20 ms 及 Adaptive 900 ms、ECF。Adaptive 系列发送端均预热 900 ms。
每次聚合之后固定插入 rmnet_data0、usb0 各一次 original_minrtt 单链路测速。
默认每轮5次聚合、10次单链路。先填写脚本顶部的 RUN_HOURS，再直接运行。
从 SSH 预检开始计时，持续生成测试轮次，到期中止当前测试并开始清理。
每轮重新打乱聚合顺序，相邻轮次排列不重复；随机种子和完整顺序写入实验计划。

检查首轮计划：python Q1压测脚本.py --dry-run
实际测试：python Q1压测脚本.py
复现顺序：追加 --random-seed 123

沿用现有500MiB/100MiB源文件、GET FCT、P0观测及清理流程，每连接一份完整文件。
GET数据发送端为服务端；聚合接收端沿用adaptive，单链路两端均用original_minrtt。
本脚本与同目录配套模块一起使用，源文件不会自动生成或裁剪。
源文件默认/upload/1-500MiB及/upload/1-100MiB，大小分别为524288000、104857600字节。
algorithm_summary.csv 按配置汇总；aggregate_single_link_comparison.csv 保存每次的参数核验和补包统计。
"""
from __future__ import annotations

from collections import Counter, defaultdict
from dataclasses import dataclass
import csv
import importlib.util
import inspect
import json
import logging
import math
import os
from pathlib import Path
import random
import re
import secrets
import sys
from threading import TIMEOUT_MAX
from typing import Optional


# 用户配置区。
RUN_HOURS = None  # 必填，单位为小时，例如 2.5。
Q1_QUEUE_MS_LIST = [5, 10, 20]
INCLUDE_ADAPTIVE = True
INCLUDE_ECF = True
DEFAULT_RANDOM_SEED = None  # None每次随机；整数种子可复现相同轮数的计划。
DEFAULT_OUTPUT_ROOT = str(Path(__file__).resolve().parent / "log_Q1压测")
ADAPTIVE_WARMUP_MS = 900
MAX_Q1_US = (1 << 32) - 1
FILE_BYTES = 500 * 1024 * 1024
SINGLE_LINK_FILE_BYTES = 100 * 1024 * 1024
REQUIRED_RUNTIME_FILES = (
    "压测_500MB_GET_FCT.py", "压测_100MB_FCT.py", "adaptive_arrival_benchmark.py",
    "adaptive_warmup_observability.py", "new_roadtest_observability_fct.py", "benchmark_telemetry.py",
)
DESCRIPTION = (
    "聚合500MiB算法对比：每轮随机测试配置的Q1档位及开启的Adaptive和ECF对照。"
    "每次聚合后，rmnet_data0和usb0各用original_minrtt下载100MiB。"
    "默认每轮15次传输。在脚本中填写RUN_HOURS，--random-seed可复现随机顺序。"
)


def _load_base():
    directory = Path(__file__).resolve().parent
    missing = [name for name in REQUIRED_RUNTIME_FILES if not (directory / name).is_file()]
    if missing:
        raise SystemExit("聚合算法对比缺少配套文件，尚未连接设备：\n"
                         + "\n".join(str(directory / name) for name in missing)
                         + "\n请从 test_wht_新版 目录复制配套脚本和辅助模块。")
    name = "xquic_q1_benchmark_base"
    spec = importlib.util.spec_from_file_location(name, directory / "压测_500MB_GET_FCT.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


base = _load_base()
engine = base.engine  # Private engine; existing entries keep their configuration.
_write_engine_results = engine.write_experiment_results
_configure_engine_console_logging = engine.configure_console_logging

_ROUND_HEADING = re.compile(r"第 \d+(?:/\d+)? 轮")
_HEADING_ALGORITHM = re.compile(r"( 算法=)([a-zA-Z0-9_.-]+)(?= =+)")
_RESULT_RATE = re.compile(r"(?<!\S)(mbps=)(\d+(?:\.\d+)?)(?=\s|$)")


class _ComparisonConsoleFormatter(logging.Formatter):
    def __init__(self, plain_formatter):
        super().__init__()
        self.plain_formatter = plain_formatter

    def format(self, record):
        line = self.plain_formatter.format(record)
        if record.message.startswith("=========="):
            line = _HEADING_ALGORITHM.sub(r"\1" + "\033[1;93m" + r"\2" + "\033[0m", line)
            return _ROUND_HEADING.sub("\033[1;96m" + r"\g<0>" + "\033[0m", line)
        if record.message.startswith("测试成功:"):
            return _RESULT_RATE.sub(r"\1" + "\033[1;92m" + r"\2" + "\033[0m", line)
        return line


def _enable_console_colors(stream):
    if not stream.isatty() or "NO_COLOR" in os.environ or os.environ.get("TERM") == "dumb":
        return False
    if sys.platform != "win32":
        return True

    import ctypes
    from ctypes import wintypes
    import msvcrt

    vt_processing = 0x0004
    try:
        handle = wintypes.HANDLE(msvcrt.get_osfhandle(stream.fileno()))
        mode = wintypes.DWORD()
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        if not kernel.GetConsoleMode(handle, ctypes.byref(mode)):
            return False
        return bool(mode.value & vt_processing or kernel.SetConsoleMode(handle, mode.value | vt_processing))
    except (OSError, ValueError):
        return False


def _configure_console_logging():
    _configure_engine_console_logging()
    handler = engine.LOG.handlers[-1]
    if _enable_console_colors(handler.stream):
        handler.setFormatter(_ComparisonConsoleFormatter(handler.formatter))


@dataclass(frozen=True)
class ComparisonTestCase(engine.TestCase):
    adaptive_warmup_seconds: Optional[str] = None
    warmup_ms: int = 0
    sweep_round: int = 1
    algorithm_position: int = 1
    measurement_type: str = "aggregate"
    after_algorithm: str = ""
    q1_queue_us: int = 0


def _add_arguments(parser):
    parser.add_argument("--q1-ms", help="逗号分隔的Q1队列上限（整数毫秒），覆盖脚本顶部列表")
    parser.add_argument("--random-seed", type=int, default=DEFAULT_RANDOM_SEED,
                        help="相同轮数与种子可复现顺序；默认自动随机，并保存到experiment_config.json")
    # Replace generic before/after and 1GiB wording inherited from the shared parser.
    for option, help_text in {
        "--rounds": "此入口按 RUN_HOURS 运行，指定轮数会报错",
        "--single-link-remote-path": "单链路100MiB源文件URL，默认%(default)s；聚合使用--remote-path的500MiB文件",
        "--order": "本入口固定agg,rmnet,usb：每次聚合后测两条单链路",
        "--execution-mode": "本入口固定round-robin，每轮随机测试所有聚合配置",
        "--sequence": "本入口固定fixed，由专用计划生成器随机打乱各轮聚合顺序",
    }.items():
        parser._option_string_actions[option].help = help_text


def _q1_queue_values(args):
    if args.adaptive_q1_us is not None:
        if args.q1_ms is not None:
            raise SystemExit("--q1-ms 和 --adaptive-q1-us 不能同时指定")
        value = args.adaptive_q1_us
        if not 1 <= value <= MAX_Q1_US:
            raise SystemExit(f"--adaptive-q1-us={value} 超出有效范围 1–{MAX_Q1_US} μs")
        return [value]
    values = Q1_QUEUE_MS_LIST if args.q1_ms is None else args.q1_ms.split(",")
    if not isinstance(values, (list, tuple)) or not values:
        raise SystemExit("Q1 档位至少需要一个正整数毫秒值")
    horizons = []
    for value in values:
        if isinstance(value, str) and re.fullmatch(r"[0-9]+", value.strip()):
            try:
                milliseconds = int(value)
            except ValueError:
                raise SystemExit(f"Q1 毫秒值 {value!r} 过大") from None
        elif type(value) is int:
            milliseconds = value
        else:
            raise SystemExit(f"无效 Q1 毫秒值 {value!r}，需要正整数")
        if not 1 <= milliseconds <= MAX_Q1_US // 1000:
            raise SystemExit(f"Q1 毫秒值 {value!r} 超出有效范围 1–{MAX_Q1_US // 1000} ms")
        horizon = milliseconds * 1000
        if horizon in horizons:
            raise SystemExit(f"重复的 Q1 毫秒值 {value!r}")
        horizons.append(horizon)
    return horizons


def parse_args(argv=None):
    required = {"iteration_options", "configure_parser"}
    if not required.issubset(inspect.signature(base._parse_base_args).parameters):
        raise SystemExit(f"共用引擎版本不匹配：{engine.__file__}；请同步更新同目录配套脚本")
    base._apply_defaults()
    q1 = engine.arrival_benchmark.Q1_SCHEDULER
    schedulers = (("adaptive",) if INCLUDE_ADAPTIVE else ()) + (q1,) + (("ecf",) if INCLUDE_ECF else ())
    engine.DEFAULT_SCHEDULERS = schedulers
    engine.DEFAULT_ITERATIONS = 1  # 先生成一轮用于预检。
    engine.DEFAULT_RETRIES = 0
    engine.DEFAULT_OUTPUT_ROOT = DEFAULT_OUTPUT_ROOT
    engine.DEFAULT_MODE_ORDER = "agg,rmnet,usb"
    engine.DEFAULT_EXECUTION_MODE = "round-robin"
    engine.DEFAULT_SEQUENCE = "fixed"
    engine.DEFAULT_ALGORITHM_COOLDOWN_S = 0.0
    args = base._parse_base_args(
        argv, get_only=True, description=DESCRIPTION,
        iteration_options=("--rounds", "-m", "--iterations"), configure_parser=_add_arguments,
        remote_path_help="聚合500MiB源文件，默认/upload/1-500MiB；须为524288000字节",
        single_link_remote_path=base.DEFAULT_SINGLE_LINK_REMOTE_PATH,
    )
    if args.iterations_explicit:
        raise SystemExit("Q1压测脚本按 RUN_HOURS 运行，请移除 --rounds、-m 或 --iterations")
    if type(RUN_HOURS) not in (int, float) or not 0 < RUN_HOURS <= TIMEOUT_MAX / 3600:
        raise SystemExit("请在 Q1压测脚本.py 顶部将 RUN_HOURS 设为有效的正数（小时），例如 2.5")
    if args.scheduler is not None or set(args.schedulers) != set(schedulers):
        raise SystemExit("请在脚本顶部选择对照组，用 --q1-ms 或 --adaptive-q1-us 选择 Q1 档位")
    if args.warmup_cycles or args.adaptive_warmup_seconds is not None:
        raise SystemExit("Adaptive 系列按脚本预热配置运行，请保持 --warmup-cycles 0")
    if args.execution_mode != "round-robin" or args.sequence != "fixed":
        raise SystemExit("请保留 execution-mode=round-robin、sequence=fixed")
    if args.order != ["agg", "rmnet", "usb"]:
        raise SystemExit("本入口固定每次聚合后插测rmnet_data0、usb0；--order须为agg,rmnet,usb")
    if args.get_repeat != 1:
        raise SystemExit("Q1 多档对比要求每连接下载一份文件，请保持 --repeat 1")
    configs = []
    if INCLUDE_ADAPTIVE:
        configs.append((f"adaptive-{ADAPTIVE_WARMUP_MS}ms", "adaptive", ADAPTIVE_WARMUP_MS, 0))
    for value in _q1_queue_values(args):
        suffix = f"{value // 1000}ms" if value % 1000 == 0 else f"{value}us"
        configs.append((f"{q1}-{suffix}", q1, ADAPTIVE_WARMUP_MS, value))
    if INCLUDE_ECF:
        configs.append(("ecf", "ecf", None, 0))
    args.aggregate_configurations = tuple(configs)
    args._q1_parameter_sweep = True
    args.run_time_seconds = RUN_HOURS * 3600
    args.run_until_deadline = True
    args.sweep_rounds = args.iterations
    args.show_sweep_round_progress = True
    if args.random_seed is None:
        args.random_seed = secrets.randbits(64)
    args.get_file_bytes_by_mode = {"agg": FILE_BYTES, "rmnet": SINGLE_LINK_FILE_BYTES,
                                   "usb": SINGLE_LINK_FILE_BYTES}
    args.benchmark_profile = "GET_500MiB_q1_queue_sweep_with_100MiB_single_links"
    return args


def _comparison_rounds(args):
    rng = random.Random(args.random_seed)
    previous_order = None
    number = 0
    while True:
        number += 1
        plan = []
        order = list(args.aggregate_configurations)
        rng.shuffle(order)
        while len(order) > 1 and order == previous_order:
            rng.shuffle(order)
        previous_order = order
        args.round_algorithm_orders.append([item[0] for item in order])
        for position, (label, scheduler, milliseconds, queue_us) in enumerate(order, 1):
            block = f"measured_r{number:04d}_p{position:02d}_{label}"
            after = f"after_{label}"
            common = dict(phase="measured", round=number, sweep_round=number,
                          algorithm_position=position, cc=args.cc or engine.DEFAULT_CC,
                          direction="get", client_cc=args.cc or engine.DEFAULT_CC,
                          server_cc="unchanged")
            plan.append(ComparisonTestCase(
                **common, case_id=f"{block}_get_agg", block_id=block, profile=label, mode="agg",
                scheduler=scheduler, client_scheduler="adaptive", server_scheduler=scheduler,
                scheduler_label=label, remote_path=args.remote_path, file_bytes=FILE_BYTES,
                q1_queue_us=queue_us,
                adaptive_arrival_mode=engine.arrival_benchmark.server_mode(args, scheduler),
                baseline_after=after, warmup_ms=milliseconds or 0,
                adaptive_warmup_seconds=f"{milliseconds / 1000:.6f}" if milliseconds is not None else None,
            ))
            for mode in ("rmnet", "usb"):
                plan.append(ComparisonTestCase(
                    **common, case_id=f"{block}_single_get_{mode}", block_id=f"{block}_single",
                    profile=engine.SINGLE_LINK_PROFILE, mode=mode, scheduler=engine.SINGLE_LINK_SCHEDULER,
                    client_scheduler=engine.SINGLE_LINK_SCHEDULER,
                    server_scheduler=engine.SINGLE_LINK_SCHEDULER,
                    scheduler_label=engine.SINGLE_LINK_SCHEDULER, baseline_position=after,
                    remote_path=args.single_link_remote_path, file_bytes=SINGLE_LINK_FILE_BYTES,
                    measurement_type="single_link", after_algorithm=label,
                ))
        yield plan


def build_test_plan(args):
    args.round_algorithm_orders = []
    args._extra_rounds = _comparison_rounds(args)
    return next(args._extra_rounds)


def write_experiment_plan(root, session, args, plan):
    base.write_experiment_plan(root, session, args, plan)
    path = Path(root) / "experiment_config.json"
    config = json.loads(path.read_text(encoding="utf-8"))
    aggregate_count = sum(case.mode == "agg" for case in plan)
    config.update(
        script_entrypoint=Path(__file__).name, rounds=args.iterations,
        run_hours=RUN_HOURS, round_limit=None,
        random_seed=args.random_seed, round_algorithm_orders=args.round_algorithm_orders,
        algorithm_configurations=[dict(label=label, scheduler=name, warmup_ms=warmup, q1_queue_us=queue_us,
                                       adaptive_arrival_mode=engine.arrival_benchmark.server_mode(args, name))
                                  for label, name, warmup, queue_us in args.aggregate_configurations],
        transfers_per_round=3 * len(args.aggregate_configurations),
        body_bytes_per_round=len(args.aggregate_configurations) * (FILE_BYTES + 2 * SINGLE_LINK_FILE_BYTES),
        execution_order="shuffle_configurations_each_round_then_aggregate_rmnet_usb",
        randomization_policy="no_identical_adjacent_round_orders",
        single_link_scope="rmnet_then_usb_after_every_aggregate_including_last",
        single_link_order=["rmnet", "usb"], single_link_every_aggregate_cases=1,
        single_link_comparison_statistic="paired_after_only_sum_of_two_single_link_rates",
        scheduler_scope="GET sender uses comparison configuration; aggregate receiver=adaptive; single-link both=original_minrtt",
        aggregation_comparison="per_aggregate_rate_divided_by_its_own_two_following_single_link_rates",
        adaptive_warmup=dict(mode="per_case", values_ms=[ADAPTIVE_WARMUP_MS], source="test_plan.csv"),
        planned_transfers=len(plan), planned_aggregate_transfers=aggregate_count,
        planned_single_link_transfers=len(plan) - aggregate_count,
    )
    config["adaptive_arrival"].pop("q1_queue_us", None)
    config["adaptive_arrival"]["mode"] = "off"
    path.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding="utf-8")
    engine.LOG.info("随机种子=%s；按时限 %.6g 小时运行，已生成 %s 轮计划",
                    args.random_seed, RUN_HOURS, args.iterations)


def _status(case, record, started_cases):
    if record:
        return "SUCCESS" if record["success"] else "FAILED"
    return "ABORTED" if case.case_id in started_cases else "NOT_RUN"


def _valid_rate(record):
    if not record or not record.get("success") or record.get("get_fct_status") != "ok":
        return None
    if not record.get("performance_eligible", True):
        return None
    if record.get("observation", {}).get("status", "DISABLED") not in ("OK", "DISABLED"):
        return None
    rate = record.get("get_fct_mbps")
    return rate if isinstance(rate, (int, float)) and math.isfinite(rate) and rate > 0 else None


_PICK_BYTE_FIELDS = tuple(f"{reason}_selected_bytes" for reason in (
    "warmup", "primary", "probe", "cwnd_fallback", "reinject_fallback", "best_fallback", "single", "original"))
_TOP_UP_FIELDS = ("q1_top_up_count", "q1_top_up_bytes", "q1_bypasses", "q1_selected_bytes",
                  "q1_best_fallback_selected_bytes", "q1_other_fallback_bytes", "q1_top_up_ratio_pct")


def _read_archive_json(path):
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
        return value if isinstance(value, dict) else {}
    except (OSError, ValueError):
        return {}


def _read_archive_events(path, marker, field, value):
    try:
        with path.open(encoding="utf-8") as stream:
            for line in stream:
                if marker in line:
                    row = json.loads(line)
                    if isinstance(row, dict) and row.get(field) == value:
                        yield row
    except (OSError, ValueError):
        engine.LOG.warning("无法完整读取 Q1 归档文件 %s", path)
        raise


def _server_transport_ends(root, attempts):
    """Link the observer's connection namespace through the completed task checkpoint."""
    if not attempts:
        return {}
    archive = root / "observability"
    manifest = _read_archive_json(archive / "manifest.json")
    expected, ends = defaultdict(list), defaultdict(list)
    segments = []
    for meta in manifest.get("files", {}).values():
        local = meta.get("local_path", "").replace("\\", "/")
        if meta.get("endpoint") != "server" or meta.get("incomplete") or not local.startswith("raw/server/"):
            continue
        path = (archive / local).resolve()
        if path.parent != (archive / "raw/server").resolve():
            continue
        if ".checkpoint." in path.name:
            checkpoint = _read_archive_json(path)
            if (checkpoint.get("attempt_id") in attempts and checkpoint.get("endpoint") == "server"
                    and checkpoint.get("task_complete") is True and checkpoint.get("observer_valid") is True):
                key = (checkpoint["attempt_id"], checkpoint.get("conn_uid"), checkpoint.get("transport_seq"))
                expected[path.name.split(".checkpoint.")[0]].append(key)
        elif ".transport." in path.name:
            segments.append(path)
    for path in segments:
        keys = expected.get(path.name.split(".transport.")[0], [])
        if len(keys) != 1:
            continue
        key = keys[0]
        try:
            matches = [row for row in _read_archive_events(path, '"end"', "sample_kind", "end")
                       if row.get("endpoint") == "server" and row.get("observer_valid") is True
                       and row.get("dropped_records") == 0 and row.get("overflow_count") == 0
                       and (row.get("attempt_id"), row.get("conn_uid"), row.get("sample_seq")) == key]
        except (OSError, ValueError):
            continue
        ends[key[0]].extend(matches)
    return {attempt: rows[0] for attempt, rows in ends.items() if len(rows) == 1}


def _top_up_statistics(summaries, transport):
    if len(summaries) != 1:
        return {"q1_top_up_status": "AMBIGUOUS" if summaries else "MISSING_SUMMARY"}
    summary = summaries[0]
    counters = {key: summary.get(key) for key in _TOP_UP_FIELDS[:3]}
    if (summary.get("mechanism_complete") is not True or summary.get("lifecycle_dropped") != 0
            or any(type(v) is not int or v < 0 for v in counters.values())):
        return {"q1_top_up_status": "INCOMPLETE_SUMMARY"}
    counts = [transport.get(key) for key in _PICK_BYTE_FIELDS]
    if (transport.get("selected_bytes_basis") != "scheduler_packet_size"
            or any(type(n) is not int or n < 0 for n in counts)):
        return {"q1_top_up_status": "MISSING_TRANSPORT", **counters}
    total = sum(counts)
    fallback = transport["best_fallback_selected_bytes"]
    other = fallback - counters["q1_top_up_bytes"]
    status = "COUNTER_MISMATCH" if other < 0 else "VERIFIED" if total else "ZERO_DENOMINATOR"
    return dict(q1_top_up_status=status, **counters, q1_selected_bytes=total,
                q1_best_fallback_selected_bytes=fallback, q1_other_fallback_bytes=other,
                q1_top_up_ratio_pct=counters["q1_top_up_bytes"] / total * 100 if status == "VERIFIED" else None)


def _q1_archive_results(root, plan, records):
    """Use the successful transfer ID to join arrival and sender observer archives."""
    arrival = root / "adaptive_arrival"
    manifest = _read_archive_json(arrival / "manifest.json")
    files = {meta.get("local_path"): meta for meta in manifest.get("files", {}).values()}
    bindings = defaultdict(list)
    for check in manifest.get("q1_config_checks", []):
        for connection in check.get("connections", []):
            for transfer in connection.get("transfer_ids", []):
                bindings[transfer].append((check, connection))
    results, verified = {}, {}
    for case in plan:
        if not case.q1_queue_us:
            continue
        record = records.get(case.case_id, {})
        attempt = record.get("attempt_id")
        status = "NOT_CHECKED"
        if record.get("success"):
            matches = bindings.get(attempt, [])
            status = "AMBIGUOUS" if len(matches) > 1 else "MISSING"
            if len(matches) == 1:
                check, conn = matches[0]
                if check.get("expected_queue_us") != case.q1_queue_us or check.get("status") == "conflict":
                    status = "CONFLICT"
                elif conn.get("status") == "verified" and conn.get("conn_uid"):
                    status = "VERIFIED" if len(conn["transfer_ids"]) == 1 else "AMBIGUOUS"
                    if status == "VERIFIED":
                        verified[case.case_id] = (attempt, check, str(conn["conn_uid"]))
                elif conn.get("status") == "conflict":
                    status = "CONFLICT"
        results[case.case_id] = dict(q1_config_status=status, q1_top_up_status="NOT_CHECKED")

    connection_counts = Counter(uid for _, _, uid in verified.values())
    transports = _server_transport_ends(root, {attempt for attempt, _, _ in verified.values()})
    for case_id, (attempt, check, uid) in verified.items():
        result = results[case_id]
        result["q1_conn_uid"] = uid
        if connection_counts[uid] > 1:
            result.update(q1_config_status="AMBIGUOUS", q1_top_up_status="AMBIGUOUS")
            continue
        summaries = []
        try:
            for name in check.get("files", []):
                if (name != Path(name).name or ".transport." not in name or name not in files
                        or files[name].get("incomplete")):
                    continue
                member = (arrival / name).resolve()
                if member.parent != arrival.resolve():
                    continue
                summaries.extend(row for row in _read_archive_events(member, '"summary"', "event", "summary")
                                 if str(row.get("conn_uid")) == uid)
        except (OSError, ValueError):
            result["q1_top_up_status"] = "INCOMPLETE_SUMMARY"
            continue
        result.update(_top_up_statistics(summaries, transports.get(attempt, {})))
    return results


def _add_q1_profile_statistics(path, plan, q1_results):
    by_profile = defaultdict(list)
    for case in plan:
        if case.q1_queue_us:
            by_profile[case.profile].append(q1_results[case.case_id])
    with path.open(encoding="utf-8-sig", newline="") as handle:
        reader = csv.DictReader(handle)
        fields = list(reader.fieldnames)
        rows = list(reader)
    extra_fields = ["q1_queue_us", "q1_config_verified", "q1_top_up_valid_connections", "q1_top_up_count",
                    "q1_top_up_bytes", "q1_selected_bytes", "q1_other_fallback_bytes", "q1_top_up_ratio_pct",
                    "q1_bypassed_connections", "q1_top_up_ratio_no_bypass_pct", "q1_top_up_ratio_with_bypass_pct"]
    by_queue = {case.profile: case.q1_queue_us for case in plan}

    def ratio(items):
        total = sum(item["q1_selected_bytes"] for item in items)
        return sum(item["q1_top_up_bytes"] for item in items) / total * 100 if total else None

    for row in rows:
        profile = row["profile"]
        results = by_profile.get(profile, [])
        row["q1_queue_us"] = by_queue[profile]
        if not results:
            continue
        valid = [r for r in results if r["q1_top_up_status"] == "VERIFIED"]
        with_bypass = [r for r in valid if r["q1_bypasses"]]
        without_bypass = [r for r in valid if not r["q1_bypasses"]]
        row.update(q1_config_verified=sum(r["q1_config_status"] == "VERIFIED" for r in results),
                   q1_top_up_valid_connections=len(valid), q1_top_up_ratio_pct=ratio(valid),
                   q1_bypassed_connections=len(with_bypass),
                   q1_top_up_ratio_no_bypass_pct=ratio(without_bypass),
                   q1_top_up_ratio_with_bypass_pct=ratio(with_bypass))
        if valid:
            for key in ("q1_top_up_count", "q1_top_up_bytes", "q1_selected_bytes", "q1_other_fallback_bytes"):
                row[key] = sum(r[key] for r in valid)
    temporary = path.with_suffix(".tmp")
    with temporary.open("w", encoding="utf-8-sig", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=[*fields, *extra_fields])
        writer.writeheader()
        writer.writerows(rows)
    temporary.replace(path)


def write_experiment_results(root, session, args, plan, records, started_cases):
    root = Path(root)
    q1_results = _q1_archive_results(root, plan, {record["case_id"]: record for record in records})
    records = [dict(record, performance_eligible=False)
               if record["success"] and record["case_id"] in q1_results
               and q1_results[record["case_id"]]["q1_config_status"] != "VERIFIED" else record
               for record in records]
    _write_engine_results(root, session, args, plan, records, started_cases)
    _add_q1_profile_statistics(root / "algorithm_summary.csv", plan, q1_results)
    by_id = {record["case_id"]: record for record in records}
    fields = ["experiment_id", "round", "algorithm_position", "scheduler_label", "warmup_ms",
              "q1_queue_us", "q1_config_status", "q1_conn_uid", "q1_top_up_status", *_TOP_UP_FIELDS,
              "aggregate_case_id", "rmnet_case_id", "usb_case_id", "baseline_position",
              "aggregate_status", "rmnet_status", "usb_status", "aggregate_mbps", "rmnet_mbps",
              "usb_mbps", "single_link_sum_mbps", "aggregation_ratio_pct", "comparison_status"]
    with (Path(root) / "aggregate_single_link_comparison.csv").open("w", encoding="utf-8-sig", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=fields)
        writer.writeheader()
        for index in range(0, len(plan), 3):
            aggregate, rmnet, usb = plan[index:index+3]
            cases = (aggregate, rmnet, usb)
            rates = [_valid_rate(by_id.get(case.case_id)) for case in cases]
            complete = all(rate is not None for rate in rates)
            writer.writerow(dict(
                experiment_id=session, round=aggregate.round, algorithm_position=aggregate.algorithm_position,
                scheduler_label=aggregate.scheduler_label, warmup_ms=aggregate.warmup_ms,
                q1_queue_us=aggregate.q1_queue_us,
                **q1_results.get(aggregate.case_id, dict(q1_config_status="NOT_APPLICABLE",
                                                       q1_top_up_status="NOT_APPLICABLE")),
                aggregate_case_id=aggregate.case_id, rmnet_case_id=rmnet.case_id, usb_case_id=usb.case_id,
                baseline_position=rmnet.baseline_position,
                **{name+"_status": _status(case, by_id.get(case.case_id), started_cases)
                   for name, case in zip(("aggregate", "rmnet", "usb"), cases)},
                aggregate_mbps=rates[0], rmnet_mbps=rates[1], usb_mbps=rates[2],
                single_link_sum_mbps=rates[1]+rates[2] if complete else None,
                aggregation_ratio_pct=rates[0]/(rates[1]+rates[2])*100 if complete else None,
                comparison_status="OK" if complete else "INCOMPLETE",
            ))


def _skip_before_after_summary(*args, **kwargs):
    """This entry pairs each aggregate with its following baselines, without before baselines."""


engine.TestCase = ComparisonTestCase
engine.configure_console_logging = _configure_console_logging
engine.parse_gx_args = parse_args
engine.build_test_plan = build_test_plan
engine.write_experiment_plan = write_experiment_plan
engine.write_experiment_results = write_experiment_results
engine.write_aggregation_summary = _skip_before_after_summary


def main(argv=None):
    return engine.gx_main(argv)


if __name__ == "__main__":
    sys.exit(main())
