"""Options and artifact collection for the Adaptive and QUOTA GET senders."""
import hashlib
import json
import math
import posixpath
import shlex
from pathlib import Path

DEFAULT_MODE = "enforce"
Q1_SCHEDULER = "adaptive-q1"
QUOTA_SCHEDULER = "quota"
QUEUE_SCHEDULERS = (Q1_SCHEDULER, QUOTA_SCHEDULER)
ARRIVAL_SCHEDULERS = (*QUEUE_SCHEDULERS, "adaptive-q2")
DEFAULT_Q1_US = 10000

DEFAULTS = dict(predict_horizon_us=20000, max_defer_episode_us=5000,
    max_defer_stream_us=20000, recheck_interval_us=1000, gain_margin_floor_us=2000,
    gain_margin_rtt_ratio=0.10, min_valid_rate_samples=8, rate_sample_capacity=16,
    ack_batch_capacity=16, min_ack_batches=4, max_sim_events_per_path=64,
    max_waiting_streams=16, schedule_scan_budget=256, prediction_log_limit_per_s=100)


def add_arguments(parser):
    parser.add_argument("--adaptive-q1-us", type=int, default=None,
                        help="Queue horizon in microseconds for adaptive-q1 (default: 10000)")
    parser.add_argument("--quota-us", type=int, default=None,
                        help="Queue horizon in microseconds for quota (default: 10000)")
    parser.add_argument("--adaptive-arrival-mode", choices=("off", "shadow", "enforce"), default=DEFAULT_MODE,
                        help="adaptive-q2 GET sender mode (default: enforce); off/shadow remain available")
    parser.add_argument("--adaptive-arrival-option", action="append", default=[], metavar="KEY=VALUE",
                        help="Override an arrival v1 field; repeat for multiple fields")


def configuration(args):
    q1_us = getattr(args, "adaptive_q1_us", None)
    quota_us = getattr(args, "quota_us", None)
    for scheduler, horizon in ((Q1_SCHEDULER, q1_us), (QUOTA_SCHEDULER, quota_us)):
        if horizon is not None and not 0 < horizon <= 0xFFFFFFFF:
            raise ValueError(f"{scheduler} horizon must be between 1 and 4294967295 us")
    result = dict(DEFAULTS)
    for item in getattr(args, "adaptive_arrival_option", []):
        key, sep, value = item.partition("=")
        if not sep or key not in DEFAULTS:
            raise ValueError("Unknown adaptive arrival option: " + item)
        result[key] = float(value) if key == "gain_margin_rtt_ratio" else int(value)
    if any(not math.isfinite(v) or v < 0 for v in result.values()):
        raise ValueError("Arrival values must be finite and nonnegative")
    c = result
    valid = (0 < c["max_defer_episode_us"] <= c["predict_horizon_us"] <= 1000000
        and c["max_defer_stream_us"] > 0 and c["recheck_interval_us"] > 0
        and 2 <= c["min_valid_rate_samples"] <= c["rate_sample_capacity"] <= 16
        and 4 <= c["min_ack_batches"] <= c["ack_batch_capacity"] <= 16
        and 0 < c["max_sim_events_per_path"] <= 4096 and 0 < c["max_waiting_streams"] <= 16
        and c["max_waiting_streams"] < c["schedule_scan_budget"] <= 65536
        and c["gain_margin_rtt_ratio"] <= 10
        and all(v <= 0xFFFFFFFF for k, v in c.items() if k != "gain_margin_rtt_ratio"))
    if not valid:
        raise ValueError("Invalid adaptive arrival v1 limits")
    return dict(result, mode=getattr(args, "adaptive_arrival_mode", DEFAULT_MODE),
                model_version="arrival_proxy_v1", schema_version=1,
                q1_queue_us=DEFAULT_Q1_US if q1_us is None else q1_us,
                quota_queue_us=DEFAULT_Q1_US if quota_us is None else quota_us)


def resolved_scheduler(scheduler):
    return "adaptive-q2" if scheduler == Q1_SCHEDULER else scheduler


def server_environment(args, scheduler):
    horizon = configuration(args)["q1_queue_us"] if scheduler == Q1_SCHEDULER else 0
    if scheduler == QUOTA_SCHEDULER:
        return f"XQC_QUOTA_US={configuration(args)['quota_queue_us']} XQC_ADAPTIVE_Q1_US=0 "
    return f"XQC_ADAPTIVE_Q1_US={horizon} "


def server_mode(args, scheduler):
    return configuration(args)["mode"] if scheduler == "adaptive-q2" else "off"


def directory(state_dir):
    return posixpath.join(state_dir, "adaptive_arrival")


