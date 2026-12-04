#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Adaptive 聚合 GET：自定义轮次、500/1000档文件和预热参数，不测单链路。

直接运行后依次输入轮次、文件大小和预热毫秒列表；回车采用默认值。
命令行示例：python 压测_自定义预热_聚合.py -m 10 --warmup-ms 300 700 800
选择已有1GiB源文件：追加 --file-size 1000；只检查计划：追加 --dry-run。
500档=500MiB，1000档沿用已有1GiB文件；每轮随机打乱参数，每个值只传一份文件。
至少两个参数时，相邻轮次的排列不重复；用--random-seed指定种子可复现顺序。
沿用同目录原预热扫描入口及配套模块的SSH、观测、校验与清理流程。
"""
from __future__ import annotations

import argparse
import importlib.util
import json
from pathlib import Path
import posixpath
import random
import re
import secrets
import sys


# 可直接修改默认值，也可在运行时输入或使用命令行覆盖。
DEFAULT_ROUNDS = 1
DEFAULT_FILE_SIZE = 500
DEFAULT_WARMUP_MS = (300, 700, 800)
DEFAULT_RANDOM_SEED = None  # None每次自动随机；填整数可复现实验顺序。
DEFAULT_OUTPUT_ROOT = str(Path(__file__).resolve().parent / "log_自定义预热_聚合")
FILE_OPTIONS = {
    500: (500 * 1024 * 1024, "/upload/1-500MiB", "500MiB (524288000 B)"),
    1000: (1024 * 1024 * 1024, "/upload/1-1GiB", "1GiB (1073741824 B; 1000档)"),
}
DESCRIPTION = (
    "Adaptive聚合GET自定义预热：每轮随机打乱预热列表，每个参数传一份文件，不测单链路。"
    "轮次用--rounds/-m；预热毫秒用--warmup-ms 300 700 800；文件大小--file-size 500或1000，默认500。"
    "1000档使用已有1GiB文件。直接运行无参数时交互输入，也可用--interactive进入交互模式。"
)


def _load_sweep():
    source = Path(__file__).resolve().with_name("压测_1GiB_聚合预热扫描.py")
    if not source.is_file():
        raise SystemExit(f"缺少共用预热扫描入口：{source}；请保留同目录配套脚本")
    name = "xquic_custom_warmup_parent"
    spec = importlib.util.spec_from_file_location(name, source)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


sweep = _load_sweep()  # Private instance: the original entry retains its settings.
engine = sweep.engine


def _positive_integer(value):
    if not re.fullmatch(r"[0-9]+", str(value)) or int(value) < 1:
        raise argparse.ArgumentTypeError("必须为大于0的整数")
    return int(value)


def _file_size(value):
    size = _positive_integer(value)
    if size not in FILE_OPTIONS:
        raise argparse.ArgumentTypeError("文件大小只能选500或1000；1000档沿用已有1GiB文件")
    return size


def _warmup_values(values):
    tokens = re.split(r"[\s,，]+", " ".join(map(str, values)).strip())
    if not tokens or not tokens[0]:
        raise argparse.ArgumentTypeError("至少输入一个预热参数，单位毫秒")
    result = [_positive_integer(token) for token in tokens]
    if any(value > ((1 << 64) - 1) // 1000 for value in result):
        raise argparse.ArgumentTypeError("预热毫秒数超出uint64微秒范围")
    if len(set(result)) != len(result):
        raise argparse.ArgumentTypeError("预热参数不能重复；重复测试请设置轮次")
    return result


def _prompt(label, default, convert):
    while True:
        try:
            value = input(f"{label} [{default}]: ").strip()
        except EOFError:
            raise SystemExit("未读到输入；可使用 -m 10 --file-size 500 --warmup-ms 300 700 800 指定参数") from None
        try:
            return convert(value or str(default))
        except (ValueError, argparse.ArgumentTypeError) as exc:
            print(f"输入无效：{exc}")


def _add_arguments(parser):
    parser.add_argument("--file-size", type=_file_size, choices=tuple(FILE_OPTIONS), default=DEFAULT_FILE_SIZE,
                        help="500=500MiB；1000=已有1GiB源文件；默认 %(default)s")
    parser.add_argument("--warmup-ms", nargs="+", default=list(DEFAULT_WARMUP_MS), metavar="MS",
                        help="本次测试的预热毫秒列表，例如300 700 800；也接受逗号分隔，每轮自动打乱")
    parser.add_argument("--random-seed", type=int, default=DEFAULT_RANDOM_SEED,
                        help="可选随机种子；相同参数和种子可复现顺序，默认每次自动生成并保存")
    parser.add_argument("--interactive", action="store_true", help="依次输入轮次、文件大小和预热列表")


def parse_args(argv=None):
    sweep._check_engine_compatibility()
    sweep.base._apply_defaults()
    engine.DEFAULT_ITERATIONS = DEFAULT_ROUNDS
    engine.DEFAULT_RETRIES = 0
    engine.DEFAULT_OUTPUT_ROOT = DEFAULT_OUTPUT_ROOT
    engine.DEFAULT_REMOTE_PATH = None  # Resolve after the requested size is parsed.
    engine.DEFAULT_SCHEDULERS = ("adaptive",)
    engine.DEFAULT_EXECUTION_MODE = "sequential"
    engine.DEFAULT_SEQUENCE = "fixed"
    engine.DEFAULT_ALGORITHM_COOLDOWN_S = 0.0
    args = sweep._parse_engine_args(
        argv, get_only=True, aggregate_only=True, description=DESCRIPTION,
        iteration_options=("--rounds", "-m", "--iterations"), configure_parser=_add_arguments,
        remote_path_help="可覆盖所选档位的源文件URL：500默认/upload/1-500MiB，1000默认/upload/1-1GiB；须精确匹配大小",
    )
    try:
        if args.interactive:
            args.iterations = _prompt("测试轮次", args.iterations, _positive_integer)
            args.file_size = _prompt("文件大小：500或1000（1000沿用1GiB）", args.file_size, _file_size)
            args.warmup_ms = _prompt("预热参数（毫秒，空格分隔）", " ".join(map(str, args.warmup_ms)),
                                     lambda value: _warmup_values([value]))
        args.file_size = _file_size(args.file_size)
        args.warmup_ms = _warmup_values(args.warmup_ms)
    except argparse.ArgumentTypeError as exc:
        raise SystemExit(str(exc)) from None
    if (args.schedulers or [args.scheduler]) != ["adaptive"]:
        raise SystemExit("本入口固定测试Adaptive聚合传输")
    if args.warmup_cycles or args.adaptive_warmup_seconds is not None:
        raise SystemExit("请使用--warmup-ms指定本次预热列表，保持--warmup-cycles 0")
    if args.execution_mode != "sequential" or args.sequence != "fixed":
        raise SystemExit("本入口固定按轮次和输入的预热顺序执行")
    args.file_bytes, default_source, args.file_size_label = FILE_OPTIONS[args.file_size]
    args.remote_path = args.remote_path or default_source
    args.sweep_rounds = args.iterations
    args.show_sweep_round_progress = True
    if args.random_seed is None:
        args.random_seed = secrets.randbits(64)
    args.get_file_bytes_by_mode = {"agg": args.file_bytes}
    args.benchmark_profile = f"GET_custom_aggregate_size_{args.file_size}_warmup_list"
    engine.DEFAULT_REMOTE_PATH = args.remote_path
    engine.DEFAULT_GET_BYTES = args.file_bytes
    engine.DEFAULT_GET_MIB = args.file_bytes // (1024 * 1024)
    sweep.WARMUP_VALUES_MS = tuple(args.warmup_ms)
    return args


def build_test_plan(args):
    plan = []
    rng = random.Random(args.random_seed)
    previous_order = None
    args.round_warmup_orders_ms = []
    for number in range(1, args.sweep_rounds + 1):
        order = list(args.warmup_ms)
        rng.shuffle(order)
        while len(order) > 1 and order == previous_order:
            rng.shuffle(order)
        args.round_warmup_orders_ms.append(order)
        previous_order = order
        for milliseconds in order:
            profile = f"round_{number:04d}_adaptive_warmup_{milliseconds:04d}ms"
            block = f"measured_{profile}_r{number:04d}"
            plan.append(sweep.WarmupTestCase(
                case_id=f"{block}_get_agg", profile=profile, phase="measured", block_id=block,
                round=number, scheduler="adaptive", cc=args.cc or engine.DEFAULT_CC,
                direction="get", mode="agg", client_scheduler="adaptive", client_cc=args.cc or engine.DEFAULT_CC,
                server_scheduler="adaptive", server_cc="unchanged", scheduler_label=f"adaptive-{milliseconds}ms",
                remote_path=args.remote_path, file_bytes=args.file_bytes,
                adaptive_warmup_seconds=f"{milliseconds//1000}.{(milliseconds%1000)*1000:06d}",
                warmup_ms=milliseconds, sweep_round=number, repeat_index=1,
            ))
    return plan


def write_experiment_plan(root, session, args, plan):
    sweep._write_engine_plan(root, session, args, plan)
    path = Path(root) / "experiment_config.json"
    config = json.loads(path.read_text(encoding="utf-8"))
    for name in tuple(config):
        if name.startswith("single_link_"):
            del config[name]
    config.update(
        benchmark_profile=args.benchmark_profile, script_entrypoint=Path(__file__).name,
        file_size_option=args.file_size, file_size_label=args.file_size_label,
        file_bytes=args.file_bytes, aggregate_file_bytes=args.file_bytes, file_bytes_by_mode={"agg": args.file_bytes},
        files_per_connection=1, single_link_baselines=False, aggregation_comparison=None,
        sweep_rounds=args.sweep_rounds, tests_per_warmup_per_round=1, warmup_values_ms=args.warmup_ms,
        execution_order="rounds_then_randomized_warmup_order", planned_transfers=len(plan),
        random_seed=args.random_seed, round_warmup_orders_ms=args.round_warmup_orders_ms,
        warmup_order_policy="shuffle_each_round_no_identical_adjacent_orders_if_multiple_values",
        planned_aggregate_transfers=len(plan), planned_single_link_transfers=0,
        measured_planned_get_bytes=len(plan)*args.file_bytes,
        adaptive_warmup=dict(mode="fixed_duration_sweep", values_ms=args.warmup_ms, source="per-case test_plan.csv"),
        server_restart_policy="restart_on_scheduler_or_warmup_change", remote_path=args.remote_path,
        server_source_path=posixpath.join(args.server_dir, args.remote_path.lstrip("/")),
        source_policy="existing_regular_file_exact_size_no_generation", download_retention="delete_after_each_attempt",
        get_fct_case_statistic="single_file_per_connection", get_rate_case_statistic="single_file_fct_throughput",
        get_sha256_scope="single_file_per_connection",
    )
    path.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding="utf-8")


def write_experiment_results(root, session, args, plan, records, started_cases):
    sweep.WARMUP_VALUES_MS = tuple(args.warmup_ms)
    return sweep.write_experiment_results(root, session, args, plan, records, started_cases)


engine.parse_gx_args = parse_args
engine.build_test_plan = build_test_plan
engine.write_experiment_plan = write_experiment_plan
engine.write_experiment_results = write_experiment_results


def main(argv=None):
    arguments = list(sys.argv[1:] if argv is None else argv)
    try:
        return engine.gx_main(arguments or ["--interactive"])
    except KeyboardInterrupt:
        print("已取消参数输入")
        return 130


if __name__ == "__main__":
    sys.exit(main())
