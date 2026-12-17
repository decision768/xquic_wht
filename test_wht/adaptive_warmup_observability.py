"""Adaptive observation extensions to the existing per-transfer P0 tables."""
import argparse
from collections import defaultdict
import re

ADAPTIVE_SCHEDULERS = ("adaptive", "adaptive-v2", "ca_adaptive")
CA_DEFAULTS = dict(ca_baseline_us=17516950, ca_slack_pct=5, ca_alpha_pct=50,
                   ca_cheap_price=1, ca_expensive_price=3)

EVENTS = {"warmup_start", "warmup_end", "primary_select", "primary_change",
          "role_change", "control_update", "path_state_change", "path_map"}
SCORE_FIELDS = ("score", "score_est_bw_Bps", "delivery_ema_Bps", "capacity_ema_Bps",
                "score_srtt_us", "score_min_srtt_us", "score_queue_ratio", "score_loss_proxy_pct")


def seconds(value):
    if not re.fullmatch(r"[0-9]+(?:\.[0-9]{1,6})?", value):
        raise argparse.ArgumentTypeError("预热秒数必须为正十进制数，最多六位小数")
    whole, _, fraction = value.partition(".")
    micros = int(whole) * 1000000 + int((fraction + "000000")[:6])
    if not 0 < micros <= 2**64 - 1:
        raise argparse.ArgumentTypeError("预热秒数超出 uint64 微秒范围或为零")
    return f"{micros//1000000}.{micros%1000000:06d}"


def add_arguments(parser):
    parser.add_argument("--adaptive-warmup-seconds", type=seconds, default=None,
                        help="Adaptive发送端固定预热秒数，例如0.1、0.5、1；省略沿用原逻辑，与预跑轮数不同")
    group = parser.add_argument_group("ca_adaptive（仅 GET 服务端，默认预热 0.9 秒）")
    group.add_argument("--ca-baseline-seconds", type=seconds, help="基准 GET FCT 秒数，默认 17.516950")
    group.add_argument("--ca-slack-pct", type=int, help="允许的 FCT 增幅百分比，默认 5")
    group.add_argument("--ca-alpha-pct", type=int, help="节流百分比，默认 50，0 关闭节流")
    group.add_argument("--ca-cheap-price", type=int, help="rmnet_data0 每 MiB 单价，默认 1")
    group.add_argument("--ca-expensive-price", type=int, help="usb0 每 MiB 单价，默认 3")


def ca_configuration(args, case=None):
    """Resolve CLI defaults and optional per-case overrides in server units."""
    values = {}
    for key, default in CA_DEFAULTS.items():
        value = getattr(case, key, None)
        if value is None:
            value = getattr(args, key, None)
            if key == "ca_baseline_us" and getattr(args, "ca_baseline_seconds", None):
                value = int(seconds(args.ca_baseline_seconds).replace(".", ""))
        values[key] = default if value is None else value
    if not 0 < values["ca_baseline_us"] <= (2**64 - 1) // 200:
        raise ValueError("--ca-baseline-seconds 超出服务端范围")
    if not all(0 <= values[key] <= 100 for key in ("ca_slack_pct", "ca_alpha_pct")):
        raise ValueError("--ca-slack-pct 和 --ca-alpha-pct 必须在 0 到 100 之间")
    if not 0 < values["ca_cheap_price"] < values["ca_expensive_price"] < 2**32:
        raise ValueError("单价必须满足 0 < 低价 < 高价 ≤ 4294967295")
    return values


def ca_arguments(config):
    if not config:
        return []
    whole, micros = divmod(config["ca_baseline_us"], 1000000)
    result = ["--ca-baseline-seconds", f"{whole}.{micros:06d}"]
    for key in ("ca_slack_pct", "ca_alpha_pct", "ca_cheap_price", "ca_expensive_price"):
        result.extend(["--" + key.replace("_", "-"), str(config[key])])
    return result


