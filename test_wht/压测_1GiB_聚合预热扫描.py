#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Adaptive 聚合 GET：M 轮，每轮十档；每两档插入一组 100 MiB 单链路测速。

只生成计划：python 压测_1GiB_聚合预热扫描.py -m 2 -n 3 --dry-run
实际执行：  python 压测_1GiB_聚合预热扫描.py --rounds 2 --tests-per-warmup 3

每次单独建立 QUIC 连接、下载一份完整文件，切换预热档位时重启 server。
聚合固定 adaptive + GET；单链路沿用 original_minrtt，两接口各测一次。
默认 M=1、n=1，不重试；每轮聚合10*n次、单链路10次。
聚合每次500 MiB = 524,288,000 B，源文件 /upload/1-500MiB 须预先准备。
单链路源文件沿用 /upload/1-100MiB，须恰好 104,857,600 B。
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
DEFAULT_SINGLE_LINK_EVERY = 2  # 每两档预热后测速；设置0关闭。
DEFAULT_RETRIES = 0
DEFAULT_REMOTE_PATH = "/upload/1-500MiB"
DEFAULT_OUTPUT_ROOT = str(Path(__file__).resolve().parent / "log_1GiB_聚合预热扫描")
WARMUP_VALUES_MS = tuple(range(100, 1001, 100))
FILE_BYTES = 500 * 1024 * 1024
SINGLE_LINK_FILE_BYTES = 100 * 1024 * 1024
DESCRIPTION = (
    "Adaptive 双网聚合 GET 预热扫描：执行M轮，每轮按100、200、…、1000 ms顺序，每档测试n次；"
    "用 --rounds M / -m M、--tests-per-warmup N / -n N 设置，均默认1，聚合M×10×n次，另加单链路测速。"
    "聚合每次新连接下载500MiB；默认每两档后，rmnet_data0和usb0各测一次100MiB单链路速率。"
)
REQUIRED_RUNTIME_FILES = (
    "压测_1GiB_GET_FCT.py", "压测_100MB_FCT.py", "adaptive_arrival_benchmark.py",
    "adaptive_warmup_observability.py", "new_roadtest_observability_fct.py", "benchmark_telemetry.py",
)


def _check_runtime_files(directory):
    missing = [name for name in REQUIRED_RUNTIME_FILES if not (directory / name).is_file()]
    if missing:
        raise SystemExit(
            "预热扫描缺少配套文件，尚未开始连接设备。\n"
            f"运行目录：{directory}\n"
            + "\n".join(f"缺少：{directory / name}" for name in missing)
            + "\n请将当前仓库 test_wht 中对应的配套文件复制到上述运行目录。"
            "这些是项目自带文件，无须通过 pip 安装；已有同名文件请保持版本一致。"
        )


def _load_base():
    directory = Path(__file__).resolve().parent
    _check_runtime_files(directory)
    source = directory / "压测_1GiB_GET_FCT.py"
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
    measurement_type: str = "warmup_sweep"
    after_warmup_ms: int = 0


