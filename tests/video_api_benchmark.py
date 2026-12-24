"""Run POST video experiments on a Linux board and server over SSH."""
from __future__ import annotations

import argparse
import math
import csv
import ipaddress
import json
import os
import re
import shlex
import statistics
import sys
import time
import uuid
from datetime import datetime
from pathlib import Path

import stream_api_benchmark as stream

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import video_metrics

SCHEDULERS = ("adaptive", "original_minrtt", "blest", "ecf", "damps", "cadamps")
DEADLINE_SCHEDULERS = ("damps", "cadamps")
PROFILES = ("1080p", "2k", "4k")
FILES = {
    "client": ("client_result.json", "frame_send.csv", "stream_metrics.csv", "path_metrics.csv"),
    "server": ("result.json", "frame_receive.csv", "frame_play.csv", "buffer.csv",
               "stall_events.csv", "reorder.json"),
}
q = shlex.quote


def parse_args(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    action = p.add_mutually_exclusive_group()
    action.add_argument("--run", action="store_true", help="connect and run the planned transfers")
    action.add_argument("--check", action="store_true", help="only check remote prerequisites")
    action.add_argument("--dry-run", action="store_true", help="print plan without SSH (default)")
    for role, host, directory in [("board", stream.DEFAULT_BOARD_SSH_HOST, stream.DEFAULT_BOARD_DIR),
                                  ("server", stream.DEFAULT_SERVER_SSH_HOST, stream.DEFAULT_SERVER_DIR)]:
        p.add_argument(f"--{role}-ssh-host", default=host)
        p.add_argument(f"--{role}-ssh-user", default="root")
        p.add_argument(f"--{role}-ssh-port", type=int, default=22)
        p.add_argument(f"--{role}-ssh-key")
        p.add_argument(f"--{role}-dir", default=directory)
    p.add_argument("--quic-host", type=ipaddress.IPv4Address, default=stream.DEFAULT_QUIC_HOST)
    p.add_argument("--quic-port", type=int, default=18470)
    p.add_argument("--server-bind", type=ipaddress.IPv4Address, default="0.0.0.0")
    p.add_argument("--video-dir", default="./video")
    p.add_argument("profiles", nargs="*", type=str.lower, metavar="PROFILE",
                   help="1080p, 2k or 4k in run order (shortcut defaults to all schedulers)")
    p.add_argument("--resolutions", nargs="+", type=str.lower, choices=PROFILES,
                   help="finish all iterations of each resolution in the supplied order")
    p.add_argument("--schedulers", nargs="+", choices=SCHEDULERS)
    p.add_argument("--drop-policy", choices=("off", "expired", "predictive"), default="expired")
    p.add_argument("--prediction-ms", type=int)
    p.add_argument("--damps-feedback", choices=("estimate", "timestamp"), default="estimate")
    p.add_argument("--cadamps-solver", choices=("integer", "lp"), default="integer")
    p.add_argument("--scheduler-seed", type=int)
    p.add_argument("--deadline-mode", choices=("packet", "frame", "random"))
    p.add_argument("--frame-deadline-ms", type=int, help="planned frame time + 1..10000 ms (default 200)")
    p.add_argument("--damps-edf", action="store_true", help="stable EDF for DaMPS/CaDaMPS")
    p.add_argument("--damps-queue-size", type=int, help="EDF lookahead in packets (1..12)")
    p.add_argument("--damps-batch-size", type=int, help="packets per solve (1..6)")
    p.add_argument("--modes", nargs="+", choices=stream.MODE_INTERFACES, default=["agg"])
    p.add_argument("--output", type=Path, help="new local result directory")
    p.add_argument("--cadamps-budget", type=float, default=10.0,
                   help="CaDaMPS relative price budget per batch of up to six packets")
    p.add_argument("--price", action="append", default=[], metavar="IFACE=COST_PER_MIB")
    p.add_argument("--effective-share-pct", type=float, default=1.0,
                   help="minimum share on each interface for effective dual use (default 1%%)")
    limits = {
        "max-backlog-ms": (500, 1, 10000), "damps-deadline-ms": (50, 1, 10000),
        "iterations": (1, 1, 1000), "retries": (0, 0, 10), "duration": (180, 1, 86400),
        "cooldown-s": (2, 0, 3600), "ready-timeout-s": (15, 1, 600),
        "drain-timeout-s": (120, 1, 3600), "queue-frames": (30, 1, 300),
        "buffer-ms": (500, 1, 30000), "resume-ms": (200, 1, 30000),
        "stall-ms": (100, 1, 65535), "max-buffer-ms": (3000, 1, 30000),
        "clock-limit-us": (5000, 1, 1000000),
    }
    for name, (default, _, _) in limits.items():
        p.add_argument("--"+name, type=int, default=default)
    a = p.parse_args(argv)
    if a.profiles and a.resolutions:
        p.error("use either positional profiles or --resolutions")
    if any(profile not in PROFILES for profile in a.profiles):
        p.error("profiles must be 1080p, 2k or 4k")
    a.resolutions = a.profiles or a.resolutions or ["1080p"]
    if a.schedulers is None:
        a.schedulers = list(SCHEDULERS) if a.profiles else ["adaptive"]
    del a.profiles
    if a.deadline_mode is None:
        a.deadline_mode = "frame" if a.frame_deadline_ms is not None else "packet"
    if a.frame_deadline_ms is not None and (
            a.deadline_mode != "frame" or not 1 <= a.frame_deadline_ms <= 10000):
        p.error("--frame-deadline-ms requires frame mode and 1..10000 ms")
    if a.deadline_mode == "frame" and a.frame_deadline_ms is None:
        a.frame_deadline_ms = 200
    if a.drop_policy == "predictive":
        if a.prediction_ms is None:
            a.prediction_ms = a.frame_deadline_ms or 200
        if not 1 <= a.prediction_ms <= 10000:
            p.error("--prediction-ms must be 1..10000")
    elif a.prediction_ms is not None:
        p.error("--prediction-ms requires predictive mode")
    if a.cadamps_solver == "lp":
        if "agg" not in a.modes or "cadamps" not in a.schedulers:
            p.error("LP requires an agg CaDaMPS case")
        if a.scheduler_seed is None:
            a.scheduler_seed = 42
        if not 1 <= a.scheduler_seed <= 4294967295:
            p.error("invalid LP seed")
    elif a.scheduler_seed is not None:
        p.error("--scheduler-seed requires LP")
    if a.damps_queue_size is not None and not a.damps_edf:
        p.error("--damps-queue-size requires --damps-edf")
    if (a.damps_edf or a.deadline_mode != "packet" or a.damps_feedback == "timestamp"
            or a.damps_batch_size is not None) and (
            "agg" not in a.modes or not any(s in DEADLINE_SCHEDULERS for s in a.schedulers)):
        p.error("deadline modes and EDF require an agg DaMPS or CaDaMPS case")
    if a.damps_queue_size is None:
        a.damps_queue_size = 12 if a.damps_edf else 0
    if a.damps_batch_size is None:
        a.damps_batch_size = 6
    if not 1 <= a.damps_batch_size <= 6 or a.damps_edf and not a.damps_batch_size <= a.damps_queue_size <= 12:
        p.error("require 1 <= batch <= 6 and batch <= EDF queue <= 12")
    a.evaluation_ms = a.frame_deadline_ms or a.prediction_ms or 200
    for name, (_, low, high) in limits.items():
        if not low <= getattr(a, name.replace("-", "_")) <= high:
            p.error(f"--{name} must be in [{low}, {high}]")
    if not all(1 <= x <= 65535 for x in (a.quic_port, a.board_ssh_port, a.server_ssh_port)):
        p.error("invalid port")
    if not 0 < a.effective_share_pct <= 50:
        p.error("--effective-share-pct must be in (0, 50]")
    if max(a.buffer_ms, a.resume_ms) > a.max_buffer_ms:
        p.error("startup and resume buffers must fit max-buffer-ms")
    if any(len(set(xs)) != len(xs) for xs in (a.resolutions, a.schedulers, a.modes)):
        p.error("duplicate experiment dimension")
    if not a.video_dir or not all(d.startswith("/") for d in (a.board_dir, a.server_dir)):
        p.error("provide absolute remote working directories and a nonempty video directory")
    try:
        a.prices = video_metrics.parse_prices(a.price)
    except ValueError as e:
        p.error(str(e))
    if not 0 < a.cadamps_budget <= 6000000:
        p.error("invalid CaDaMPS budget")
    if "cadamps" in a.schedulers and "agg" in a.modes:
        if not a.prices:
            a.prices = {"rmnet_data0": 1.0, "usb0": 3.0}
        if set(a.prices) != set(stream.MODE_INTERFACES["agg"]) or max(a.prices.values()) > 1000000:
            p.error("CaDaMPS requires --price for both rmnet_data0 and usb0 (0..1000000)")
    return a


def plan(a):
    for profile in a.resolutions:
        # Restart the scheduler rotation for each resolution.
        for i in range(a.iterations):
            k = i % len(a.schedulers)
            for mode in a.modes:
                schedulers = a.schedulers[k:] + a.schedulers[:k] if mode == "agg" else ["adaptive"]
                for scheduler in schedulers:
                    yield dict(iteration=i+1, resolution=profile, mode=mode, scheduler=scheduler)


def commands(a, case, token):
    server = ["./netins_udp_video_server", "--bind", a.server_bind, "--port", a.quic_port,
              "--buffer-ms", a.buffer_ms, "--resume-ms", a.resume_ms, "--stall-ms", a.stall_ms,
              "--max-buffer-ms", a.max_buffer_ms, "--timeout-ms", (a.duration+a.drain_timeout_s)*1000]
    client = ["./netins_udp_video_client", "--server", a.quic_host, "--port", a.quic_port,
              "--resolution", case["resolution"], "--duration", a.duration, "--loop",
              "--scheduler", case["scheduler"], "--video-dir", a.video_dir,
              "--max-backlog-ms", a.max_backlog_ms, "--queue-frames", a.queue_frames, "--timeout-ms", a.drain_timeout_s*1000]
    if case["scheduler"] == "cadamps":
        if a.cadamps_solver == "lp":
            client.extend(["--cadamps-solver", "lp", "--scheduler-seed", a.scheduler_seed])
        client.extend(["--cadamps-budget", a.cadamps_budget])
        for name in stream.MODE_INTERFACES["agg"]:
            client.extend(["--price", f"{name}={a.prices[name]}"])
    if case["scheduler"] in DEADLINE_SCHEDULERS:
        if a.damps_feedback == "timestamp":
            client.extend(["--damps-feedback", "timestamp", "--clock-limit-us", a.clock_limit_us])
        client.extend(["--damps-deadline-ms", a.damps_deadline_ms])
        if a.deadline_mode != "packet":
            client.extend(["--deadline-mode", a.deadline_mode])
        if a.frame_deadline_ms:
            client.extend(["--frame-deadline-ms", a.frame_deadline_ms])
        client.extend(["--damps-batch-size", a.damps_batch_size])
        if a.damps_edf:
            client.extend(["--damps-edf", "--damps-queue-size", a.damps_queue_size])
    if a.drop_policy != "expired":
        client.extend(["--drop-policy", a.drop_policy])
        if a.prediction_ms:
            client.extend(["--prediction-ms", a.prediction_ms])
    for name in stream.MODE_INTERFACES[case["mode"]]:
        client.extend(["--interface", name])
    return {role: shlex.join(list(map(str, cmd)) + ["--output", token+"-"+role+"/logs"])
            for role, cmd in (("server", server), ("client", client))}


def remote_for(a, role):
    prefix = "board" if role == "client" else "server"
    def arg(key):
        return getattr(a, prefix+"_ssh_"+key)
    return stream.SSHRemote(arg("host"), arg("user"),
                            os.getenv("MINI_BENCH_"+prefix.upper()+"_PASSWORD"),
                            arg("key"), arg("port"), True, prefix)


def checked(remote, directory, script, timeout=15):
    if not remote.is_connected():
        remote.connect()
    result = remote.run(f"cd -- {q(directory)} && bash -c {q(script)}", timeout_s=timeout)
    if result.exit_code or result.timed_out:
        raise RuntimeError(f"{remote.label} exit={result.exit_code} {result.diagnostic_output[-800:]}")
    return result.output.strip()


def preflight(a, remotes, dirs):
    for role, remote in remotes.items():
        exe = "./netins_udp_video_"+role
        checks = ["set -e", "test -w .", "command -v nohup >/dev/null", "command -v grep >/dev/null",
                  f"test -x {exe} || {{ echo 'missing {exe}' >&2; exit 1; }}",
                  f"{exe} --help >/dev/null 2>&1"]
        if role == "server":
            checks.append(f"{exe} --help 2>&1 | grep -q -- 'stream-packets-v1' || "
                          "{ echo 'update video server for packet metrics' >&2; exit 1; }")
        if role == "client":
            checks.append(f"{exe} --help 2>&1 | grep -q -- '--damps-batch-size' || "
                          "{ echo 'update video client for packet metrics' >&2; exit 1; }")
            if "agg" in a.modes and "cadamps" in a.schedulers:
                checks.append(f"{exe} --help 2>&1 | grep -q -- '--cadamps-budget' || "
                              "{ echo 'client lacks CaDaMPS support' >&2; exit 1; }")
            if "agg" in a.modes and any(s in a.schedulers for s in DEADLINE_SCHEDULERS):
                checks.append(f"{exe} --help 2>&1 | grep -q -- 'damps-stats-v2' || "
                              "{ echo 'update video client for corrected scheduler metrics' >&2; exit 1; }")
                checks.append(f"{exe} --help 2>&1 | grep -q -- '--damps-deadline-ms' || "
                              "{ echo 'client lacks DaMPS support' >&2; exit 1; }")
            for option, enabled in (("--deadline-mode", a.deadline_mode != "packet"),
                                    ("--damps-edf", a.damps_edf),
                                    ("--drop-policy", a.drop_policy != "expired"),
                                    ("--cadamps-solver", a.cadamps_solver == "lp"),
                                    ("--damps-feedback", a.damps_feedback == "timestamp")):
                if enabled:
                    checks.append(f"{exe} --help 2>&1 | grep -q -- '{option}' || "
                                  f"{{ echo 'client lacks {option}' >&2; exit 1; }}")
            for profile in a.resolutions:
                for ext in ("idx", "ts"):
                    path = q(f"{a.video_dir}/{profile}.{ext}")
                    checks.append(f"test -s {path} && test -r {path} || {{ echo missing {path} >&2; exit 1; }}")
            for name in sorted({iface for m in a.modes for iface in stream.MODE_INTERFACES[m]}):
                checks.append(f"ip -o -4 addr show dev {q(name)} | grep -q ' inet ' || "
                              f"{{ echo 'no IPv4 on {name}' >&2; exit 1; }}")
        checked(remote, dirs[role], "\n".join(checks), 30)
        # Some board SSH daemons have no SFTP subsystem. Detect that before POST.
        try:
            with remote.client.open_sftp() as sftp:
                sftp.get_channel().settimeout(15)
                sftp.stat(dirs[role])
        except Exception as e:
            raise RuntimeError(f"{role} SFTP preflight: {e}") from e


# A watchdog per SSH launch also bounds experiments if the controller disconnects.
# Only this shell's child is signalled, never other sessions using the same binary.
WATCHDOG = r"""
state=$1
limit=$2
shift 2
"$@" &
child=$!
SECONDS=0
while kill -0 "$child" 2>/dev/null; do
    if [[ -e "$state/stop" || $SECONDS -ge $limit ]]; then
        kill -TERM "$child" 2>/dev/null
        sleep 1
        kill -KILL "$child" 2>/dev/null
        wait "$child" 2>/dev/null
        echo 124 > "$state/status.tmp"
        mv "$state/status.tmp" "$state/status"
        exit 124
    fi
    sleep 0.5
done
wait "$child"
rc=$?
echo "$rc" > "$state/status.tmp"
mv "$state/status.tmp" "$state/status"
exit "$rc"
"""


def launch(remote, directory, state, cmd, limit):
    checked(remote, directory, f"""umask 077
mkdir {state} || exit 1
nohup bash -c {q(WATCHDOG)} video {state} {limit} {cmd} >{state}/console.log 2>&1 </dev/null &
""")


def status(remote, directory, state):
    result = checked(remote, directory, f"""if test -f {state}/status; then cat {state}/status
elif grep -q '^\\[video_ready\\] ' {state}/console.log; then echo ready
else echo running; fi""")
    if result in ("running", "ready"):
        return result
    if result.isdigit():
        return int(result)
    raise RuntimeError(f"unexpected {remote.label} status {result!r}")


def stop(remote, directory, state):
    checked(remote, directory, f"""test -d {state} || exit 0
touch {state}/stop || exit 1
for i in {{1..12}}; do test -f {state}/status && exit 0; sleep 0.5; done
exit 1""")

def transfer(a, remotes, dirs, token, cmds, folder):
    active, launched, errors = set(), [], []
    states = {role: token+"-"+role for role in remotes}
    budget = a.duration + a.drain_timeout_s

    def args(role):
        return remotes[role], dirs[role], states[role]

    def start(role, limit):
        active.add(role)
        launched.append(role)
        launch(*args(role), cmds[role], limit)

    def poll(role):
        rc = status(*args(role))
        if isinstance(rc, int):
            active.remove(role)
            if rc:
                raise RuntimeError(f"{role} exited {rc}")
        return rc

    try:
        start("server", budget+a.ready_timeout_s+10)
        deadline = time.monotonic()+a.ready_timeout_s
        while True:
            rc = poll("server")
            if rc == "ready":
                break
            if rc == 0:
                raise RuntimeError("server exited before ready")
            if time.monotonic() >= deadline:
                raise TimeoutError("server readiness timeout")
            time.sleep(.25)
        start("client", budget)
        deadline = time.monotonic()+budget+5
        while active:
            for role in sorted(active):
                poll(role)
            if active:
                if time.monotonic() >= deadline:
                    raise TimeoutError("transfer timeout")
                time.sleep(min(3, max(.5, a.duration/30)))
    except Exception as e:
        errors.append(str(e))
    finally:
        for role in sorted(active):
            try:
                stop(*args(role))
            except Exception as e:
                errors.append(f"{role} stop: {e}")
        for role in launched:
            remote, directory, state = args(role)
            target = folder / role
            target.mkdir()
            for name in ("console.log", "status", "logs/endpoint.csv",
                         *("logs/"+f for f in FILES[role])):
                try:
                    if not remote.is_connected():
                        remote.connect()
                    remote.download(f"{directory}/{state}/{name}", target / Path(name).name)
                except Exception as e:
                    errors.append(f"{role} {name}: {e}")
                    if not remote.is_connected():
                        break
    if errors:
        raise RuntimeError("; ".join(errors))
    for role in remotes:
        log = (folder/role/"console.log").read_text(encoding="utf8", errors="replace")
        marker = "[video_result] " + ("role=server " if role == "server" else "") + "success=1 "
        if not any(line.startswith(marker) for line in log.splitlines()):
            raise ValueError(f"{role} success marker missing")


def classify_paths(network, mode, threshold):
    # Count raw bytes across all path IDs of the same NIC before rounding.
    totals = {}
    for path in network["paths"]:
        iface = path["interface"]
        totals[iface] = totals.get(iface, 0) + path["stream_packet_bytes"]
    total = sum(totals.values())
    known = bool(network["complete"] and total)
    expected = set(stream.MODE_INTERFACES[mode])
    used = {k for k, v in totals.items() if v > 0}
    matched = known and used == expected
    active = network.get("active_interface_sets")
    available = None if active is None else any(expected <= set(s) for s in active)
    dual = matched if known and mode == "agg" else None
    effective = None if dual is None else dual and all(
        100 * totals[name] >= threshold * total for name in expected)
    def pct(name):
        return round(100 * totals.get(name, 0)/total, 4) if known else None
    return dict(paths_match=matched, paths_complete=known, active_together=available,
                dual_used=dual, effective_dual=effective, rmnet_pct=pct("rmnet_data0"),
                usb_pct=pct("usb0"))


def damps_diagnostics(log, deadline_ms):
    # Verify that the transport actually scheduled data with the requested policy.
    matches = re.findall(r"\[damps\] deadline_ms=(\d+) batches=(\d+) scheduled=(\d+) "
                         r"fallback=(\d+) sampled=(\d+) (?:estimated_)?on_time=(\d+)", log)
    if len(matches) != 1:
        raise ValueError("missing or ambiguous DaMPS transport summary")
    ms, batches, scheduled, fallback, sampled, met = map(int, matches[0])
    if ms != deadline_ms or not batches or not scheduled or fallback > scheduled or met > sampled:
        raise ValueError("invalid DaMPS transport summary or deadline")
    return dict(damps_batches=batches, damps_scheduled=scheduled, damps_fallback=fallback,
                damps_sampled=sampled, damps_on_time=met)


def cadamps_diagnostics(log, a):
    records = re.findall(r"\[cadamps\] ([^\r\n]*)", log)
    if len(records) != 1:
        raise ValueError("missing or ambiguous CaDaMPS transport summary")
    fields = dict(item.split("=", 1) for item in records[0].split())
    row = damps_diagnostics("[damps] " + records[0], a.damps_deadline_ms)
    prices = [float(fields["price0"]), float(fields["price1"])]
    if (prices != [a.prices[n] for n in stream.MODE_INTERFACES["agg"]]
            or float(fields["budget"]) != a.cadamps_budget or int(fields["unmapped"])):
        raise ValueError("CaDaMPS path prices, binding or budget mismatch")
    row.update(cadamps_deferred=int(fields["deferred"]), cadamps_over_budget=int(fields["over_budget"]),
               cadamps_slot_cost=float(fields["slot_cost"]), cadamps_excess=float(fields["excess"]))
    return row


def feedback_source(actual, estimated):
    if actual:
        return "mixed" if estimated else "timestamp"
    return "estimate" if estimated else "none"


def experiment_diagnostics(log, a, scheduler):
    row = {}
    if a.damps_feedback == "timestamp":
        rx = re.findall(r"\[damps_rx\] actual=(\d+) estimated=(\d+) uncertain=(\d+) unavailable=(\d+)", log)
        if len(rx) != 1:
            raise ValueError("missing or duplicate timestamp diagnostics")
        actual, estimated, uncertain, unavailable = map(int, rx[0])
        if estimated > unavailable:
            raise ValueError("invalid feedback counters")
        total = actual + uncertain + unavailable
        row.update(rx_actual=actual, rx_estimated=estimated, rx_uncertain=uncertain,
                   rx_unavailable=unavailable, rx_coverage=actual / total if total else None,
                   feedback_used=feedback_source(actual, estimated))
    if scheduler == "cadamps" and a.cadamps_solver == "lp":
        lp = re.findall(r"\[cadamps_lp\] solves=(\d+) failed=(\d+) draws=(\d+) solve_us=(\d+)", log)
        if len(lp) != 1 or not int(lp[0][0]) or int(lp[0][1]):
            raise ValueError("LP did not run cleanly")
        row.update(zip(("lp_solves", "lp_failed", "lp_draws", "lp_solve_us"), map(int, lp[0])))
    return row


def scheduler_metrics(log, a, row):
    """Use actual decisions, not the number of solver slots including replans."""
    lines = re.findall(r"\[damps_stats\] ([^\r\n]+)", log)
    if len(lines) != 1:
        raise ValueError("missing or ambiguous scheduler diagnostics")
    d = {k: int(v) for k, v in (item.split("=", 1) for item in lines[0].split())}
    batches, scheduled = row["damps_batches"], row["damps_scheduled"]
    sampled, met = row["damps_sampled"], row["damps_on_time"]
    if not {"plans", "replans", "tagged_only", "bypassed"} <= d.keys():
        raise ValueError("missing scheduler v2 counters")
    plans, replans = d["plans"], d["replans"]
    if (d["tagged_only"] != (a.deadline_mode != "packet")
            or d["tagged_only"] and row.get("damps_tagged") != scheduled
            or not d["tagged_only"] and d["bypassed"]):
        raise ValueError("inconsistent timed packet scope")
    windows = row.get("edf_windows", 0)
    arms = [d[f"arm{i}"] for i in range(4)]
    pulls = sum(arms)
    if (min(d.values()) < 0 or d["batch"] != a.damps_batch_size
            or d["queue"] != (a.damps_queue_size or 12)
            or not batches <= scheduled <= batches*d["batch"]
            # At close, one final plan may still be waiting for its first selection.
            or plans-replans not in (batches, batches+1)
            or not max(scheduled, plans) <= d["planned"] <= plans*d["batch"]
            or d["calls"] < max(scheduled, plans) or pulls < plans or sampled > scheduled
            or not windows <= d["candidates"] <= windows*d["queue"]):
        raise ValueError("inconsistent scheduler counters")
    result = dict(mean_candidate_packets=d["candidates"]/windows if windows else None,
                  damps_plans=plans, damps_replans=replans, damps_bypassed=d["bypassed"],
                  mean_planned_batch=d["planned"]/plans, mean_actual_batch=scheduled/batches,
                  schedule_calls=d["calls"], schedule_us=d["schedule_us"], batch_us=d["batch_us"],
                  mean_schedule_us=d["schedule_us"]/d["calls"], mean_batch_us=d["batch_us"]/plans,
                  deadline_meeting_ratio=met/sampled if sampled else None,
                  feedback_sample_ratio=sampled/scheduled, damps_on_time=met)
    for arm, count in enumerate(arms):
        result[f"ucb_{9+arm}_ratio"] = count/pulls
    if a.damps_feedback == "timestamp":
        counts = re.findall(r"\[damps_rx_met\] actual_met=(\d+)", log)
        actual = row["rx_actual"]
        if (len(counts) != 1 or int(counts[0]) > min(met, actual)
                or actual+row["rx_estimated"] != sampled or met-int(counts[0]) > row["rx_estimated"]
                or actual+row["rx_uncertain"]+row["rx_unavailable"] > scheduled):
            raise ValueError("inconsistent timestamp classifications")
        actual_met = int(counts[0])
    else:
        actual = actual_met = 0
    estimated = sampled - actual
    estimated_met = met - actual_met
    result.update(feedback_used=feedback_source(actual, estimated),
                  rx_actual=actual, rx_actual_met=actual_met,
                  rx_estimated=estimated, rx_estimated_met=estimated_met,
                  timestamp_dmr=actual_met/actual if actual else None,
                  estimated_dmr=estimated_met/estimated if estimated else None)
    if "cadamps_slot_cost" in row:
        spent = row["cadamps_slot_cost"]
        if not math.isfinite(spent) or spent < 0 or not 0 <= row["cadamps_excess"] <= spent:
            raise ValueError("invalid CaDaMPS costs")
        result.update(mean_packet_cost=spent/scheduled, budget_utilization=spent/(a.cadamps_budget*batches))
    if "lp_solves" in row:
        if row["lp_solves"] != plans:
            raise ValueError("LP solve count differs from planning attempts")
        result["mean_lp_us"] = row["lp_solve_us"]/row["lp_solves"]
    return result


def measure(a, case, folder):
    m, _ = video_metrics.write_metrics(folder/"client", folder/"server", folder/"metrics",
                                        a.clock_limit_us, a.prices, a.evaluation_ms)
    c, p, n = m["client"], m["playback"], m["network"]
    if (c["scheduler"] != case["scheduler"] or c["resolution"] != case["resolution"]
            or (case["scheduler"] in DEADLINE_SCHEDULERS and (
                c.get("damps_deadline_ms") != a.damps_deadline_ms
                or c.get("deadline_mode", "packet") != a.deadline_mode
                or c.get("frame_deadline_ms", 0) != (a.frame_deadline_ms or 0)
                or c.get("damps_queue_size") != a.damps_queue_size
                or c.get("damps_batch_size") != a.damps_batch_size
                or c.get("damps_edf", 0) != a.damps_edf))
            or (case["scheduler"] == "cadamps" and (c.get("cadamps_budget") != a.cadamps_budget
                or c.get("cadamps_prices") != [a.prices[n] for n in stream.MODE_INTERFACES["agg"]]))
            or c.get("max_backlog_ms") != (0 if a.drop_policy == "off" else a.max_backlog_ms)
            or c.get("drop_policy", "expired") != a.drop_policy
            or c.get("prediction_ms", 0) != (a.prediction_ms or 0)
            or (case["scheduler"] in DEADLINE_SCHEDULERS
                and c.get("damps_feedback", "estimate") != a.damps_feedback)
            or (case["scheduler"] == "cadamps" and (c.get("cadamps_solver", "integer") != a.cadamps_solver
                or c.get("scheduler_seed", 0) != (a.scheduler_seed or 0)))
            or "decodable_fps" not in p
            or c["planned"] != a.duration*30 or p["buffer_ms"] != a.buffer_ms
            or p["resume_ms"] != a.resume_ms or p["stall_threshold_ms"] != a.stall_ms
            or p["max_buffer_ms"] != a.max_buffer_ms):
        raise ValueError("result does not match planned settings")
    paths = classify_paths(n, case["mode"], a.effective_share_pct)
    delay = m["latency"]["delivery_us"] or {}
    deadlines = m["delivery_deadlines_ms"] or {}
    row = dict(clock_valid=m["clock"]["valid"], clock_reasons="|".join(m["clock"]["reasons"]),
               damps_deadline_ms=c.get("damps_deadline_ms") or None,
               **paths, expired=c["expired"], queue_full=c["dropped"]-c["expired"]-c.get("predicted", 0),
               predicted=c.get("predicted", 0), holds=c.get("holds"), dropped_bytes=c.get("dropped_bytes"),
               protected_frames=c.get("protected_frames"),
               inflight_peak=c["inflight_peak"], decodable_fps=p["decodable_fps"],
               dependency_lost=p["dependency_lost"], keyframe_loss_ratio=p["keyframe_loss_ratio"],
               recovery_us=p["mean_keyframe_recovery_us"], awaiting_keyframe=p["awaiting_keyframe"],
               source_mbps=n["source_mbps"], receive_mbps=n["receive_mbps"],
               dropped=c["dropped"], missing_ratio=p["missing_ratio"], effective_fps=p["effective_fps"],
               startup_us=p["startup_us"], stalls=p["stalls"], stall_ratio=p["stall_ratio"],
               delivery_p95_us=delay.get("p95"), delivery_p99_us=delay.get("p99"),
               retrans_bytes=n["retrans_bytes"], reinjected_bytes=n["reinjected_bytes"],
               wire_bytes=n["wire_bytes"], estimated_cost=n["estimated_cost"],
               client_cpu_pct=m["resources"]["client"]["cpu_pct"],
               server_cpu_pct=m["resources"]["server"]["cpu_pct"])
    row.update(m.get("video", {}))
    row.update(m.get("packets", {}))
    if case["scheduler"] in DEADLINE_SCHEDULERS:
        log = (folder/"client"/"console.log").read_text(encoding="utf8", errors="replace")
        row.update(experiment_diagnostics(log, a, case["scheduler"]))
        if a.deadline_mode != "packet":
            counts = re.findall(r"\[damps_timing\] tagged=(\d+)", log)
            if len(counts) != 1 or not int(counts[0]):
                raise ValueError("missing timed STREAM packets")
            row["damps_tagged"] = int(counts[0])
        if a.damps_edf:
            matches = re.findall(r"\[damps_edf\] windows=(\d+) reordered=(\d+) preserved=(\d+)", log)
            if len(matches) != 1 or not int(matches[0][0]) or int(matches[0][1]) > int(matches[0][0]):
                raise ValueError("invalid or missing EDF transport summary")
            row.update(zip(("edf_windows", "edf_reordered", "edf_preserved"), map(int, matches[0])))
        row.update(cadamps_diagnostics(log, a) if case["scheduler"] == "cadamps"
                   else damps_diagnostics(log, a.damps_deadline_ms))
        row.update(scheduler_metrics(log, a, row))
        save_json(folder/"metrics"/"scheduler.json", row)
    for ms in video_metrics.DEADLINES:
        row[f"on_time_{ms}ms"] = deadlines.get(str(ms), {}).get("ratio")
    return row


def write_csv(path, data):
    fields = list(dict.fromkeys(key for row in data for key in row))
    tmp = path.with_suffix(".tmp")
    with tmp.open("w", encoding="utf-8-sig", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fields)
        writer.writeheader()
        writer.writerows(data)
    tmp.replace(path)


def summaries(root, rows):
    write_csv(root/"attempts.csv", rows)
    groups = {}
    for r in rows:
        key = r["resolution"], r["mode"], r["scheduler"]
        groups.setdefault(key, []).append(r)
    summary, dual_summary = [], []
    keys = ("source_mbps", "receive_mbps", "effective_fps", "decodable_fps", "startup_us",
            "missing_ratio", "expired", "queue_full", "dependency_lost", "inflight_peak",
            "keyframe_loss_ratio", "recovery_us", "stalls", "stall_ratio",
            "delivery_p95_us", "delivery_p99_us", "rmnet_pct", "usb_pct", "wire_bytes",
            "retrans_bytes", "reinjected_bytes", "estimated_cost", "client_cpu_pct",
            "server_cpu_pct", "cadamps_deferred", "cadamps_over_budget", "cadamps_slot_cost",
            "generated_frames", "submitted_frames", "received_frames", "on_time_frames", "late_frames",
            "expired_drop_frames", "predicted_drop_frames", "queue_full_frames", "decodable_frames",
            "on_time_frame_ratio", "on_time_goodput_mbps", "playback_fps", "stall_count",
            "frame_delay_p95_us", "frame_delay_p99_us", "original_packets", "acked_original_packets",
            "retransmitted_packets", "reinjected_packets", "received_packets", "reordered_packets",
            "reordered_packet_ratio", "packet_delivery_ratio", "mean_rtt_us", "rtt_samples",
            "damps_plans", "damps_replans", "damps_bypassed", "estimated_dmr", "rx_estimated_met",
            "damps_batches", "damps_scheduled", "damps_fallback", "damps_sampled", "damps_on_time",
            "mean_candidate_packets", "mean_planned_batch", "mean_actual_batch", "deadline_meeting_ratio",
            "feedback_sample_ratio", "timestamp_dmr", "rx_actual_met", "mean_packet_cost", "budget_utilization",
            "mean_schedule_us", "mean_batch_us", "mean_lp_us", "schedule_calls", "batch_us", "schedule_us",
            "ucb_9_ratio", "ucb_10_ratio", "ucb_11_ratio", "ucb_12_ratio",
            "predicted", "holds", "protected_frames", "dropped_bytes", "rx_actual", "rx_estimated",
            "rx_uncertain", "rx_unavailable", "rx_coverage", "lp_solves", "lp_draws", "lp_solve_us",
            "cadamps_excess", "edf_windows", "edf_reordered", "edf_preserved", "damps_tagged",
            *(f"on_time_{ms}ms" for ms in video_metrics.DEADLINES))

    def aggregate(base, samples):
        result = dict(base, included=len(samples),
                      clock_valid=sum(r["clock_valid"] for r in samples),
                      awaiting_keyframe=sum(r["awaiting_keyframe"] for r in samples))
        # Runs with any real feedback include mixed runs. The four mode
        # counts below are mutually exclusive and scoped to this subset.
        result["timestamp_runs"] = sum(bool(r.get("rx_actual")) for r in samples)
        for mode, field in (("timestamp", "timestamp_only_runs"), ("mixed", "mixed_runs"),
                            ("estimate", "estimate_runs"), ("none", "no_feedback_runs")):
            result[field] = sum(r.get("feedback_used") == mode for r in samples)
        for key in keys:
            values = [r[key] for r in samples if r.get(key) is not None]
            column = key if key.startswith("mean_") else "mean_"+key
            result[column] = statistics.mean(values) if values else None
        return result

    for (profile, mode, scheduler), group in groups.items():
        ok = [r for r in group if r["status"] == "ok"]
        matched = [r for r in ok if r["paths_match"]]
        observed = [r for r in ok if r["dual_used"] is not None]
        dual = [r for r in observed if r["dual_used"]]
        effective = sum(r["effective_dual"] for r in observed)
        cases = len({r["iteration"] for r in group})
        base = dict(resolution=profile, mode=mode, scheduler=scheduler, cases=cases,
                    deadline_mode=group[0].get("deadline_mode"),
                    frame_deadline_ms=group[0].get("frame_deadline_ms"),
                    damps_edf=group[0].get("damps_edf"),
                    damps_deadline_ms=group[0].get("damps_deadline_ms"),
                    cadamps_budget=group[0].get("cadamps_budget"),
                    rmnet_price=group[0].get("rmnet_price"), usb_price=group[0].get("usb_price"),
                    attempts=len(group), failed_attempts=sum(r["status"] == "failed" for r in group),
                    successful=len(ok), cases_without_success=cases-len(ok),
                    paths_matched=len(matched), incomplete_paths=sum(not r["paths_complete"] for r in ok),
                    never_active_together=sum(r["active_together"] is False for r in ok),
                    clock_and_paths_valid=sum(r["clock_valid"] for r in matched),
                    dual_observed=len(observed), dual_used=len(dual), effective_dual=effective,
                    dual_ratio=len(dual)/len(observed) if observed else None,
                    effective_dual_ratio=effective/len(observed) if observed else None)
        for field in ("damps_queue_size", "damps_batch_size", "evaluation_ms", "drop_policy", "prediction_ms", "damps_feedback", "cadamps_solver", "scheduler_seed"):
            base[field] = group[0].get(field)
        summary.append(aggregate(base, ok))
        if mode == "agg":
            dual_summary.append(aggregate(base, dual))
    write_csv(root/"summary.csv", summary)
    if dual_summary:
        write_csv(root/"summary_dual.csv", dual_summary)


def save_json(path, data):
    path.write_text(json.dumps(data, indent=2, ensure_ascii=False, default=str)+"\n", encoding="utf8")


def batch(a, cases, remotes, dirs, root):
    rows, failed = [], 0
    for index, case in enumerate(cases, 1):
        for attempt in range(1, a.retries+2):
            if rows:
                time.sleep(a.cooldown_s)
            name = f"{index:04d}_{case['resolution']}_{case['mode']}_{case['scheduler']}_try{attempt}"
            folder = root/name
            folder.mkdir()
            token = "video-"+uuid.uuid4().hex
            cmds = commands(a, case, token)
            save_json(folder/"commands.json", dict(commands=cmds, remote_prefix=token))
            print(f"[{index}/{len(cases)}] {name}", flush=True)
            row = dict(**case, attempt=attempt, folder=name, status="failed", error="",
                       evaluation_ms=a.evaluation_ms,
                       damps_queue_size=a.damps_queue_size if case["scheduler"] in DEADLINE_SCHEDULERS else None,
                       damps_batch_size=a.damps_batch_size if case["scheduler"] in DEADLINE_SCHEDULERS else None,
                       drop_policy=a.drop_policy, prediction_ms=a.prediction_ms,
                       damps_feedback=a.damps_feedback if case["scheduler"] in DEADLINE_SCHEDULERS else None,
                       cadamps_solver=a.cadamps_solver if case["scheduler"] == "cadamps" else None,
                       scheduler_seed=a.scheduler_seed if case["scheduler"] == "cadamps" else None,
                       cadamps_budget=a.cadamps_budget if case["scheduler"] == "cadamps" else None,
                       rmnet_price=a.prices.get("rmnet_data0"), usb_price=a.prices.get("usb0"),
                       deadline_mode=a.deadline_mode if case["scheduler"] in DEADLINE_SCHEDULERS else None,
                       frame_deadline_ms=a.frame_deadline_ms if case["scheduler"] in DEADLINE_SCHEDULERS else None,
                       damps_edf=a.damps_edf if case["scheduler"] in DEADLINE_SCHEDULERS else None,
                       damps_deadline_ms=a.damps_deadline_ms if case["scheduler"] in DEADLINE_SCHEDULERS else None)
            try:
                transfer(a, remotes, dirs, token, cmds, folder)
                row.update(measure(a, case, folder))
                row["status"] = "ok"
                if row.get("feedback_used") == "mixed":
                    print(f"  mixed feedback: actual={row['rx_actual']} estimated={row['rx_estimated']}")
                elif row.get("damps_feedback") == "timestamp" and not row.get("rx_actual"):
                    print("  WARNING: no usable receiver timestamps, see rx_estimated and rx_uncertain")
                print(f"  paths_match={row['paths_match']} clock_valid={row['clock_valid']} "
                      f"fps={row['effective_fps']} stalls={row['stalls']}", flush=True)
            except KeyboardInterrupt:
                row.update(status="interrupted", error="keyboard interrupt")
                raise
            except Exception as e:
                row["error"] = str(e)
                print(f"  failed: {e}", file=sys.stderr, flush=True)
            finally:
                save_json(folder/"attempt.json", row)
                rows.append(row)
                summaries(root, rows)
            if row["status"] == "ok":
                break
        else:
            failed += 1
    matched = sum(r.get("paths_match", False) for r in rows)
    synced = sum(bool(r.get("clock_valid")) for r in rows)
    print(f"cases={len(cases)} failed={failed} attempts={len(rows)} "
          f"paths_matched={matched} clock_valid={synced} output={root}")
    return int(failed > 0)


def main(argv=None):
    a = parse_args(argv)
    cases = list(plan(a))
    print(f"POST 30fps: {len(cases)} cases, {len(cases)*a.duration}s media before retries")
    if "cadamps" in a.schedulers and "agg" in a.modes:
        limit = {"packet": f"{a.damps_deadline_ms}ms", "frame": f"{a.frame_deadline_ms or 200}ms",
                 "random": "20..50ms"}[a.deadline_mode]
        print(f"CaDaMPS: {a.deadline_mode}={limit} feedback={a.damps_feedback} solver={a.cadamps_solver} "
              f"budget={a.cadamps_budget} prices={a.prices}")
    if not a.run and not a.check:
        for i, case in enumerate(cases, 1):
            print(i, case)
        print("Example commands (first case):")
        for cmd in commands(a, cases[0], "video-preview").values():
            print(cmd)
        return 0
    dirs = {"server": a.server_dir, "client": a.board_dir}
    remotes = {role: remote_for(a, role) for role in dirs}
    try:
        root = a.output or Path(__file__).resolve().parent/"log"/datetime.now().strftime("video_%Y%m%d_%H%M%S")
        if a.run and root.exists():
            raise FileExistsError(f"output directory already exists: {root}")
        preflight(a, remotes, dirs)
        print("SSH preflight OK")
        if a.check:
            return 0
        root.mkdir(parents=True)
        save_json(root/"plan.json", dict(options=vars(a), cases=cases))
        return batch(a, cases, remotes, dirs, root)
    except KeyboardInterrupt:
        return 130
    except Exception as e:
        print(f"video benchmark: {e}", file=sys.stderr)
        return 1
    finally:
        for remote in remotes.values():
            remote.close()


if __name__ == "__main__":
    sys.exit(main())
