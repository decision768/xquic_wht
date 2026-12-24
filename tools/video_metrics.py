"""Join a single video POST run. Units are explicit; unavailable values are null."""
import argparse
import csv
import json
import math
from collections import defaultdict
from pathlib import Path
from statistics import mean

DEADLINES = (100, 200, 300, 500, 1000)


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def rows(path):
    with path.open(encoding="utf-8-sig", newline="") as f:
        yield from csv.DictReader(f)


def frames(path):
    result = {}
    for row in rows(path):
        i = int(row["frame_id"])
        require(i not in result, f"{path}: duplicate frame {i}")
        result[i] = row
    return result


def stats(samples):
    values = sorted(samples)
    if not values:
        return None
    return dict(count=len(values), mean=round(mean(values), 3), max=values[-1],
                p95=values[math.ceil(.95*len(values))-1],
                p99=values[math.ceil(.99*len(values))-1])


def endpoint(directory):
    start, end = rows(directory / "endpoint.csv")
    require((start["stage"], end["stage"]) == ("start", "finish"), "endpoint stages")
    a, b = [{k: int(v) for k, v in r.items() if k != "stage"} for r in (start, end)]
    elapsed = b["mono_us"] - a["mono_us"]
    require(elapsed > 0 and b["cpu_us"] >= a["cpu_us"], "invalid resource clocks")
    data = dict(cpu_pct=round(100*(b["cpu_us"]-a["cpu_us"])/elapsed, 3),
                peak_rss_kib=b["max_rss_kib"], elapsed_us=elapsed)
    return data, (a, b)


def clocks(samples, frame_pairs, limit):
    reasons = []
    error = 0
    for role, (start, end) in samples.items():
        if any(p["synced"] != 1 or p["max_error_us"] < 0 or p["read_span_us"] < 0
               for p in (start, end)):
            reasons.append(role + "_unsynchronized")
        error += max(p["max_error_us"] + p["read_span_us"] for p in (start, end))
        offset = start["unix_us"] - start["mono_us"]
        timestamps = frame_pairs[role]
        if any(not start["mono_us"] <= mono <= end["mono_us"] for mono, _ in timestamps):
            reasons.append(role + "_sample_outside_run")
        if (abs(end["unix_us"]-end["mono_us"]-offset) > 1000 or
                any(abs(wall-mono-offset) > 1000 for mono, wall in timestamps)):
            reasons.append(role + "_clock_step_or_slew")
    if error > limit:
        reasons.append("clock_error_exceeds_limit")
    if any(rx[1] < tx[1] for tx, rx in zip(frame_pairs["client"], frame_pairs["server"])):
        reasons.append("negative_one_way_delay")
    return dict(valid=not reasons, reasons=reasons, combined_error_us=error, limit_us=limit)


def paths(client, first_time, final_time, prices):
    by_id = defaultdict(list)
    active = defaultdict(set)
    states_known = True
    for row in rows(client / "path_metrics.csv"):
        by_id[int(row["path_id"])].append(row)
        if not row.get("state"):
            states_known = False
        elif int(row["state"]) == 2:  # NETINS_UDP_PATH_ACTIVE
            active[int(row["elapsed_us"])].add(row["interface"])
    result = []
    for pid, group in sorted(by_id.items()):
        times = [int(r["elapsed_us"]) for r in group]
        require(times == sorted(times), "path time reversed")
        names = {r["interface"] for r in group if r["interface"]}
        require(len(names) <= 1, f"path {pid}: interface changed")
        label = next(iter(names), f"path-{pid}")
        def delta(column):
            values = [int(r[column]) for r in group]
            require(values == sorted(values) and values[0] >= 0, f"path {pid}: {column} reset")
            # A path created after the first snapshot has a zero baseline.
            return values[-1] - (values[0] if times[0] == first_time else 0)
        extra = all(r.get("tx_valid") == "1" for r in group)
        wire = delta("wire_bytes") if extra else None
        cost = None if label not in prices or wire is None else wire / 2**20 * prices[label]
        result.append(dict(path_id=pid, interface=label, sampled_at_finish=times[-1] == final_time,
                           stream_packet_bytes=delta("bytes_sent"), wire_bytes=wire,
                           retrans_bytes=delta("retrans_bytes") if extra else None,
                           reinjected_bytes=delta("reinjected_bytes_sent") if extra else None,
                           srtt_us=stats(int(r["srtt_us"]) for r in group if int(r["srtt_us"]) > 0),
                           estimated_cost=cost))
    total = sum(p["stream_packet_bytes"] for p in result)
    complete = bool(total) and all(p["sampled_at_finish"] for p in result)
    for p in result:
        p["share_pct"] = round(100*p["stream_packet_bytes"]/total, 4) if complete else None
    def add(key):
        if complete and all(p[key] is not None for p in result):
            return sum(p[key] for p in result)
        return None
    active_pairs = [sorted(names) for names in set(map(frozenset, active.values()))]
    return dict(complete=complete, paths=result, wire_bytes=add("wire_bytes"),
                active_interface_sets=sorted(active_pairs) if states_known and by_id else None,
                retrans_bytes=add("retrans_bytes"), reinjected_bytes=add("reinjected_bytes"),
                estimated_cost=add("estimated_cost"), stream_packet_bytes=add("stream_packet_bytes"))