def _add_sweep_arguments(parser):
    parser.add_argument("--rounds", "-m", dest="sweep_rounds", type=int, default=DEFAULT_SWEEP_ROUNDS,
                        help="完整十档扫描的轮数M（正整数，默认 %(default)s）；聚合次数=M×10×n，另加单链路测速")
    parser.add_argument("--single-link-every", type=int, default=DEFAULT_SINGLE_LINK_EVERY,
                        help="每几档预热后，两接口各测速一次100MiB（默认 %(default)s；0关闭）")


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
    engine.DEFAULT_REMOTE_PATH = DEFAULT_REMOTE_PATH
    engine.DEFAULT_GET_BYTES = FILE_BYTES
    engine.DEFAULT_GET_MIB = 500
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
        single_link_remote_path=base.DEFAULT_SINGLE_LINK_REMOTE_PATH,
        remote_path_help=(f"聚合500MiB文件URL；默认 {DEFAULT_REMOTE_PATH}，须恰好{FILE_BYTES}字节；不会生成或裁剪"),
    )
    if args.sweep_rounds < 1:
        raise SystemExit("--rounds / -m 必须为大于0的整数")
    if not 0 <= args.single_link_every <= len(WARMUP_VALUES_MS):
        raise SystemExit("--single-link-every 必须在0到10之间；0关闭单链路测速")
    schedulers = args.schedulers or [args.scheduler]
    if schedulers != ["adaptive"]:
        raise SystemExit("本入口固定测试 adaptive；请使用 --scheduler adaptive 或省略算法参数")
    if args.warmup_cycles:
        raise SystemExit("本入口不另加预跑轮次；请保持 --warmup-cycles 0，用 -m 设置扫描轮数、-n 设置每档测试次数")
    if args.adaptive_warmup_seconds is not None:
        raise SystemExit("本入口自动扫描100--1000 ms，不能同时指定 --adaptive-warmup-seconds")
    if args.execution_mode != "sequential" or args.sequence != "fixed":
        raise SystemExit("本入口按100--1000 ms依次执行；execution-mode/sequence须为 sequential/fixed")
    args.benchmark_profile = "GET_500MiB_warmup_100_1000ms_periodic_100MiB_single_link"
    args.get_file_bytes_by_mode = {"agg": FILE_BYTES, "rmnet": SINGLE_LINK_FILE_BYTES, "usb": SINGLE_LINK_FILE_BYTES}
    return args


def build_test_plan(args):
    plan = []
    for sweep_round in range(1, args.sweep_rounds + 1):
        for step, milliseconds in enumerate(WARMUP_VALUES_MS, 1):
            seconds = f"{milliseconds//1000}.{(milliseconds%1000)*1000:06d}"
            profile = f"round_{sweep_round:04d}_adaptive_warmup_{milliseconds:04d}ms"
            for index in range(1, args.iterations + 1):
                block = f"measured_{profile}_r{index:04d}"
                plan.append(WarmupTestCase(
                    case_id=f"{block}_get_agg", profile=profile, phase="measured", block_id=block,
                    round=index, scheduler="adaptive", cc=args.cc or engine.DEFAULT_CC,
                    direction="get", mode="agg", client_scheduler="adaptive", client_cc=args.cc or engine.DEFAULT_CC,
                    server_scheduler="adaptive", server_cc="unchanged", adaptive_arrival_mode="off",
                    scheduler_label=f"adaptive-{milliseconds}ms", remote_path=args.remote_path, file_bytes=FILE_BYTES,
                    adaptive_warmup_seconds=seconds, warmup_ms=milliseconds,
                    sweep_round=sweep_round, repeat_index=index,
                ))
            if args.single_link_every and step % args.single_link_every == 0:
                profile = f"round_{sweep_round:04d}_single_link_after_{milliseconds:04d}ms"
                block = f"measured_{profile}_r0001"
                for mode in ("rmnet", "usb"):
                    plan.append(WarmupTestCase(
                        case_id=f"{block}_get_{mode}", profile=profile, phase="measured", block_id=block,
                        round=1, scheduler=engine.SINGLE_LINK_SCHEDULER, cc=args.cc or engine.DEFAULT_CC,
                        direction="get", mode=mode, client_scheduler="adaptive", client_cc=args.cc or engine.DEFAULT_CC,
                        server_scheduler=engine.SINGLE_LINK_SCHEDULER, server_cc="unchanged",
                        baseline_position=f"after_{milliseconds:04d}ms", scheduler_label=engine.SINGLE_LINK_SCHEDULER,
                        remote_path=args.single_link_remote_path, file_bytes=SINGLE_LINK_FILE_BYTES,
                        sweep_round=sweep_round, repeat_index=1, measurement_type="single_link",
                        after_warmup_ms=milliseconds,
                    ))
    return plan


