"""Run POST video experiments on a Linux board and server over SSH."""
from __future__ import annotations

import argparse
import csv
import ipaddress
import json
import os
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

SCHEDULERS = ("adaptive", "original_minrtt", "blest", "ecf")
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
    p.add_argument("--resolutions", nargs="+", choices=PROFILES, default=["1080p"])
    p.add_argument("--schedulers", nargs="+", choices=SCHEDULERS, default=["adaptive"])
    p.add_argument("--modes", nargs="+", choices=stream.MODE_INTERFACES, default=["agg"])
    p.add_argument("--output", type=Path, help="new local result directory")
    p.add_argument("--price", action="append", default=[], metavar="IFACE=COST_PER_MIB")
    limits = {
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
    for name, (_, low, high) in limits.items():
        if not low <= getattr(a, name.replace("-", "_")) <= high:
            p.error(f"--{name} must be in [{low}, {high}]")
    if not all(1 <= x <= 65535 for x in (a.quic_port, a.board_ssh_port, a.server_ssh_port)):
        p.error("invalid port")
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
    return a


def plan(a):
    # Rotate the scheduler that goes first in each repeat.
    for i in range(a.iterations):
        k = i % len(a.schedulers)
        for profile in a.resolutions:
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
              "--queue-frames", a.queue_frames, "--timeout-ms", a.drain_timeout_s*1000]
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
        if role == "client":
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


def measure(a, case, folder):
    m, _ = video_metrics.write_metrics(folder/"client", folder/"server", folder/"metrics",
                                        a.clock_limit_us, a.prices)
    c, p, n = m["client"], m["playback"], m["network"]
    if (c["scheduler"] != case["scheduler"] or c["resolution"] != case["resolution"]
            or c["planned"] != a.duration*30 or p["buffer_ms"] != a.buffer_ms
            or p["resume_ms"] != a.resume_ms or p["stall_threshold_ms"] != a.stall_ms
            or p["max_buffer_ms"] != a.max_buffer_ms):
        raise ValueError("result does not match planned settings")
    shares = {}
    for path in n["paths"]:
        if path["share_pct"] is not None:
            iface = path["interface"]
            shares[iface] = shares.get(iface, 0) + path["share_pct"]
    used = {k for k, v in shares.items() if v > 0}
    matched = n["complete"] and used == set(stream.MODE_INTERFACES[case["mode"]])
    delay = m["latency"]["delivery_us"] or {}
    deadlines = m["delivery_deadlines_ms"] or {}
    row = dict(clock_valid=m["clock"]["valid"], clock_reasons="|".join(m["clock"]["reasons"]),
               paths_match=matched, source_mbps=n["source_mbps"], receive_mbps=n["receive_mbps"],
               dropped=c["dropped"], missing_ratio=p["missing_ratio"], effective_fps=p["effective_fps"],
               startup_us=p["startup_us"], stalls=p["stalls"], stall_ratio=p["stall_ratio"],
               delivery_p95_us=delay.get("p95"), delivery_p99_us=delay.get("p99"),
               rmnet_pct=shares.get("rmnet_data0"), usb_pct=shares.get("usb0"),
               retrans_bytes=n["retrans_bytes"], reinjected_bytes=n["reinjected_bytes"],
               wire_bytes=n["wire_bytes"], estimated_cost=n["estimated_cost"],
               client_cpu_pct=m["resources"]["client"]["cpu_pct"],
               server_cpu_pct=m["resources"]["server"]["cpu_pct"])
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
    summary = []
    for (profile, mode, scheduler), group in groups.items():
        ok = [r for r in group if r["status"] == "ok"]
        valid = [r for r in ok if r["paths_match"]]
        out = dict(resolution=profile, mode=mode, scheduler=scheduler,
                   cases=len({r["iteration"] for r in group}), attempts=len(group),
                   successful=len(ok), paths_matched=len(valid),
                   clock_and_paths_valid=sum(r["clock_valid"] for r in valid))
        for key in ("source_mbps", "receive_mbps", "effective_fps", "startup_us", "missing_ratio",
                    "stalls", "stall_ratio", "delivery_p95_us", "delivery_p99_us", "rmnet_pct",
                    "usb_pct", "wire_bytes", "retrans_bytes", "reinjected_bytes", "estimated_cost",
                    "client_cpu_pct", "server_cpu_pct",
                    *(f"on_time_{ms}ms" for ms in video_metrics.DEADLINES)):
            samples = [r[key] for r in valid if r[key] is not None]
            out["mean_"+key] = statistics.mean(samples) if samples else None
        summary.append(out)
    write_csv(root/"summary.csv", summary)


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
            row = dict(**case, attempt=attempt, folder=name, status="failed", error="")
            try:
                transfer(a, remotes, dirs, token, cmds, folder)
                row.update(measure(a, case, folder))
                row["status"] = "ok"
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
    synced = sum(bool(r.get("paths_match") and r.get("clock_valid")) for r in rows)
    print(f"cases={len(cases)} failed={failed} attempts={len(rows)} "
          f"paths_matched={matched} clock_and_paths_valid={synced} output={root}")
    return int(failed > 0)


def main(argv=None):
    a = parse_args(argv)
    cases = list(plan(a))
    print(f"POST 30fps: {len(cases)} cases, {len(cases)*a.duration}s media before retries")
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
