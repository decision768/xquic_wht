"""Offline checks for new observations, including legacy/missing data."""
import argparse
from pathlib import Path
import sys
import tempfile
import unittest
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "test_wht"))
import adaptive_warmup_observability as metrics
import new_roadtest_observability_fct as p0


def fixture():
    manifest = {"attempts": {"a": {"direction": "get", "case_id": "case1", "experiment_id": "run1", "expected_bytes": 1000,
        "get_fct": {"first_get_submit_us": 50, "get_fct_us": 950}}}, "endpoints": {}}
    tables = {name: [] for name in p0.TABLES}
    tables["transfer_observability_summary"] = [{"attempt_id": "a", "sender": "server", "receiver": "board",
        "first_body_us": 100, "last_body_us": 1000, "receiver_body_fct_us": 900, "client_task_to_confirmation_us": 1100}]
    base = dict(attempt_id="a", conn_uid="c", clock_domain="CLOCK_MONOTONIC", adaptive_metrics_revision=1,
                schema_family="transport", observer_valid=True, checksum_valid=True, sample_seq=1)
    return manifest, tables, base


class AdaptiveObservations(unittest.TestCase):
    def test_decimal_seconds_and_default_do_not_change_prerun_cycles(self):
        for value, expected in (("0.1", "0.100000"), ("1", "1.000000"), ("0.000001", "0.000001")):
            self.assertEqual(metrics.seconds(value), expected)
        for value in ("0", "-1", "nan", "inf", "1e3", "0.0000001", "18446744073709.551616"):
            with self.assertRaises(argparse.ArgumentTypeError):
                metrics.seconds(value)
        self.assertEqual(metrics.arguments(SimpleNamespace(), "adaptive"), [])
        args = SimpleNamespace(adaptive_warmup_seconds="0.1")
        self.assertEqual(metrics.arguments(args, "adaptive"), ["--adaptive-warmup-seconds", "0.100000"])
        self.assertEqual(metrics.arguments(args, "original_minrtt"), [])

    def test_boundary_snapshot_duration_is_actual_and_retains_both_paths(self):
        manifest, tables, base = fixture()
        records = []
        for i, kind in enumerate(("warmup_start", "warmup_end", "primary_select")):
            records.append(dict(base, endpoint="server", sample_kind=kind, actual_mono_us=100000+i*100100,
                warmup_config_us=100000, warmup_start_us=100000, warmup_end_us=200100, warmup_duration_us=100100,
                warmup_exit_reason="configured_duration_reached", paths=[{"path_id": 23, "score": 20}, {"path_id": 10, "score": 40}]))
        metrics.enrich(tables, records, manifest)
        summary = tables["transfer_observability_summary"][0]
        self.assertEqual(summary["warmup_duration_us"], 100100)
        self.assertEqual(len(summary["warmup_paths"]), 2)
        self.assertEqual(len(tables["adaptive_events"]), 6)
        self.assertEqual(summary["adaptive_snapshot_missing"], [])

    def test_physical_mapping_uses_shared_protocol_ids_and_handles_role_reversal(self):
        manifest, tables, base = fixture()
        records = [dict(base, endpoint="board", peer_path_id_namespace="quic_multipath_10_shared",
                        paths=[{"path_id": 23, "interface_name": "usb0"}, {"path_id": 10, "interface_name": "rmnet_data0"}]),
                   dict(base, endpoint="server", peer_path_id_namespace="quic_multipath_10_shared", paths=[])]
        tables["path_windows"] = [dict(base, endpoint="server", path_id=23, interface_name="", role="primary"),
                                  dict(base, endpoint="server", path_id=10, interface_name="", role="secondary")]
        metrics.enrich(tables, records, manifest)
        self.assertEqual([r["module"] for r in tables["path_windows"]], ["5G2", "5G1"])
        self.assertTrue(all(r["mapping_basis"] == "paired_attempt_shared_MPQUIC_path_id" for r in tables["path_windows"]))
        self.assertEqual(tables["path_windows"][0]["test_id"], "case1")

    def test_ambiguous_mapping_and_missing_scores_stay_unknown_and_null(self):
        manifest, tables, base = fixture()
        records = [dict(base, endpoint="board", peer_path_id_namespace="quic_multipath_10_shared",
                        paths=[{"path_id": 10, "interface_name": "usb0"}, {"path_id": 10, "interface_name": "rmnet_data0"}]),
                   dict(base, endpoint="server", peer_path_id_namespace="quic_multipath_10_shared", paths=[])]
        tables["path_windows"] = [dict(base, endpoint="server", path_id=10, scheduler_name="adaptive")]
        metrics.enrich(tables, records, manifest)
        row = tables["path_windows"][0]
        self.assertEqual(row["module"], "UNKNOWN")
        self.assertIsNone(row["score"])
        self.assertIn("score", row["adaptive_missing_fields"])

    def test_hol_union_clips_to_body_and_uses_true_concurrent_peak(self):
        manifest, tables, base = fixture()
        tables["rx_hol_episodes"] = [{"attempt_id": "a", "start_us": 10, "end_us": 200, "peak_bytes": 900},
                                    {"attempt_id": "a", "start_us": 150, "end_us": 1100, "peak_bytes": 1000}]
        rows = [dict(base, endpoint="board", sample_kind="end", actual_mono_us=1200, body_received_bytes=1000,
                     body_period_sum_B_peak_bytes=1200)]
        metrics.enrich(tables, rows, manifest)
        summary = tables["transfer_observability_summary"][0]
        self.assertEqual(summary["body_period_hol_union_us"], 900)
        self.assertEqual(summary["body_period_sum_B_peak_bytes"], 1200)
        self.assertNotEqual(summary["body_period_sum_B_peak_bytes"], 1900)

    def test_missing_delivery_is_not_zero_and_bad_clock_is_not_aligned(self):
        manifest, tables, base = fixture()
        manifest["endpoints"]["board"] = dict(alignment_valid=True, clock_error_bound_us=500,
            best_clock_before=dict(clock_domain="CLOCK_MONOTONIC", monotonic_us=100, realtime_us=1000, controller_offset_us=5))
        rows = [dict(base, endpoint="board", sample_kind="end", actual_mono_us=1000, realtime_us=9000000)]
        metrics.enrich(tables, rows, manifest)
        row = tables["receiver_delivery"][0]
        self.assertIsNone(row["body_received_bytes"])
        self.assertFalse(row["delivery_valid"])
        self.assertIsNone(row["aligned_controller_us"])
        self.assertEqual(row["alignment_reason"], "clock_anchor_inconsistent")

    def test_delivery_curve_preserves_zero_and_clock_error(self):
        manifest, tables, base = fixture()
        manifest["endpoints"]["board"] = dict(alignment_valid=True, clock_error_bound_us=750,
            best_clock_before=dict(clock_domain="CLOCK_MONOTONIC", monotonic_us=100, realtime_us=1000, controller_offset_us=5))
        rows = [dict(base, endpoint="board", sample_kind="snapshot", actual_mono_us=100, realtime_us=1000, body_received_bytes=0),
                dict(base, endpoint="board", sample_kind="end", actual_mono_us=1000, realtime_us=1900, body_received_bytes=1000)]
        metrics.enrich(tables, rows, manifest)
        self.assertEqual([r["body_received_bytes"] for r in tables["receiver_delivery"]], [0, 1000])
        self.assertEqual(tables["receiver_delivery"][1]["aligned_controller_us"], 1905)
        self.assertEqual(tables["receiver_delivery"][1]["clock_uncertainty_us"], 750)

    def test_get_body_and_complete_task_times_are_separate(self):
        manifest, tables, _ = fixture()
        metrics.enrich(tables, [], manifest)
        summary = tables["transfer_observability_summary"][0]
        self.assertEqual((summary["get_fct_us"], summary["body_time_us"], summary["complete_task_us"]), (950, 900, 1100))
        self.assertIsNone(summary["body_period_sum_B_peak_bytes"])
        self.assertIsNotNone(summary["body_peak_missing_reason"])

    def test_inconsistent_body_and_hol_counters_are_reported(self):
        manifest, tables, base = fixture()
        tables["rx_hol_episodes"] = [{"attempt_id": "a", "start_us": 100, "end_us": 200}]
        rows = [dict(base, endpoint="board", sample_kind="end", actual_mono_us=1200,
                     body_received_bytes=999, body_period_hol_union_us=500)]
        metrics.enrich(tables, rows, manifest)
        summary = tables["transfer_observability_summary"][0]
        self.assertFalse(summary["delivery_total_consistent"])
        self.assertFalse(summary["body_period_hol_consistent"])
        self.assertIn("delivery_total_mismatch", summary["adaptive_observation_missing"])
        self.assertIn("body_period_hol_union_mismatch", summary["adaptive_observation_missing"])

    def test_stream_repetition_and_secondary_shares_use_physical_deltas(self):
        manifest, tables, base = fixture()
        for pid, role, sent, retrans, reinject in ((10, "primary", 600, 60, 0), (23, "secondary", 400, 0, 40)):
            for timestamp, multiplier in ((100, 0), (1000, 1)):
                tables["path_windows"].append(dict(base, endpoint="server", path_id=pid, role=role, role_epoch=1,
                    actual_mono_us=timestamp, stream_data_sent_bytes=sent*multiplier,
                    stream_data_retrans_bytes=retrans*multiplier, stream_data_reinject_bytes=reinject*multiplier))
        metrics.enrich(tables, [], manifest)
        summary = tables["transfer_observability_summary"][0]
        self.assertEqual(summary["actual_secondary_stream_data_share"], 0.4)
        self.assertEqual(summary["stream_repetition_overhead_share"], 0.1)
        self.assertEqual(summary["transfer_stream_data_sent_bytes"], 1000)

    def test_secondary_share_tracks_role_changes_on_same_physical_paths(self):
        manifest, tables, base = fixture()
        for pid, values in ((10, (("primary", 0), ("secondary", 100), ("secondary", 300))),
                            (23, (("secondary", 0), ("primary", 200), ("primary", 300)))):
            for i, (role, counter) in enumerate(values):
                tables["path_windows"].append(dict(base, endpoint="server", path_id=pid, role=role,
                    role_epoch=1 if i == 0 else 2, sample_kind="role_change" if i == 1 else "snapshot",
                    actual_mono_us=100+i*100, stream_data_sent_bytes=counter))
        metrics.enrich(tables, [], manifest)
        self.assertAlmostEqual(tables["transfer_observability_summary"][0]["actual_secondary_stream_data_share"], 2/3)

    def test_reused_connection_retains_context_without_faking_new_warmup(self):
        manifest, tables, base = fixture()
        rows = [dict(base, endpoint="server", sample_kind="snapshot", actual_mono_us=1000,
                     warmup_start_us=100, warmup_end_us=200, warmup_duration_us=100, warmup_exit_reason="feedback_thresholds_met", paths=[])]
        metrics.enrich(tables, rows, manifest)
        summary = tables["transfer_observability_summary"][0]
        self.assertEqual(summary["warmup_data_source"], "connection_state_snapshot")
        self.assertEqual(summary["warmup_start_us"], 100)
        self.assertEqual(summary["warmup_snapshot_count"], 0)

    def test_existing_export_pipeline_emits_new_tables_for_legacy_logs(self):
        with tempfile.TemporaryDirectory() as directory:
            tables = p0.export(Path(directory))
            for name in ("adaptive_events", "receiver_delivery", "path_windows"):
                self.assertIn(name, tables)
                self.assertTrue((Path(directory) / (name+".csv")).is_file())


if __name__ == "__main__":
    unittest.main()