def write_experiment_plan(root, session, args, plan):
    _write_engine_plan(root, session, args, plan)
    path = Path(root) / "experiment_config.json"
    config = json.loads(path.read_text(encoding="utf-8"))
    for name in tuple(config):
        if name.startswith("single_link_"):
            del config[name]
    single_links = [case for case in plan if case.measurement_type == "single_link"]
    config.update(
        benchmark_profile=args.benchmark_profile, script_entrypoint=Path(__file__).name,
        file_bytes=FILE_BYTES, aggregate_file_bytes=FILE_BYTES,
        file_size_label="aggregate: 500MiB (524288000 B); single_link: 100MiB (104857600 B)",
        file_bytes_by_mode={case.mode: case.file_bytes for case in plan},
        files_per_connection=1, single_link_baselines=bool(single_links), aggregation_comparison=None,
        single_link_every_warmup_steps=args.single_link_every,
        single_link_after_warmup_ms=sorted({case.after_warmup_ms for case in single_links}),
        single_link_remote_path=args.single_link_remote_path, single_link_file_bytes=SINGLE_LINK_FILE_BYTES,
        single_link_scheduler=engine.SINGLE_LINK_SCHEDULER,
        single_link_source_path=posixpath.join(args.server_dir, args.single_link_remote_path.lstrip("/")),
        planned_aggregate_transfers=len(plan)-len(single_links), planned_single_link_transfers=len(single_links),
        sweep_rounds=args.sweep_rounds, tests_per_warmup=args.iterations,
        tests_per_warmup_per_round=args.iterations, planned_transfers=len(plan),
        warmup_values_ms=list(WARMUP_VALUES_MS),
        execution_order="sweep_round_then_warmup_steps_with_periodic_single_link_checks", default_retries=DEFAULT_RETRIES,
        adaptive_warmup=dict(mode="fixed_duration_sweep", values_ms=list(WARMUP_VALUES_MS), source="per-case test_plan.csv"),
        server_restart_policy="restart_on_scheduler_or_warmup_change",
        remote_path=args.remote_path, server_source_path=posixpath.join(args.server_dir, args.remote_path.lstrip("/")),
        measured_planned_get_bytes=sum(case.file_bytes for case in plan), source_policy="existing_regular_file_exact_size_no_generation",
        board_program_dir=args.board_dir, board_download_dir=args.download_dir,
        download_retention="delete_after_each_attempt", get_fct_case_statistic="single_file_per_connection",
        get_rate_case_statistic="single_file_fct_throughput", get_sha256_scope="single_file_per_connection",
    )
    path.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding="utf-8")


def _skip_single_link_comparison(*args, **kwargs):
    """Periodic speed checks are not paired baselines for each warmup value."""


def _measurement_summary(session, planned, measured, started_cases):
    completed_ids = {row["case_id"] for row in measured}
    fcts = [row["get_fct_us"]/1000 for row in measured if row.get("get_fct_status") == "ok"]
    rates = [row["get_fct_mbps"] for row in measured if row.get("get_fct_status") == "ok"]
    observed = [row.get("observation", {}) for row in measured]
    return dict(
        experiment_id=session, planned=len(planned), completed=len(measured),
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
    )


def _warmup_summary(session, plan, records, started_cases, sweep_round=None):
    rows = []
    for milliseconds in WARMUP_VALUES_MS:
        planned = [case for case in plan if case.warmup_ms == milliseconds
                   and (sweep_round is None or case.sweep_round == sweep_round)]
        measured = [row for row in records if row.get("warmup_ms") == milliseconds
                    and (sweep_round is None or row.get("sweep_round") == sweep_round)]
        rows.append(dict(
            **_measurement_summary(session, planned, measured, started_cases),
            warmup_ms=milliseconds, adaptive_warmup_seconds=planned[0].adaptive_warmup_seconds,
            configured_warmup_us=milliseconds*1000,
        ))
        if sweep_round is not None:
            rows[-1]["sweep_round"] = sweep_round
    return rows


def _write_summary(path, rows):
    if not rows:
        return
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
    single_link_rows = []
    for case in plan:
        if case.measurement_type == "single_link":
            measured = [row for row in records if row["case_id"] == case.case_id]
            single_link_rows.append(dict(
                **_measurement_summary(session, [case], measured, started_cases),
                case_id=case.case_id, sweep_round=case.sweep_round, after_warmup_ms=case.after_warmup_ms,
                mode=case.mode, interface=engine.MODE_INTERFACES[case.mode][0],
                scheduler=case.scheduler, file_bytes=case.file_bytes,
            ))
    _write_summary(Path(root) / "single_link_speed_summary.csv", single_link_rows)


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