def configuration(args, scheduler=None):
    value = getattr(args, "adaptive_warmup_seconds", None)
    if scheduler == "ca_adaptive" and value is None:
        value = "0.900000"
    applicable = scheduler is None or scheduler in ADAPTIVE_SCHEDULERS
    if value is None or not applicable:
        return dict(adaptive_warmup_seconds=None, adaptive_warmup_us=None,
                    warmup_mode="legacy_thresholds" if applicable else "not_applicable")
    canonical = seconds(str(value))
    whole, fraction = canonical.split(".")
    return dict(adaptive_warmup_seconds=canonical, adaptive_warmup_us=int(whole)*1000000+int(fraction),
                warmup_mode="fixed_duration")


def arguments(args, scheduler):
    value = configuration(args, scheduler)["adaptive_warmup_seconds"]
    return ["--adaptive-warmup-seconds", value] if value is not None else []


def _union_us(intervals, first, last):
    clipped = sorted((max(a, first), min(b, last)) for a, b in intervals
                     if a < last and b > first)
    total, end = 0, first
    for a, b in clipped:
        total += max(0, b-max(a, end))
        end = max(end, b)
    return total


def _aligned(row, manifest):
    info = manifest.get("endpoints", {}).get(row.get("endpoint"), {})
    anchor = info.get("best_clock_before", {})
    if (row.get("clock_domain") != "CLOCK_MONOTONIC" or not info.get("alignment_valid")
            or anchor.get("clock_domain") != "CLOCK_MONOTONIC"):
        return dict(aligned_controller_us=None, clock_uncertainty_us=None,
                    alignment_reason="missing_or_invalid_clock_calibration")
    uncertainty = info.get("clock_error_bound_us", anchor.get("uncertainty_us"))
    timestamp = row.get("actual_mono_us")
    keys = ("realtime_us", "monotonic_us", "controller_offset_us")
    if type(timestamp) is not int or any(type(anchor.get(k)) is not int for k in keys):
        return dict(aligned_controller_us=None, clock_uncertainty_us=None, alignment_reason="missing_clock_anchor")
    realtime = row.get("realtime_us")
    drift = info.get("clock_mapping_drift_us", 0)
    if type(realtime) is not int or abs(realtime-timestamp-anchor["realtime_us"]+anchor["monotonic_us"]) > max(100000, drift+10000):
        return dict(aligned_controller_us=None, clock_uncertainty_us=None, alignment_reason="clock_anchor_inconsistent")
    return dict(aligned_controller_us=timestamp+anchor["realtime_us"]-anchor["monotonic_us"]+anchor["controller_offset_us"],
                clock_uncertainty_us=uncertainty, alignment_reason=None)