def packet_metrics(info, reorder):
    # The sender snapshot may precede the last ACK. Never infer delivery from
    # a loss counter: late ACKs and retransmissions are separate events.
    result = {}
    if "stream_original" in info:
        original, retrans, replica, acked, rtt, samples = (
            info[k] for k in ("stream_original", "stream_retrans", "stream_replica",
                              "stream_original_acked", "app_rtt_sum_us", "app_rtt_samples"))
        require(original > 0 and 0 <= acked <= original and min(retrans, replica, rtt, samples) >= 0
                and bool(rtt) == bool(samples), "invalid sender packet counters")
        result.update(original_packets=original, retransmitted_packets=retrans,
                      reinjected_packets=replica, acked_original_packets=acked,
                      packet_delivery_ratio=acked/original, rtt_samples=samples,
                      mean_rtt_us=rtt/samples if samples else None)
    if reorder.get("packet_stats_valid"):
        received, reordered = reorder["stream_received"], reorder["stream_reordered"]
        require(received > 0 and 0 <= reordered <= received, "invalid receiver packet counters")
        result.update(received_packets=received, reordered_packets=reordered,
                      reordered_packet_ratio=reordered/received)
    return result


def analyze(client, server, limit_us=5000, prices=None, target_ms=None):
    info = read_json(client / "client_result.json")
    play = read_json(server / "result.json")
    reorder = read_json(server / "reorder.json")
    source = frames(client / "frame_send.csv")
    received = frames(server / "frame_receive.csv")
    played = frames(server / "frame_play.csv")
    n = info["planned"]
    if target_ms is None:
        target_ms = info.get("frame_deadline_ms") or info.get("prediction_ms") or 200
    require(1 <= target_ms <= 10000, "invalid evaluation deadline")
    require(0 < n <= 86400*30 and n == play["planned"] and play["fps"] == 30
            and play["height"] == {"1080p":1080, "2k":1440, "4k":2160}[info["resolution"]],
            "different session profiles")
    require(source.keys() == played.keys() == set(range(n)), "missing source or playback slots")
    require(all(r["status"] in ("accepted", "dropped") for r in source.values())
            and all(r["status"] in ("played", "missing") for r in played.values()),
            "unknown frame status")
    accepted = sorted(i for i in source if source[i]["status"] == "accepted")
    shown = {i for i in played if played[i]["status"] == "played"}
    require(accepted and accepted == list(received) and
            len(received) == info["sent"] == play["received"] and
            n-len(received) == info["dropped"] == play["source_missing"] and
            shown == {i for i in received if received[i]["status"] != "overflow"} and
            len(shown) == play["played"] and len(received)-len(shown) == play["overflow"]
            and all(r["status"] in ("buffered", "late", "overflow") for r in received.values()),
            "frame accounting mismatch")
    play["missing_ratio"] = (n-len(shown)) / n
    if "decodable_frames" in play:
        keys = set(range(0, n, 30))
        decodable_count = 0
        for i, slot in played.items():
            valid = i in shown and (i - i % 30) in shown
            require(slot["decodable"] == str(int(valid)), f"decode mismatch at {i}")
            decodable_count += valid
        require(decodable_count == play["decodable_frames"] and
                len(shown) - decodable_count == play["dependency_lost"] and
                len(keys - shown) == play["missing_keyframes"], "keyframe accounting mismatch")
        count = play["keyframe_recoveries"]
        play["mean_keyframe_recovery_us"] = play["keyframe_recovery_total_us"]/count if count else None
    if "dropped_bytes" in info:
        require(info["dropped_bytes"] == sum(int(r["ts_bytes"]) for r in source.values()
                                             if r["status"] == "dropped"), "drop byte mismatch")
    if "expired" in info:
        require(info.get("predicted", 0) == sum(r.get("drop_reason") == "predicted" for r in source.values())
                and info["expired"] == sum(r.get("drop_reason") == "expired" for r in source.values())
                and all((r["status"] == "dropped") == (r.get("drop_reason") in ("expired", "queue_full", "predicted"))
                        for r in source.values()), "drop reason mismatch")
    require(sum(int(r["ts_bytes"]) for r in received.values()) == info["ts_bytes"] == play["ts_bytes"]
            and info["stream_bytes"] == play["stream_bytes"] == info["ts_bytes"]+56*len(received),
            "byte accounting mismatch")
    pairs = {"client": [], "server": []}
    stream = list(rows(client / "stream_metrics.csv"))
    require(len(stream) >= 2 and int(stream[0]["accepted_bytes"]) == 0, "missing initial snapshot")
    require(int(stream[-1]["accepted_bytes"]) == info["stream_bytes"], "missing final snapshot")
    first_time, final_time = int(stream[0]["elapsed_us"]), int(stream[-1]["elapsed_us"])
    require(0 <= first_time < final_time, "invalid sampling interval")
    resources, probes = {}, {}
    for role, directory in (("client", client), ("server", server)):
        resources[role], probes[role] = endpoint(directory)
    records = []
    for i in accepted:
        tx, rx = source[i], received[i]
        for field in ("pts_90k", "ts_bytes", "scheduled_us", "submit_us", "submit_unix_us", "keyframe"):
            require(tx[field] == rx[field], f"unpaired frame {i}: {field}")
        submit, wall = int(tx["submit_us"]), int(tx["submit_unix_us"])
        arrival, rx_wall = int(rx["receive_us"]), int(rx["receive_unix_us"])
        pairs["client"].append((submit, wall))
        pairs["server"].append((arrival, rx_wall))
        queue = submit - int(tx["scheduled_us"])
        write = int(tx["accepted_us"]) - submit
        hold = int(played[i]["play_us"]) - arrival if i in shown else None
        require(queue >= 0 and write >= 0 and (hold is None or hold >= 0), "local timestamp inversion")
        records.append(dict(frame_id=i, keyframe=int(tx["keyframe"]), source_queue_us=queue,
                            decodable=played[i].get("decodable"),
                            submit_duration_us=write, playback_queue_us=hold,
                            submit_to_receive_us=rx_wall-wall, delivery_us=rx_wall-wall+queue,
                            simulated_e2e_us=None if hold is None else rx_wall-wall+queue+hold))
    clock = clocks(probes, pairs, limit_us)
    cross = ("submit_to_receive_us", "delivery_us", "simulated_e2e_us")
    if not clock["valid"]:
        for record in records:
            for key in cross:
                record[key] = None
    latency = {key: stats(r[key] for r in records if r[key] is not None)
               for key in ("source_queue_us", "submit_duration_us", "playback_queue_us", *cross)}
    latency["keyframe_delivery_us"] = stats(r["delivery_us"] for r in records
                                            if r["keyframe"] and r["delivery_us"] is not None)
    deadlines = None
    if clock["valid"]:
        delays = [r["delivery_us"] for r in records]
        error = clock["combined_error_us"]
        deadlines = {}
        for ms in sorted(set(DEADLINES) | {target_ms}):
            def ratio(bound):
                return sum(d <= bound for d in delays) / n
            deadlines[str(ms)] = dict(ratio=ratio(ms*1000), lower=ratio(ms*1000-error),
                                      upper=ratio(ms*1000+error))
    for record in records:
        record["on_time"] = int(record["delivery_us"] <= target_ms*1000) if clock["valid"] else None
    on_time = sum(r["on_time"] for r in records) if clock["valid"] else None
    timely_bytes = sum(int(source[r["frame_id"]]["ts_bytes"]) for r in records if r["on_time"])
    delivery = latency["delivery_us"] or {}
    video = dict(evaluation_ms=target_ms, generated_frames=n, submitted_frames=len(accepted),
                 received_frames=len(received), on_time_frames=on_time,
                 late_frames=len(received)-on_time if clock["valid"] else None,
                 predicted_drop_frames=info.get("predicted", 0), expired_drop_frames=info.get("expired"),
                 queue_full_frames=info["dropped"]-info["expired"]-info.get("predicted", 0)
                 if "expired" in info else None,
                 decodable_frames=play.get("decodable_frames"),
                 on_time_frame_ratio=on_time/n if clock["valid"] else None,
                 on_time_goodput_mbps=timely_bytes*8*30/n/1e6 if clock["valid"] else None,
                 playback_fps=play.get("effective_fps"), stall_count=play.get("stalls"),
                 stall_ratio=play.get("stall_ratio"), frame_delay_p95_us=delivery.get("p95"),
                 frame_delay_p99_us=delivery.get("p99"))
    packets = packet_metrics(info, reorder)
    arrival_times = [p[0] for p in pairs["server"]]
    require(arrival_times == sorted(arrival_times), "receive time reversed")
    variation = [abs((b-a) - (int(source[j]["scheduled_us"])-int(source[i]["scheduled_us"])))
                 for i, j, a, b in zip(accepted, accepted[1:], arrival_times, arrival_times[1:])]
    network = paths(client, first_time, final_time, prices or {})
    network["interarrival_deviation_us"] = stats(variation)
    network["source_mbps"] = sum(int(r["ts_bytes"]) for r in source.values()) * 8 * 30 / n / 1e6
    # First byte of the first record through delivery of the last full frame.
    first_byte = play["play_start_us"] - play["startup_us"]
    span = arrival_times[-1] - first_byte
    network["receive_mbps"] = play["ts_bytes"]*8/span if span > 0 else None
    network["stream_queue_peak_bytes"] = max(int(r["high_water_bytes"]) for r in stream)
    network["packets_lost"] = int(stream[-1]["packets_lost"]) - int(stream[0]["packets_lost"])
    require(network["packets_lost"] >= 0, "lost packet counter reset")
    if reorder["valid"]:
        count = reorder["blocked_records"]
        reorder["mean_blocked_wait_us"] = reorder["wait_sum_us"]/count if count else None
    else:
        reorder = None
    return dict(video=video, packets=packets, client=info, playback=play, resources=resources, clock=clock, latency=latency,
                delivery_deadlines_ms=deadlines, network=network, reorder=reorder), records


