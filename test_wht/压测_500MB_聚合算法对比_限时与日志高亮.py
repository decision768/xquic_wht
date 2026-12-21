#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""四种聚合配置随机对比：每次聚合500MiB，随后两条单链路各传100MiB。

每轮包含 adaptive-900ms、adaptive-q1、ecf、adaptive-q2 各一次。三个 Adaptive 组的发送端均预热 900 ms。
每次聚合之后固定插入 rmnet_data0、usb0 各一次 original_minrtt 单链路测速。
一轮共4次聚合、8次单链路。修改 RUN_HOURS 可按小时运行，也可用 -m / --rounds 限制轮数。
设置 RUN_HOURS 后，从 SSH 预检开始计时，到期中止当前测试并开始清理。
每轮重新打乱聚合顺序，相邻轮次排列不重复；随机种子和完整顺序写入实验计划。

检查计划：python 压测_500MB_聚合算法对比_限时与日志高亮.py -m 10 --dry-run
实际测试：python 压测_500MB_聚合算法对比_限时与日志高亮.py -m 10
复现顺序：追加 --random-seed 123

沿用现有500MiB/100MiB源文件、GET FCT、P0观测及清理流程，每连接一份完整文件。
GET数据发送端为服务端；聚合接收端沿用adaptive，单链路两端均用original_minrtt。
本脚本与同目录配套模块一起使用，源文件不会自动生成或裁剪。
源文件默认/upload/1-500MiB及/upload/1-100MiB，大小分别为524288000、104857600字节。
algorithm_summary.csv按四种配置汇总；aggregate_single_link_comparison.csv逐次关联其后两条基线。
"""
from __future__ import annotations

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
RUN_HOURS = None  # 填正数（例如 2.5）后直接运行即按时限测试；None 按轮数运行。
DEFAULT_ROUNDS = 1
DEFAULT_RANDOM_SEED = None  # None每次随机；整数种子可复现相同轮数的计划。
DEFAULT_OUTPUT_ROOT = str(Path(__file__).resolve().parent / "log_500MB_聚合算法对比")
ADAPTIVE_WARMUP_MS = 900
AGGREGATE_CONFIGURATIONS = (
    ("adaptive-900ms", "adaptive", ADAPTIVE_WARMUP_MS),
    ("adaptive-q1", "adaptive-q1", ADAPTIVE_WARMUP_MS),
    ("ecf", "ecf", None),
    ("adaptive-q2", "adaptive-q2", ADAPTIVE_WARMUP_MS),
)
FILE_BYTES = 500 * 1024 * 1024
SINGLE_LINK_FILE_BYTES = 100 * 1024 * 1024
REQUIRED_RUNTIME_FILES = (
    "压测_500MB_GET_FCT.py", "压测_100MB_FCT.py", "adaptive_arrival_benchmark.py",
    "adaptive_warmup_observability.py", "new_roadtest_observability_fct.py", "benchmark_telemetry.py",
)
DESCRIPTION = (
    "聚合500MiB算法对比：每轮随机测试adaptive-900ms、adaptive-q1、ecf、adaptive-q2；"
    "三组Adaptive发送端均固定预热900ms。每次聚合后，rmnet_data0和usb0各用original_minrtt下载100MiB。"
    "每轮12次传输；用--rounds/-m设置轮数，--random-seed复现随机顺序。"
)


def _load_base():
    directory = Path(__file__).resolve().parent
    missing = [name for name in REQUIRED_RUNTIME_FILES if not (directory / name).is_file()]
    if missing:
        raise SystemExit("聚合算法对比缺少配套文件，尚未连接设备：\n"
                         + "\n".join(str(directory / name) for name in missing)
                         + "\n请同时更新当前仓库test_wht中的配套脚本和辅助模块。")
    name = "xquic_algorithm_comparison_base"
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


def _add_arguments(parser):
    parser.add_argument("--random-seed", type=int, default=DEFAULT_RANDOM_SEED,
                        help="相同轮数与种子可复现顺序；默认自动随机，并保存到experiment_config.json")
    # Replace generic before/after and 1GiB wording inherited from the shared parser.
    for option, help_text in {
        "--single-link-remote-path": "单链路100MiB源文件URL，默认%(default)s；聚合使用--remote-path的500MiB文件",
        "--order": "本入口固定agg,rmnet,usb：每次聚合后测两条单链路",
        "--execution-mode": "本入口固定round-robin，每轮随机测试四种聚合配置",
        "--sequence": "本入口固定fixed，由专用计划生成器随机打乱各轮聚合顺序",
    }.items():
        parser._option_string_actions[option].help = help_text


def parse_args(argv=None):
    required = {"iteration_options", "configure_parser"}
    if not required.issubset(inspect.signature(base._parse_base_args).parameters):
        raise SystemExit(f"共用引擎版本不匹配：{engine.__file__}；请同步更新同目录配套脚本")
    base._apply_defaults()
    schedulers = list(dict.fromkeys(item[1] for item in AGGREGATE_CONFIGURATIONS))
    engine.DEFAULT_SCHEDULERS = tuple(schedulers)
    engine.DEFAULT_ITERATIONS = DEFAULT_ROUNDS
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
    if args.scheduler is not None or set(args.schedulers) != set(schedulers):
        raise SystemExit("本入口固定对比adaptive-900ms、adaptive-q1、ecf、adaptive-q2")
    if args.warmup_cycles or args.adaptive_warmup_seconds is not None:
        raise SystemExit("本入口固定三组Adaptive均预热900ms，不另加预跑；请保持--warmup-cycles 0")
    if args.execution_mode != "round-robin" or args.sequence != "fixed":
        raise SystemExit("本入口每轮随机排列四种配置，请保留execution-mode=round-robin、sequence=fixed")
    if args.order != ["agg", "rmnet", "usb"]:
        raise SystemExit("本入口固定每次聚合后插测rmnet_data0、usb0；--order须为agg,rmnet,usb")
    args.run_time_seconds = None
    if RUN_HOURS is not None:
        if type(RUN_HOURS) not in (int, float) or not 0 < RUN_HOURS <= TIMEOUT_MAX / 3600:
            raise SystemExit("RUN_HOURS 须为有效的正数（小时），或设为 None")
        args.run_time_seconds = RUN_HOURS * 3600
    args.run_until_deadline = args.run_time_seconds is not None and not args.iterations_explicit
    if args.run_until_deadline:
        args.iterations = 1  # 先生成一轮用于预检，其余按需生成。
    args.sweep_rounds = args.iterations
    args.show_sweep_round_progress = True
    if args.random_seed is None:
        args.random_seed = secrets.randbits(64)
    args.get_file_bytes_by_mode = {"agg": FILE_BYTES, "rmnet": SINGLE_LINK_FILE_BYTES,
                                   "usb": SINGLE_LINK_FILE_BYTES}
    args.benchmark_profile = "GET_500MiB_randomized_four_configurations_after_each_100MiB_single_links"
    return args


def _comparison_rounds(args):
    rng = random.Random(args.random_seed)
    previous_order = None
    number = 0
    while True:
        number += 1
        plan = []
        order = list(AGGREGATE_CONFIGURATIONS)
        rng.shuffle(order)
        while len(order) > 1 and order == previous_order:
            rng.shuffle(order)
        previous_order = order
        args.round_algorithm_orders.append([item[0] for item in order])
        for position, (label, scheduler, milliseconds) in enumerate(order, 1):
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
    rounds = _comparison_rounds(args)
    plan = []
    for _ in range(args.iterations):
        plan.extend(next(rounds))
    if args.run_until_deadline:
        args._extra_rounds = rounds
    return plan


def write_experiment_plan(root, session, args, plan):
    base.write_experiment_plan(root, session, args, plan)
    path = Path(root) / "experiment_config.json"
    config = json.loads(path.read_text(encoding="utf-8"))
    aggregate_count = sum(case.mode == "agg" for case in plan)
    config.update(
        script_entrypoint=Path(__file__).name, rounds=args.iterations,
        run_hours=RUN_HOURS, round_limit=None if args.run_until_deadline else args.iterations,
        random_seed=args.random_seed, round_algorithm_orders=args.round_algorithm_orders,
        algorithm_configurations=[dict(label=label, scheduler=name, warmup_ms=warmup,
                                       adaptive_arrival_mode=engine.arrival_benchmark.server_mode(args, name))
                                  for label, name, warmup in AGGREGATE_CONFIGURATIONS],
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
    path.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding="utf-8")
    if args.run_until_deadline:
        engine.LOG.info("随机种子=%s；按时限 %.6g 小时运行，已生成 %s 轮计划",
                        args.random_seed, RUN_HOURS, args.iterations)
    else:
        engine.LOG.info("随机种子=%s；每轮4次500MiB聚合＋8次100MiB单链路，共%s轮",
                        args.random_seed, args.iterations)


def _status(case, record, started_cases):
    if record:
        return "SUCCESS" if record["success"] else "FAILED"
    return "ABORTED" if case.case_id in started_cases else "NOT_RUN"


def _valid_rate(record):
    if not record or not record.get("success") or record.get("get_fct_status") != "ok":
        return None
    if record.get("observation", {}).get("status", "DISABLED") not in ("OK", "DISABLED"):
        return None
    rate = record.get("get_fct_mbps")
    return rate if isinstance(rate, (int, float)) and math.isfinite(rate) and rate > 0 else None


def write_experiment_results(root, session, args, plan, records, started_cases):
    _write_engine_results(root, session, args, plan, records, started_cases)
    by_id = {record["case_id"]: record for record in records}
    fields = ["experiment_id", "round", "algorithm_position", "scheduler_label", "warmup_ms",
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
