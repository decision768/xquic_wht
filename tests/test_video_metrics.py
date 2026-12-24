"""Single-run video metric validation, including invalid-clock and drop cases."""
import csv
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "video_metrics.py"
spec = importlib.util.spec_from_file_location("video_metrics", SCRIPT)
metrics = importlib.util.module_from_spec(spec)
spec.loader.exec_module(metrics)


def write(path, text):
    path.write_text(text.strip() + "\n", encoding="utf8")


class TestMetrics(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.client, self.server = c, s = root / "client", root / "server"
        c.mkdir()
        s.mkdir()
        for directory, base in [(c, 1000000), (s, 5000000)]:
            write(directory / "endpoint.csv", f"""
stage,mono_us,unix_us,synced,clock_state,max_error_us,read_span_us,cpu_us,max_rss_kib
start,{base},10000000,1,0,500,0,0,30
finish,{base+1000000},11000000,1,0,500,0,40000,81""")
        write(c / "client_result.json", json.dumps(dict(resolution="2k", scheduler="ecf",
            planned=3, sent=2, dropped=1, ts_bytes=376, stream_bytes=488)))
        write(s / "result.json", json.dumps(dict(height=1440, fps=30, planned=3, received=2,
            played=2, source_missing=1, overflow=0, ts_bytes=376, stream_bytes=488,
            play_start_us=5500000, startup_us=460000)))
        write(s / "reorder.json", '{"valid":1,"blocked_records":2,"wait_sum_us":230,"wait_max_us":200}')
        self.header = "frame_id,pts_90k,keyframe,ts_bytes,scheduled_us,submit_us,submit_unix_us,"
        write(c / "frame_send.csv", self.header + """accepted_us,status
1,3000,0,188,1033333,,,,dropped
0,0,1,188,1000000,1001000,10001000,1001200,accepted
2,6000,0,188,1066666,1068666,10068666,1071666,accepted""")
        write(s / "frame_receive.csv", self.header + """receive_us,receive_unix_us,status
0,0,1,188,1000000,1001000,10001000,5050000,10050000,buffered
2,6000,0,188,1066666,1068666,10068666,5266666,10266666,buffered""")
        write(s / "frame_play.csv", """frame_id,play_us,status
0,5500000,played
1,5533333,missing
2,5566666,played""")
        write(c / "stream_metrics.csv", """elapsed_us,accepted_bytes,high_water_bytes,packets_lost
0,0,0,0
300000,488,1000,1""")
        write(c / "path_metrics.csv", """elapsed_us,path_id,interface,bytes_sent,reinjected_bytes_sent,srtt_us,tx_valid,wire_bytes,retrans_bytes
0,0,rmnet_data0,20,0,0,1,100,3
300000,0,rmnet_data0,220,0,18000,1,350,13
300000,1,usb0,300,4,32000,1,350,11""")

    def analyze(self):
        return metrics.analyze(self.client, self.server, prices={"rmnet_data0": 2, "usb0": 1})

    def test_valid(self):
        m, records = self.analyze()
        self.assertEqual(m["clock"]["combined_error_us"], 1000)
        self.assertEqual(m["latency"]["delivery_us"]["mean"], 125000)
        self.assertEqual(m["latency"]["simulated_e2e_us"]["p95"], 500000)
        self.assertEqual(records[0]["submit_to_receive_us"], 49000)
        self.assertEqual(m["delivery_deadlines_ms"]["200"],
                         dict(lower=1/3, ratio=2/3, upper=2/3))
        self.assertEqual(m["network"]["paths"][0]["share_pct"], 40)
        self.assertEqual(m["network"]["retrans_bytes"], 21)
        self.assertEqual(m["network"]["estimated_cost"], 850/2**20)
        self.assertEqual(m["resources"]["client"]["cpu_pct"], 4)
        self.assertEqual(m["reorder"]["mean_blocked_wait_us"], 115)

    def test_decode_and_drop_accounting(self):
        info = self.client / "client_result.json"
        write(info, json.dumps(dict(metrics.read_json(info), expired=1)))
        tx = self.client / "frame_send.csv"
        write(tx, tx.read_text().replace("accepted_us,status", "accepted_us,status,drop_reason")
              .replace("dropped", "dropped,expired"))
        results = self.server / "result.json"
        write(results, json.dumps(dict(metrics.read_json(results), decodable_frames=2,
              dependency_lost=0, missing_keyframes=0, keyframe_recoveries=0)))
        play = self.server / "frame_play.csv"
        write(play, play.read_text().replace(",status", ",status,decodable")
              .replace(",played", ",played,1").replace(",missing", ",missing,0"))
        m, _ = self.analyze()
        self.assertIsNone(m["playback"]["mean_keyframe_recovery_us"])
        write(play, play.read_text().replace(",played,1", ",played,0"))
        with self.assertRaisesRegex(ValueError, "decode mismatch"):
            self.analyze()

    def test_custom_target_and_packet_snapshot(self):
        info = self.client / "client_result.json"
        write(info, json.dumps(dict(metrics.read_json(info), frame_deadline_ms=150,
              stream_original=10, stream_original_acked=8, stream_retrans=2, stream_replica=1,
              app_rtt_sum_us=60000, app_rtt_samples=3)))
        path = self.server / "reorder.json"
        write(path, json.dumps(dict(metrics.read_json(path), packet_stats_valid=1,
                                    stream_received=11, stream_reordered=2)))
        m, records = self.analyze()
        v, packets = m["video"], m["packets"]
        self.assertEqual([r["on_time"] for r in records], [1, 0])
        self.assertEqual((v["generated_frames"], v["submitted_frames"], v["received_frames"],
                          v["on_time_frames"], v["late_frames"]), (3, 2, 2, 1, 1))
        self.assertEqual(v["on_time_frame_ratio"], 1/3)
        self.assertAlmostEqual(v["on_time_goodput_mbps"], 188*8*10/1e6)
        self.assertEqual(m["delivery_deadlines_ms"]["150"]["ratio"], 1/3)
        self.assertEqual(packets["packet_delivery_ratio"], .8)
        self.assertEqual(packets["mean_rtt_us"], 20000)
        self.assertEqual(packets["reordered_packet_ratio"], 2/11)
        write(path, json.dumps(dict(metrics.read_json(path), stream_reordered=12)))
        with self.assertRaisesRegex(ValueError, "receiver packet"):
            self.analyze()
        write(path, json.dumps(dict(metrics.read_json(path), packet_stats_valid=0)))
        self.assertNotIn("reordered_packets", self.analyze()[0]["packets"])
        write(info, json.dumps(dict(metrics.read_json(info), stream_original_acked=11)))
        with self.assertRaisesRegex(ValueError, "sender packet"):
            self.analyze()

    def test_bad_clock(self):
        for name, before, after in [
                ("endpoint.csv", ",1,0,500,", ",0,5,500,"),
                ("endpoint.csv", ",500,", ",6000,"),
                ("endpoint.csv", "11000000", "11010000"),
                ("frame_receive.csv", "10266666", "10000000")]:
            path = self.server / name
            original = path.read_text()
            write(path, original.replace(before, after))
            m, r = self.analyze()
            self.assertFalse(m["clock"]["valid"])
            self.assertIsNone(m["delivery_deadlines_ms"])
            self.assertIsNone(m["video"]["on_time_frames"])
            self.assertIsNone(m["video"]["on_time_goodput_mbps"])
            self.assertIsNone(r[0]["on_time"])
            self.assertIsNone(r[0]["delivery_us"])
            self.assertEqual(m["latency"]["source_queue_us"]["mean"], 1500)
            write(path, original)

    def test_mismatched_logs(self):
        path = self.server / "frame_receive.csv"
        write(path, path.read_text().replace("10001000", "10001001"))
        with self.assertRaisesRegex(ValueError, "unpaired frame"):
            self.analyze()

    def test_path_disappears_and_counter_reset(self):
        path = self.client / "path_metrics.csv"
        original = path.read_text()
        write(path, original.replace("300000,1,", "200000,1,"))
        m, _ = self.analyze()
        self.assertIsNone(m["network"]["estimated_cost"])
        self.assertIsNone(m["network"]["paths"][0]["share_pct"])
        write(path, original.replace("220,", "10,"))
        with self.assertRaisesRegex(ValueError, "reset"):
            self.analyze()

    def test_nonzero_initial_snapshot(self):
        path = self.client / "path_metrics.csv"
        write(path, path.read_text().replace("0,0,rmnet_data0,20,", "17,0,rmnet_data0,20,"))
        stream = self.client / "stream_metrics.csv"
        write(stream, stream.read_text().replace("0,0,0,0", "17,0,0,1"))
        m, _ = self.analyze()
        self.assertEqual(m["network"]["wire_bytes"], 600)
        self.assertEqual(m["network"]["paths"][0]["share_pct"], 40)
        self.assertEqual(m["network"]["packets_lost"], 0)
        self.assertEqual(m["playback"]["missing_ratio"], 1/3)
        write(stream, stream.read_text().replace("17,0,", "17,188,"))
        with self.assertRaisesRegex(ValueError, "initial snapshot"):
            self.analyze()

    def test_cli(self):
        out = self.server.parent / "metrics"
        cmd = [sys.executable, str(SCRIPT), "--client", str(self.client),
               "--server", str(self.server), "--output", str(out)]
        subprocess.run(cmd, check=True, capture_output=True)
        self.assertIsNone(metrics.read_json(out / "metrics.json")["network"]["estimated_cost"])
        with (out / "frame_metrics.csv").open() as f:
            self.assertEqual(len(list(csv.DictReader(f))), 2)
        self.assertNotEqual(subprocess.run(cmd, capture_output=True).returncode, 0)


if __name__ == "__main__":
    unittest.main()