def server_arguments(args, scheduler, state_dir):
    if scheduler not in ARRIVAL_SCHEDULERS:
        return ""
    config = configuration(args)
    argv = ["--adaptive-arrival-mode", server_mode(args, scheduler), "--adaptive-arrival-output-prefix",
            posixpath.join(directory(state_dir), "events")]
    if scheduler != QUOTA_SCHEDULER:
        for key in DEFAULTS:
            argv += ["--adaptive-arrival-" + key.replace("_", "-"), str(config[key])]
    return " ".join(shlex.quote(s) for s in argv) + " "


def collect(remote, state_dir, log_root, *, expected_q1=None, expected_quota=None):
    """Called only after confirmed server stop, independently of P0 being enabled."""
    remote_dir = directory(state_dir)
    q = shlex.quote
    listing = remote.run("if test -d " + q(remote_dir) + "; then find " + q(remote_dir)
                         + " -maxdepth 1 -type f -print; fi", timeout_s=15)
    if listing.exit_code or listing.timed_out or listing.truncated:
        raise OSError("Cannot enumerate adaptive arrival artifacts; remote files retained")
    local_dir = Path(log_root) / "adaptive_arrival"
    sources = listing.output.splitlines()
    is_quota = expected_quota is not None
    expected_us = expected_quota if is_quota else expected_q1
    expected_variant = QUOTA_SCHEDULER if is_quota else Q1_SCHEDULER
    queue_field = "quota_queue_us" if is_quota else "q1_queue_us"
    if not sources and expected_us is None:
        return
    local_dir.mkdir(parents=True, exist_ok=True)
    manifest_file = local_dir / "manifest.json"
    manifest = json.loads(manifest_file.read_text(encoding="utf-8")) if manifest_file.exists() else {"files": {}}
    connections = {}
    malformed_configs = 0
    for source in sources:
        if posixpath.dirname(source) != remote_dir:
            raise OSError("Unexpected arrival artifact path: " + source)
        destination = local_dir / posixpath.basename(source)
        remote.download(source, destination)
        digest = hashlib.sha256(destination.read_bytes()).hexdigest()
        check = remote.run("sha256sum -- " + q(source), timeout_s=15)
        if check.exit_code or check.timed_out or check.truncated or not check.output.split() or check.output.split()[0] != digest:
            raise OSError("Arrival SHA256 mismatch; remote retained: " + source)
        if expected_us is not None and ".transport." in destination.name:
            with destination.open(encoding="utf-8") as stream:
                for line in stream:
                    config = '"event":"config"' in line
                    summary = is_quota and '"event":"summary"' in line
                    if not config and not summary and '"event":"stream_bind"' not in line:
                        continue
                    try:
                        record = json.loads(line)
                    except ValueError:
                        malformed_configs += config
                        continue
                    entry = connections.setdefault(str(record.get("conn_uid")), {
                        "transfer_ids": set(), "observed": set(),
                    })
                    if config:
                        entry["observed"].add((record.get("scheduler_variant"), record.get("mode"),
                                               record.get(queue_field)))
                    elif summary:
                        entry["summary"] = {key: value for key, value in record.items() if key.startswith("quota_")}
                    elif record.get("transfer_id"):
                        entry["transfer_ids"].add(record["transfer_id"])
        manifest["files"][source] = dict(local_path=destination.name, sha256=digest,
            size=destination.stat().st_size, incomplete=source.endswith(".active"))
        manifest_file.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
        removed = remote.run("rm -- " + q(source), timeout_s=15)
        if removed.exit_code or removed.timed_out:
            raise OSError("Could not retire archived arrival artifact: " + source)
    if expected_us is not None:
        expected = {(expected_variant, "off", expected_us)}
        checks = []
        for uid, entry in connections.items():
            observed = entry["observed"]
            status = "verified" if observed == expected else "conflict" if observed else "missing"
            check = {"conn_uid": uid, "transfer_ids": sorted(entry["transfer_ids"]), "status": status}
            if is_quota:
                check["summary"] = entry.get("summary")
            checks.append(check)
        statuses = {entry["status"] for entry in checks}
        status = ("conflict" if malformed_configs or "conflict" in statuses
                  else "verified" if statuses == {"verified"} else "missing")
        check_key = "quota_config_checks" if is_quota else "q1_config_checks"
        manifest.setdefault(check_key, []).append({
            "expected_queue_us": expected_us, "status": status, "connections": checks,
            "files": [posixpath.basename(p) for p in sources],
        })
        manifest_file.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    remote.run("rmdir -- " + q(remote_dir), timeout_s=15)