def parse_prices(items):
    prices = {}
    for item in items:
        name, raw = item.split("=", 1)
        value = float(raw)
        require(name and name not in prices and math.isfinite(value) and value >= 0,
                "bad or duplicate price")
        prices[name] = value
    return prices


def write_metrics(client, server, output, clock_limit_us, prices, target_ms=None):
    summary, records = analyze(client, server, clock_limit_us, prices, target_ms)
    summary["prices_per_mib"] = prices
    output.mkdir(parents=True, exist_ok=False)
    with (output / "frame_metrics.csv").open("w", newline="", encoding="utf8") as f:
        writer = csv.DictWriter(f, fieldnames=list(records[0]))
        writer.writeheader()
        writer.writerows(records)
    (output / "metrics.json").write_text(
        json.dumps(summary, indent=2, allow_nan=False) + "\n", encoding="utf8")
    return summary, len(records)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--client", type=Path, required=True)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="new directory")
    parser.add_argument("--clock-limit-us", type=int, default=5000)
    parser.add_argument("--evaluation-ms", type=int, help="frame target, independent of packet deadlines")
    parser.add_argument("--price", action="append", default=[], metavar="IFACE=COST_PER_MIB")
    args = parser.parse_args()
    try:
        require(args.clock_limit_us > 0, "clock limit must be positive")
        prices = parse_prices(args.price)
        summary, count = write_metrics(args.client, args.server, args.output, args.clock_limit_us, prices, args.evaluation_ms)
        print(json.dumps({"clock": summary["clock"], "paths_complete": summary["network"]["complete"],
                          "frames": count, "output": str(args.output)}))
    except (OSError, ValueError, KeyError, TypeError, csv.Error) as e:
        parser.error(str(e))


if __name__ == "__main__":
    main()
