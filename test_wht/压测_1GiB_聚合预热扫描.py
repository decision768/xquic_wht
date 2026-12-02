#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Adaptive 聚合 GET：M 轮，每轮 100--1000 ms 十档，每档下载 n 次 1 GiB。

只生成计划：python 压测_1GiB_聚合预热扫描.py -m 2 -n 3 --dry-run
实际执行：  python 压测_1GiB_聚合预热扫描.py --rounds 2 --tests-per-warmup 3

每次单独建立 QUIC 连接、下载一份完整文件，切换预热档位时重启 server。
固定 adaptive + GET + 双网聚合，不测试单链路；默认 M=1、n=1，不重试。
1 GiB = 1,073,741,824 B。沿用 /upload/1-1GiB，源文件须预先准备。
SSH、原始日志、P0 观测、资源采集、重试/中断清理沿用现有 1 GiB 入口。
需要同目录的压测_1GiB_GET_FCT.py、压测_100MB_FCT.py 及其辅助模块。
"""
from __future__ import annotations

import csv
from dataclasses import dataclass
import importlib.util
import inspect
import json
from pathlib import Path
import posixpath
import statistics
import sys
from typing import Optional


# 用户配置区；命令行 --rounds / -m 和 --tests-per-warmup / -n 分别覆盖 M、n。
DEFAULT_SWEEP_ROUNDS = 1
DEFAULT_TESTS_PER_WARMUP = 1
DEFAULT_RETRIES = 0
DEFAULT_OUTPUT_ROOT = str(Path(__file__).resolve().parent / "log_1GiB_聚合预热扫描")
WARMUP_VALUES_MS = tuple(range(100, 1001, 100))
FILE_BYTES = 1024 * 1024 * 1024
DESCRIPTION = (
    "Adaptive 双网聚合 GET 预热扫描：执行M轮，每轮按100、200、…、1000 ms顺序，每档测试n次；"
    "用 --rounds M / -m M、--tests-per-warmup N / -n N 设置，均默认1，总计M×10×n次。"
    "每次新连接下载1GiB，仅聚合、无单链路基线。"
)


def _load_base():
    directory = Path(__file__).resolve().parent
    source = directory / "压测_1GiB_GET_FCT.py"
    if not source.is_file():
        raise RuntimeError(f"缺少共用1GiB入口：{source}")
    if str(directory) not in sys.path:
        sys.path.insert(0, str(directory))
    name = "xquic_aggregate_warmup_sweep_base"
    spec = importlib.util.spec_from_file_location(name, source)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


base = _load_base()
engine = base.engine  # Private engine instance; other entry points retain their defaults.
_parse_engine_args = base._parse_base_args
_write_engine_plan = base._write_base_plan
_write_engine_results = engine.write_experiment_results


@dataclass(frozen=True)
class WarmupTestCase(engine.TestCase):
    adaptive_warmup_seconds: Optional[str] = None
    warmup_ms: int = 0
    sweep_round: int = 1
    repeat_index: int = 1


def _add_sweep_arguments(parser):
    parser.add_argument("--rounds", "-m", dest="sweep_rounds", type=int, default=DEFAULT_SWEEP_ROUNDS,
                        help="完整十档扫描的轮数M（正整数，默认 %(default)s）；总次数=M×10×n")


def _check_engine_compatibility():
    required = ("aggregate_only", "iteration_options", "configure_parser")
    parameters = inspect.signature(_parse_engine_args).parameters
    missing = [name for name in required if name not in parameters]
    if missing:
        raise SystemExit(
            "压测脚本版本不匹配：聚合预热扫描加载了旧版共用引擎。\n"
            f"实际加载：{Path(engine.__file__).resolve()}\n"
            f"缺少接口参数：{', '.join(missing)}\n"
            "请将同一版本的压测_100MB_FCT.py、压测_1GiB_GET_FCT.py、"
            "压测_1GiB_聚合预热扫描.py及辅助模块一起更新到上述目录。\n"
            "共用引擎还负责逐档切换预热时长和重启服务端；请勿只删除不识别的参数。"
        )


def parse_args(argv=None):
    _check_engine_compatibility()
    base._apply_defaults()
    engine.DEFAULT_ITERATIONS = DEFAULT_TESTS_PER_WARMUP
    engine.DEFAULT_RETRIES = DEFAULT_RETRIES
    engine.DEFAULT_OUTPUT_ROOT = DEFAULT_OUTPUT_ROOT
    engine.DEFAULT_SCHEDULERS = ("adaptive",)
    engine.DEFAULT_EXECUTION_MODE = "sequential"
    engine.DEFAULT_SEQUENCE = "fixed"
    engine.DEFAULT_ALGORITHM_COOLDOWN_S = 0.0
    args = _parse_engine_args(
        argv, get_only=True, aggregate_only=True, description=DESCRIPTION,
        iteration_options=("--tests-per-warmup", "-n", "--iterations"),
        configure_parser=_add_sweep_arguments,
        remote_path_help=(f"聚合1GiB文件URL；默认 {base.DEFAULT_REMOTE_PATH}，须恰好{FILE_BYTES}字节；不会生成或裁剪"),
    )
    if args.sweep_rounds < 1:
        raise SystemExit("--rounds / -m 必须为大于0的整数")
    schedulers = args.schedulers or [args.scheduler]
    if schedulers != ["adaptive"]:
        raise SystemExit("本入口固定测试 adaptive；请使用 --scheduler adaptive 或省略算法参数")
    if args.warmup_cycles:
        raise SystemExit("本入口不另加预跑轮次；请保持 --warmup-cycles 0，用 -m 设置扫描轮数、-n 设置每档测试次数")
    if args.adaptive_warmup_seconds is not None:
        raise SystemExit("本入口自动扫描100--1000 ms，不能同时指定 --adaptive-warmup-seconds")
    if args.execution_mode != "sequential" or args.sequence != "fixed":
        raise SystemExit("本入口按100--1000 ms依次执行；execution-mode/sequence须为 sequential/fixed")
    args.benchmark_profile = "GET_1GiB_aggregate_only_warmup_100_1000ms"
    args.get_file_bytes_by_mode = {"agg": FILE_BYTES}
    return args


def build_test_plan(args):
    plan = []
    for sweep_round in range(1, args.sweep_rounds + 1):
        for milliseconds in WARMUP_VALUES_MS:
            seconds = f"{milliseconds//1000}.{(milliseconds%1000)*1000:06d}"
            profile = f"round_{sweep_round:04d}_adaptive_warmup_{milliseconds:04d}ms"
            for index in range(1, args.iterations + 1):
                block = f"measured_{profile}_r{index:04d}"
                plan.append(WarmupTestCase(
                    case_id=f"{block}_get_agg", profile=profile, phase="measured", block_id=block,
                    round=index, scheduler="adaptive", cc=args.cc or engine.DEFAULT_CC,
                    direction="get", mode="agg", client_scheduler="adaptive", client_cc=args.cc or engine.DEFAULT_CC,
                    server_scheduler="adaptive", server_cc="unchanged", adaptive_arrival_mode="off",
                    scheduler_label="adaptive", remote_path=args.remote_path, file_bytes=FILE_BYTES,
                    adaptive_warmup_seconds=seconds, warmup_ms=milliseconds,
                    sweep_round=sweep_round, repeat_index=index,
                ))
    return plan


def write_experiment_plan(root, session, args, plan):
    _write_engine_plan(root, session, args, plan)
    path = Path(root) / "experiment_config.json"
    config = json.loads(path.read_text(encoding="utf-8"))
    for name in tuple(config):
        if name.startswith("single_link_"):
            del config[name]
    config.update(
        benchmark_profile=args.benchmark_profile, script_entrypoint=Path(__file__).name,
        file_bytes=FILE_BYTES, aggregate_file_bytes=FILE_BYTES, file_size_label="1GiB (1073741824 B)",
        file_bytes_by_mode={"agg": FILE_BYTES},
        files_per_connection=1, single_link_baselines=False, aggregation_comparison=None,
        sweep_rounds=args.sweep_rounds, tests_per_warmup=args.iterations,
        tests_per_warmup_per_round=args.iterations, planned_transfers=len(plan),
        warmup_values_ms=list(WARMUP_VALUES_MS),
        execution_order="sweep_round_then_ascending_warmup_then_repetitions", default_retries=DEFAULT_RETRIES,
        adaptive_warmup=dict(mode="fixed_duration_sweep", values_ms=list(WARMUP_VALUES_MS), source="per-case test_plan.csv"),
        server_restart_policy="restart_on_scheduler_or_warmup_change",
        remote_path=args.remote_path, server_source_path=posixpath.join(args.server_dir, args.remote_path.lstrip("/")),
        measured_planned_get_bytes=len(plan)*FILE_BYTES, source_policy="existing_regular_file_exact_size_no_generation",
        board_program_dir=args.board_dir, board_download_dir=args.download_dir,
        download_retention="delete_after_each_attempt", get_fct_case_statistic="single_file_per_connection",
        get_rate_case_statistic="single_file_fct_throughput", get_sha256_scope="single_file_per_connection",
    )
    path.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding="utf-8")


def _skip_single_link_comparison(*args, **kwargs):
    """No single-link baselines exist in this profile; do not emit ratio reports."""


def _warmup_summary(session, plan, records, started_cases, sweep_round=None):
    rows = []
    for milliseconds in WARMUP_VALUES_MS:
        planned = [case for case in plan if case.warmup_ms == milliseconds
                   and (sweep_round is None or case.sweep_round == sweep_round)]
        measured = [row for row in records if row.get("warmup_ms") == milliseconds
                    and (sweep_round is None or row.get("sweep_round") == sweep_round)]
        completed_ids = {row["case_id"] for row in measured}
        fcts = [row["get_fct_us"]/1000 for row in measured if row.get("get_fct_status") == "ok"]
        rates = [row["get_fct_mbps"] for row in measured if row.get("get_fct_status") == "ok"]
        observed = [row.get("observation", {}) for row in measured]
        rows.append(dict(
            experiment_id=session, warmup_ms=milliseconds, adaptive_warmup_seconds=planned[0].adaptive_warmup_seconds,
            configured_warmup_us=milliseconds*1000, planned=len(planned), completed=len(measured),
            successful=sum(bool(row["success"]) for row in measured), failed=sum(not row["success"] for row in measured),
            aborted=sum(case.case_id in started_cases and case.case_id not in completed_ids for case in planned),
            not_run=sum(case.case_id not in started_cases for case in planned), valid_get_fct_count=len(fcts),
            mean_get_fct_ms=statistics.mean(fcts) if fcts else None,
            median_get_fct_ms=statistics.median(fcts) if fcts else None,
            min_get_fct_ms=min(fcts) if fcts else None, max_get_fct_ms=max(fcts) if fcts else None,
            mean_get_fct_mbps=statistics.mean(rates) if rates else None,
            p0_ok_count=sum(row.get("status") == "OK" for row in observed),
            adaptive_observation_complete_count=sum(row.get("adaptive_observation_complete") is True for row in observed),
            p0_invalid_count=sum(row.get("status") not in ("OK", "DISABLED") for row in observed),
        ))
        if sweep_round is not None:
            rows[-1]["sweep_round"] = sweep_round
    return rows


def _write_summary(path, rows):
    with path.open("w", encoding="utf-8-sig", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def write_experiment_results(root, session, args, plan, records, started_cases):
    _write_engine_results(root, session, args, plan, records, started_cases)
    _write_summary(Path(root) / "warmup_summary.csv", _warmup_summary(session, plan, records, started_cases))
    round_rows = []
    for sweep_round in range(1, args.sweep_rounds + 1):
        round_rows.extend(_warmup_summary(session, plan, records, started_cases, sweep_round))
    _write_summary(Path(root) / "warmup_round_summary.csv", round_rows)


engine.TestCase = WarmupTestCase
engine.parse_gx_args = parse_args
engine.build_test_plan = build_test_plan
engine.write_experiment_plan = write_experiment_plan
engine.write_experiment_results = write_experiment_results
engine.write_aggregation_summary = _skip_single_link_comparison


def main(argv=None):
    return engine.gx_main(argv)


if __name__ == "__main__":
    sys.exit(main())