def enrich(tables, records, manifest):
    """Keep missing data explicit; never reconstruct scheduler scores from samples."""
    tables.setdefault("adaptive_events", [])
    tables.setdefault("receiver_delivery", [])
    by_attempt = defaultdict(list)
    for row in records:
        by_attempt[row.get("attempt_id")].append(row)
    for tag, rows in by_attempt.items():
        meta = manifest.get("attempts", {}).get(tag, {})
        receiver = "board" if meta.get("direction") == "get" else "server"
        for row in rows:
            identity = dict(test_id=meta.get("case_id"), experiment_id=meta.get("experiment_id"))
            if row.get("sample_kind") in EVENTS:
                common = {k: v for k, v in row.items() if k != "paths"}
                common.update(identity)
                common.update(_aligned(row, manifest))
                for path in row.get("paths") or [None]:
                    event = dict(common)
                    if path is not None:
                        event.update(path)
                        event["role"] = ("unassigned" if not row.get("primary_valid") else
                            "primary" if path.get("path_id") == row.get("primary_path_id") else
                            "secondary" if path.get("path_id") == row.get("secondary_path_id") else "other")
                    tables["adaptive_events"].append(event)
            if (row.get("endpoint") == receiver and row.get("schema_family", "transport") == "transport"
                    and row.get("adaptive_metrics_revision") == 1):
                delivery = {k: row.get(k) for k in ("attempt_id", "conn_uid", "endpoint", "actual_mono_us",
                    "clock_domain", "sample_seq", "sample_kind", "body_received_bytes", "body_first_us", "body_last_us",
                    "body_period_hol_union_us", "body_period_sum_B_peak_bytes", "observer_valid", "checksum_valid")}
                delivery.update(identity)
                delivery.update(_aligned(row, manifest))
                delivery["body_bytes_basis"] = "unique_application_body_excluding_H3_framing"
                delivery["delivery_valid"] = (row.get("observer_valid", True) and row.get("checksum_valid", True)
                    and type(row.get("body_received_bytes")) is int and row["body_received_bytes"] >= 0)
                delivery["delivery_missing_reason"] = None if delivery["delivery_valid"] else "missing_counter_or_invalid_observation"
                tables["receiver_delivery"].append(delivery)

    # Path IDs below are shared MPQUIC protocol IDs, never array positions or NAT addresses.
    board_names = defaultdict(set)
    shared = set()
    for row in records:
        if (row.get("peer_path_id_namespace") == "quic_multipath_10_shared"
                and row.get("observer_valid", True) and row.get("checksum_valid", True)):
            shared.add((row.get("attempt_id"), row.get("endpoint")))
            if row.get("endpoint") == "board":
                for path in row.get("paths", []):
                    if path.get("interface_name") in ("rmnet_data0", "usb0"):
                        board_names[(row.get("attempt_id"), path.get("path_id"))].add(path["interface_name"])
    for table in ("path_windows", "adaptive_events"):
        for row in tables.get(table, []):
            tag = row.get("attempt_id")
            meta = manifest.get("attempts", {}).get(tag, {})
            row.update(test_id=meta.get("case_id"), experiment_id=meta.get("experiment_id"))
            interface = row.get("interface_name")
            basis = "local_interface"
            if interface not in ("rmnet_data0", "usb0"):
                names = board_names.get((tag, row.get("path_id")), set())
                if ((tag, "board") in shared and (tag, "server") in shared and len(names) == 1):
                    interface = next(iter(names))
                    basis = "paired_attempt_shared_MPQUIC_path_id"
                else:
                    interface, basis = None, "missing_or_ambiguous_physical_path_evidence"
            row["module"] = {"rmnet_data0": "5G1", "usb0": "5G2"}.get(interface, "UNKNOWN")
            row["mapping_basis"] = basis
            row["physical_interface_name"] = interface
            if row.get("scheduler_name") in ADAPTIVE_SCHEDULERS:
                missing = [field for field in SCORE_FIELDS if row.get(field) is None]
                row["adaptive_missing_fields"] = missing
                row["adaptive_missing_reason"] = "legacy_log_or_unavailable_path_state" if missing else None
                for field in missing:
                    row[field] = None
            row["block_checks_basis"] = "counts_of_checks_not_elapsed_time"

    for summary in tables.get("transfer_observability_summary", []):
        tag = summary["attempt_id"]
        meta = manifest.get("attempts", {}).get(tag, {})
        rows = by_attempt.get(tag, [])
        sender = summary.get("sender", "server" if meta.get("direction") == "get" else "board")
        sender_rows = [r for r in rows if r.get("endpoint") == sender]
        snapshots = [r for r in sender_rows if r.get("sample_kind") in ("warmup_start", "warmup_end", "primary_select", "primary_change")]
        ends = [r for r in snapshots if r.get("sample_kind") == "warmup_end"]
        final = max(ends, key=lambda r: r.get("actual_mono_us", 0), default={})
        if not final:
            final = max((r for r in sender_rows if r.get("warmup_end_us") is not None),
                        key=lambda r: r.get("actual_mono_us", 0), default={})
        summary.update(test_id=meta.get("case_id"), experiment_id=meta.get("experiment_id"), warmup_scope="connection")
        for field in ("warmup_mode", "warmup_config_us", "warmup_start_us", "warmup_end_us", "warmup_duration_us", "warmup_exit_reason", "warmup_completed"):
            summary[field] = final.get(field)
        summary["warmup_path_change_count"] = sum(r.get("sample_kind") == "path_state_change"
            and summary.get("warmup_start_us") is not None and summary.get("warmup_end_us") is not None
            and summary["warmup_start_us"] <= r.get("actual_mono_us", -1) <= summary["warmup_end_us"] for r in sender_rows)
        summary["warmup_snapshot_count"] = len(snapshots)
        summary["warmup_missing_reason"] = None if final else "no_warmup_end_in_this_transfer_legacy_log_or_reused_connection"
        summary["warmup_data_source"] = "boundary_event" if ends else "connection_state_snapshot" if final else None
        summary["warmup_paths"] = final.get("paths") or None
        summary["adaptive_snapshot_missing"] = [kind for kind in ("warmup_start", "warmup_end", "primary_select")
                                                 if not any(r.get("sample_kind") == kind for r in snapshots)]
        fct = meta.get("get_fct", {})
        summary["first_get_submit_us"] = fct.get("first_get_submit_us")
        summary["get_fct_us"] = fct.get("get_fct_us")
        summary["get_fct_metric"] = "first_get_submit_to_last_unique_body"
        summary["get_fct_missing_reason"] = None if fct.get("get_fct_us") is not None else "missing_GET_FCT_application_record"
        summary["source_file_bytes"] = meta.get("expected_bytes")
        summary["complete_task_us"] = summary.get("client_task_to_confirmation_us")
        summary["body_time_us"] = summary.get("receiver_body_fct_us")
        delivery = [r for r in tables["receiver_delivery"] if r.get("attempt_id") == tag]
        last = max(delivery, key=lambda r: r.get("actual_mono_us", 0), default={})
        first_body, last_body = summary.get("first_body_us"), summary.get("last_body_us")
        intervals = [(r["start_us"], r["end_us"]) for r in tables.get("rx_hol_episodes", [])
                     if r.get("attempt_id") == tag and type(r.get("start_us")) is int and type(r.get("end_us")) is int]
        summary["body_period_hol_union_us"] = (_union_us(intervals, first_body, last_body)
            if first_body is not None and last_body is not None else None)
        summary["body_period_hol_union_recomputed_us"] = summary["body_period_hol_union_us"]
        summary["body_period_hol_consistent"] = None
        if last.get("body_period_hol_union_us") is not None:
            summary["body_period_hol_consistent"] = last["body_period_hol_union_us"] == summary["body_period_hol_union_us"]
            summary["body_period_hol_union_us"] = last["body_period_hol_union_us"]
        expected_body = summary.get("body_received_bytes", meta.get("expected_bytes"))
        summary["delivery_total_consistent"] = (last.get("body_received_bytes") == expected_body
            if type(expected_body) is int and type(last.get("body_received_bytes")) is int else None)
        summary["body_period_sum_B_peak_bytes"] = last.get("body_period_sum_B_peak_bytes")
        summary["body_peak_missing_reason"] = None if last.get("body_period_sum_B_peak_bytes") is not None else "no_event_aggregated_body_period_peak"
        summary["delivery_curve_missing_reason"] = None if delivery else "legacy_log_has_only_per_stream_body_counters"
        summary["retrans_reinject_overlap"] = False if any(r.get("adaptive_metrics_revision") == 1 for r in sender_rows) else None
        path_groups = defaultdict(list)
        for row in tables.get("path_windows", []):
            if row.get("attempt_id") == tag and row.get("endpoint") == sender:
                path_groups[(row.get("conn_uid"), row.get("path_id"), row.get("mapping_generation"))].append(row)
        totals = defaultdict(int)
        secondary, total, valid_intervals = 0, 0, 0
        for values in path_groups.values():
            values.sort(key=lambda r: (r.get("actual_mono_us", 0), r.get("sample_seq", 0)))
            for a, b in zip(values, values[1:]):
                if not (a.get("observer_valid", True) and b.get("observer_valid", True)
                        and a.get("checksum_valid", True) and b.get("checksum_valid", True)):
                    continue
                for field in ("stream_data_sent_bytes", "stream_data_retrans_bytes", "stream_data_reinject_bytes"):
                    if type(a.get(field)) is int and type(b.get(field)) is int and b[field] >= a[field]:
                        totals[field] += b[field]-a[field]
                if (type(a.get("stream_data_sent_bytes")) is int and type(b.get("stream_data_sent_bytes")) is int
                        and b["stream_data_sent_bytes"] >= a["stream_data_sent_bytes"] and a.get("role") in ("primary", "secondary")
                        and (a.get("role_epoch") == b.get("role_epoch") or b.get("sample_kind") == "role_change")):
                    delta = b["stream_data_sent_bytes"]-a["stream_data_sent_bytes"]
                    total += delta
                    secondary += delta if a["role"] == "secondary" else 0
                    valid_intervals += 1
        summary["actual_secondary_stream_data_share"] = secondary/total if total else None
        summary["secondary_stream_share_valid_intervals"] = valid_intervals
        for field in ("stream_data_sent_bytes", "stream_data_retrans_bytes", "stream_data_reinject_bytes"):
            summary["transfer_"+field] = totals.get(field)
        summary["stream_repetition_overhead_share"] = ((totals["stream_data_retrans_bytes"]+totals["stream_data_reinject_bytes"])
            / totals["stream_data_sent_bytes"] if totals.get("stream_data_sent_bytes") else None)
        sender_versions = {r.get("adaptive_metrics_revision") for r in sender_rows if r.get("schema_family", "transport") == "transport"}
        summary["adaptive_metrics_revision"] = 1 if 1 in sender_versions else None
        summary["adaptive_observation_missing"] = []
        if 1 not in sender_versions:
            summary["adaptive_observation_missing"].append("sender_adaptive_metrics_revision_1")
        if not delivery or not all(r.get("delivery_valid") for r in delivery):
            summary["adaptive_observation_missing"].append("valid_receiver_delivery_curve")
        if summary["delivery_total_consistent"] is False:
            summary["adaptive_observation_missing"].append("delivery_total_mismatch")
        if summary["body_period_hol_consistent"] is False:
            summary["adaptive_observation_missing"].append("body_period_hol_union_mismatch")
        if summary["get_fct_us"] is None and meta.get("direction") == "get":
            summary["adaptive_observation_missing"].append("get_fct_application_record")
        adaptive_sender = meta.get("scheduler") in ADAPTIVE_SCHEDULERS or any(
            r.get("scheduler_name") in ADAPTIVE_SCHEDULERS for r in sender_rows)
        if adaptive_sender and meta.get("mode") == "agg":
            if not final:
                summary["adaptive_observation_missing"].append("warmup_end_or_connection_state")
            if ends:
                summary["adaptive_observation_missing"].extend("boundary_"+kind for kind in summary["adaptive_snapshot_missing"])
            for path in final.get("paths", []):
                if any(path.get(field) is None for field in SCORE_FIELDS):
                    summary["adaptive_observation_missing"].append("path_score_components")
                if path.get("warmup_feedback_valid") is not True:
                    summary["adaptive_observation_missing"].append("warmup_feedback_baseline")
            sender_paths = [r for r in tables.get("path_windows", []) if r.get("attempt_id") == tag and r.get("endpoint") == sender]
            if any(r.get("module") == "UNKNOWN" for r in sender_paths):
                summary["adaptive_observation_missing"].append("physical_path_mapping")
        summary["adaptive_observation_missing"] = list(dict.fromkeys(summary["adaptive_observation_missing"]))
        summary["adaptive_observation_complete"] = not summary["adaptive_observation_missing"] and bool(summary.get("observation_valid"))
    for values in tables.values():
        for row in values:
            meta = manifest.get("attempts", {}).get(row.get("attempt_id"), {})
            row.update(test_id=meta.get("case_id"), experiment_id=meta.get("experiment_id"),
                       attempt_number=meta.get("attempt_number"), configured_warmup_us=meta.get("adaptive_warmup_us"))
    return tables
