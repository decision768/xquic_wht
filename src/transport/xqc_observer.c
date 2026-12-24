#include "src/transport/xqc_observer.h"
#include "src/transport/xqc_conn.h"
#include "src/transport/scheduler/xqc_scheduler_ca_adaptive.h"
#include "src/transport/xqc_stream.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/transport/xqc_send_queue.h"
#include "src/transport/xqc_packet_out.h"
#include "src/transport/xqc_engine.h"
#include "src/common/xqc_time.h"
#include <xquic/xqc_observer_clock.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdarg.h>
#include <netdb.h>
#include <string.h>
#include "src/congestion_control/xqc_bbr_common.h"
#include "src/common/xqc_id_hash.h"
#include "src/transport/scheduler/xqc_scheduler_blest.h"
#include "src/transport/scheduler/xqc_scheduler_ecf.h"
#include "src/transport/scheduler/xqc_scheduler_damps.h"
#include "src/transport/scheduler/xqc_scheduler_minrtt.h"
#include "src/transport/scheduler/xqc_scheduler_peekaboo.h"

static xqc_connection_t *
observer_conn(xqc_engine_t *engine, const xqc_cid_t *cid)
{
    return engine && cid ? xqc_engine_conns_hash_find(engine, cid, 's') : NULL;
}

uint64_t
xqc_observer_path_capacity(xqc_engine_t *engine, const xqc_cid_t *cid,
    uint64_t id, uint64_t *cwnd, uint64_t *inflight, uint64_t *queued)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    xqc_path_ctx_t *path = conn ? xqc_conn_find_path_by_path_id(conn, id) : NULL;
    if (!path || path->path_state != XQC_PATH_STATE_ACTIVE || !path->path_send_ctl) return 0;
    xqc_send_ctl_t *ctl = path->path_send_ctl;
    if (!ctl->ctl_cong || !ctl->ctl_cong_callback || !ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd)
        return 0;
    *queued = path->path_schedule_bytes;
    *cwnd = ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(ctl->ctl_cong);
    *inflight = ctl->ctl_bytes_in_flight;
    uint64_t bw = xqc_send_ctl_get_est_bw(ctl);
    uint64_t pace = xqc_send_ctl_get_pacing_rate(ctl);
    return bw && pace > bw ? pace : bw;
}

int
xqc_observer_read_path_tx(xqc_engine_t *engine, const xqc_cid_t *cid,
    uint64_t id, uint64_t *wire, uint64_t *retrans, uint64_t *reinjected)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    xqc_path_ctx_t *path = conn ? xqc_conn_find_path_by_path_id(conn, id) : NULL;
    if (!path || !path->path_send_ctl) {
        return 0;
    }
    const xqc_send_ctl_t *ctl = path->path_send_ctl;
    *wire = ctl->ctl_bytes_send;
    *retrans = ctl->ctl_retrans_bytes_send;
    *reinjected = ctl->ctl_reinjected_bytes_send;
    return 1;
}

void
xqc_observer_on_packet_sent(xqc_send_ctl_t *ctl, const xqc_packet_out_t *packet)
{
    if (!ctl->ctl_conn->observer && !xqc_ca_state(ctl->ctl_conn)) { return; }
    uint64_t payload = 0;
    for (unsigned f = 0; f < XQC_MAX_STREAM_FRAME_IN_PO; ++f) {
        const xqc_po_stream_frame_t *frame = &packet->po_stream_frames[f];
        if (frame->ps_is_used && !frame->ps_is_reset) { payload += frame->ps_length; }
    }
    ctl->observer_stream_sent_bytes += payload;
    if (packet->po_flag & XQC_POF_REINJECTED_REPLICA) { ctl->observer_stream_reinject_bytes += payload; }
    else if (packet->po_origin != NULL) { ctl->observer_stream_retrans_bytes += payload; }
}

static xqc_stream_t *
observer_stream(xqc_connection_t *conn, uint64_t id)
{
    return conn ? xqc_id_hash_find(conn->streams_hash, id) : NULL;
}

static uint64_t
observer_now(xqc_observer_t *o)
{
    uint64_t now = xqc_observer_clock_us();
    if (!now && o) { o->invalid = 1; }
    return now;
}

/* All strings inserted into JSON below are fixed vocabulary or validated
 * attempt tokens. Addresses returned by getnameinfo use numeric forms. */
static int
observer_token(const char *s)
{
    if (!s || !*s || strlen(s) >= 192) { return 0; }
    for (; *s; ++s) {
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z')
            || (*s >= '0' && *s <= '9') || *s == '_' || *s == '-' || *s == '.')) { return 0; }
    }
    return 1;
}

static void
observer_emit(xqc_connection_t *conn, int event, const char *kind, const char *body)
{
    xqc_observer_t *o = conn->observer;
    if (!o || !o->sink || o->task_complete) { return; }
    char *record = o->record;
    uint64_t now = observer_now(o), realtime = xqc_observer_realtime_us();
    if (!realtime) { o->invalid = 1; }
    uint64_t seq = event ? ++o->event_seq : ++o->seq;
    int n = snprintf(record, sizeof(o->record),
        "{\"observer_revision\":2,\"adaptive_metrics_revision\":1,\"clock_domain\":\"CLOCK_MONOTONIC\",\"schema_version\":%d,\"schema_family\":\"%s\",\"sample_kind\":\"%s\","
        "\"sample_seq\":%"PRIu64",\"actual_mono_us\":%"PRIu64",\"realtime_us\":%"PRIu64","
        "\"conn_uid\":\"%s\",\"attempt_id\":\"%s\",\"transfer_id\":\"%s\","
        "\"endpoint\":\"%s\",\"direction\":\"%s\",\"phase\":\"task\","
        "\"observer_enabled\":true,\"observer_valid\":%s,\"dropped_records\":%"PRIu64",\"overflow_count\":%"PRIu64",%s}",
        event ? 1 : 2, event ? "observer_events" : "transport", kind, seq,
        now, realtime,
        o->uid, o->attempt, o->attempt, o->endpoint, o->direction,
        o->invalid || o->dropped ? "false" : "true", o->dropped, o->overflow_count, body);
    if (n < 0 || (size_t)n >= sizeof(o->record) || o->sink(o->sink_data, event, record)) {
        o->dropped++; o->invalid = 1;
    }
}

void
xqc_observer_event(xqc_connection_t *conn, const char *kind, const char *body)
{
    if (conn && conn->observer) { observer_emit(conn, 1, kind, body); }
}

int
xqc_observer_attach(xqc_engine_t *engine, const xqc_cid_t *cid,
    const char *endpoint, const char *attempt, xqc_observer_sink_pt sink, void *data)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    if (!conn || conn->observer || !sink || !endpoint
        || (strcmp(endpoint, "board") && strcmp(endpoint, "server"))
        || (attempt && *attempt && !observer_token(attempt))) { return -1; }
    xqc_observer_t *o = calloc(1, sizeof(*o));
    if (!o) { return -1; }
    static uint64_t serial;
    uint64_t unique = __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
    snprintf(o->uid, sizeof(o->uid), "%s-%"PRIu64"-%"PRIu64,
        endpoint, (uint64_t)xqc_realtime_timestamp(), unique);
    snprintf(o->endpoint, sizeof(o->endpoint), "%s", endpoint);
    snprintf(o->attempt, sizeof(o->attempt), "%s", attempt ? attempt : "");
    o->sink = sink; o->sink_data = data;
    o->attached_us = observer_now(o);
    xqc_list_head_t *existing;
    xqc_list_for_each(existing, &conn->conn_all_streams) {
        xqc_stream_t *v = xqc_list_entry(existing, xqc_stream_t, all_stream_list);
        if (v->stream_type == XQC_CLI_BID) {
            if (!o->has_existing_streams || v->stream_id > o->existing_stream_max) { o->existing_stream_max = v->stream_id; }
            o->has_existing_streams = 1;
        }
    }
    o->primary_id = o->secondary_id = o->first_request_id = UINT64_MAX;
    conn->observer = o;
    return 0;
}

/* Integrate the previous task state before changing one stream contribution.
 * Binding coverage is explicit; unbound streams retain their own full history. */
static void
observer_aggregate(xqc_connection_t *conn, xqc_observer_stream_t *v, uint64_t now)
{
    xqc_observer_t *o = conn->observer;
    if (!o) { return; }
    if (!o->aggregate_last_us) { o->aggregate_last_us = now; o->aggregate_from_us = now; }
    if (now < o->aggregate_last_us) { o->invalid = 1; return; }
    uint64_t dt = now - o->aggregate_last_us;
    if (o->pending_streams) { o->any_hol_us = xqc_observer_add(o->any_hol_us, dt, &o->invalid); }
    if (o->first_body_us && o->pending_streams) {
        o->body_hol_running_us = xqc_observer_add(o->body_hol_running_us, dt, &o->invalid);
    }
    if (dt && o->sum_b > UINT64_MAX / dt) { o->invalid = 1; o->sum_b_byte_us = UINT64_MAX; }
    else { o->sum_b_byte_us = xqc_observer_add(o->sum_b_byte_us, o->sum_b * dt, &o->invalid); }
    o->aggregate_last_us = now;
    if (!v) { return; }
    if (v->counted) {
        o->sum_b -= v->counted_b;
        if (v->counted_b) { o->pending_streams--; }
    }
    v->counted = !v->state.ended && (v->bound ?
        ((v->direction == 1 && !strcmp(o->endpoint, "board")) ||
         (v->direction == 2 && !strcmp(o->endpoint, "server"))) :
        ((!strcmp(o->endpoint, "board") && strcmp(o->direction, "post")) ||
         (!strcmp(o->endpoint, "server") && strcmp(o->direction, "get"))));
    v->counted_b = v->counted ? v->state.b : 0;
    if (v->counted) {
        o->sum_b = xqc_observer_add(o->sum_b, v->counted_b, &o->invalid);
        if (v->counted_b) { o->pending_streams++; }
    }
    if (o->sum_b > o->sum_b_peak) { o->sum_b_peak = o->sum_b; }
    if (o->first_body_us && o->sum_b > o->body_peak_running_bytes) { o->body_peak_running_bytes = o->sum_b; }
}

static void
observer_stream_record(xqc_stream_t *stream, const char *kind)
{
    xqc_connection_t *conn = stream->stream_conn;
    xqc_observer_stream_t *v = stream->observer;
    if (!v || !stream->stream_conn->observer) { return; }
    xqc_observer_state_t *s = &v->state;
    uint64_t now = observer_now(conn->observer);
    xqc_observer_settle(s, now);
    if (s->invalid) { conn->observer->invalid = 1; }
    char body[2304];
    snprintf(body, sizeof(body),
        "\"stream_id\":%"PRIu64",\"bound\":%s,\"stream_valid\":%s,"
        "\"end_reason\":\"%s\",\"censored\":%s,"
        "\"C\":%"PRIu64",\"N\":%"PRIu64",\"reorder_pending_bytes\":%"PRIu64","
        "\"readable_unread_bytes\":%"PRIu64",\"hol_pending_us\":%"PRIu64","
        "\"hol_exposed_us\":%"PRIu64",\"reorder_byte_us\":%"PRIu64","
        "\"reorder_pending_peak_bytes\":%"PRIu64",\"interval_peak_bytes\":%"PRIu64","
        "\"hol_episode_count\":%"PRIu64",\"current_episode_age_us\":%"PRIu64","
        "\"request_index\":%"PRIu64",\"file_offset\":%"PRIu64",\"fragment_length\":%"PRIu64","
        "\"body_received_bytes\":%"PRIu64",\"first_body_us\":%"PRIu64",\"last_body_us\":%"PRIu64","
        "\"stream_send_limit_bytes\":%"PRIu64",\"stream_send_offset_bytes\":%"PRIu64","
        "\"observed_from_us\":%"PRIu64",\"interval_start_us\":%"PRIu64",\"interval_end_us\":%"PRIu64","
        "\"transport_sample_seq\":%"PRIu64","
        "\"interval_count\":%u,\"interval_capacity\":%u,\"interval_peak_count\":%u,"
        "\"interval_limit\":%u,\"interval_error\":\"%s\","
        "\"hol_bytes_basis\":\"target_request_STREAM_bytes_including_H3_framing\"",
        v->id, v->bound ? "true" : "false", s->invalid ? "false" : "true",
        v->end_reason ? v->end_reason : "", s->ended && s->b ? "true" : "false",
        s->c, s->n, s->b, s->a, s->pending_us, s->exposed_us, s->byte_us,
        s->peak, s->interval_peak, s->episodes,
        s->b && !s->ended ? now - s->episode_start : 0,
        v->request_index, v->file_offset, v->fragment_length,
        v->body_bytes, v->first_body_us, v->last_body_us,
        stream->stream_flow_ctl.fc_max_stream_data_can_send, stream->stream_send_offset,
        v->observed_from_us,
        v->interval_start_us, now, stream->stream_conn->observer->seq,
        s->count, s->capacity, s->peak_count, XQC_OBSERVER_MAX_INTERVALS,
        xqc_observer_state_error(s));
    xqc_observer_event(stream->stream_conn, kind, body);
    s->interval_peak = s->b;
    v->interval_start_us = now;
}

void
xqc_observer_stream_update(xqc_stream_t *stream, uint64_t begin, uint64_t end)
{
    xqc_connection_t *conn = stream->stream_conn;
    if (!conn->observer || stream->stream_type != XQC_CLI_BID
        || (stream->stream_flag & XQC_STREAM_FLAG_OBSERVER_IGNORED)) { return; }
    if (!stream->observer) {
        if (conn->observer->stream_count >= XQC_OBSERVER_MAX_STREAMS) {
            conn->observer->invalid = 1; return;
        }
        stream->observer = calloc(1, sizeof(*stream->observer));
        if (!stream->observer) { conn->observer->invalid = 1; return; }
        stream->observer->id = stream->stream_id;
        stream->observer->observed_from_us = observer_now(conn->observer);
        if (conn->observer->has_existing_streams && stream->stream_id <= conn->observer->existing_stream_max) {
            conn->observer->aggregate_prebind_unobserved = 1;
        }
        conn->observer->stream_count++;
        conn->observer->unbound_observed++;
        stream->observer->interval_start_us = observer_now(conn->observer);
    }
    xqc_observer_state_t *s = &stream->observer->state;
    uint64_t now = observer_now(conn->observer);
    int transition = xqc_observer_update(s, begin, end,
        stream->stream_data_in.merged_offset_end,
        stream->stream_data_in.next_read_offset, now);
    observer_aggregate(conn, stream->observer, now);
    if (s->invalid && !stream->observer->invalid_reported) {
        stream->observer->invalid_reported = 1;
        conn->observer->overflow_count++;
        conn->observer->invalid = 1;
        char detail[512];
        snprintf(detail, sizeof(detail),
            "\"reason\":\"%s\",\"stream_id\":%"PRIu64",\"interval_count\":%u,"
            "\"interval_capacity\":%u,\"interval_required\":%u,\"interval_peak_count\":%u,"
            "\"interval_limit\":%u,\"C\":%"PRIu64",\"N\":%"PRIu64,
            xqc_observer_state_error(s), stream->stream_id, s->count, s->capacity,
            s->required_count, s->peak_count, XQC_OBSERVER_MAX_INTERVALS, s->c, s->n);
        xqc_observer_event(conn, "observer_error", detail);
    }
    if (transition) {
        char body[512];
        snprintf(body, sizeof(body),
            "\"stream_id\":%"PRIu64",\"start_us\":%"PRIu64",\"end_us\":%"PRIu64","
            "\"duration_us\":%"PRIu64",\"peak_bytes\":%"PRIu64",\"censored\":false",
            stream->stream_id, s->episode_start, now,
            now - s->episode_start, s->episode_peak);
        xqc_observer_event(conn, transition > 0 ? "hol_start" : "hol_episode", body);
    }
}

void
xqc_observer_stream_end(xqc_stream_t *stream, const char *reason)
{
    xqc_connection_t *conn = stream->stream_conn;
    if (!stream->observer || stream->observer->state.ended) { return; }
    xqc_observer_state_t *s = &stream->observer->state;
    uint64_t now = observer_now(conn->observer);
    xqc_observer_settle(s, now);
    if (s->b) {
        char body[512];
        snprintf(body, sizeof(body),
            "\"stream_id\":%"PRIu64",\"start_us\":%"PRIu64",\"end_us\":%"PRIu64","
            "\"duration_us\":%"PRIu64",\"peak_bytes\":%"PRIu64","
            "\"censored\":true,\"end_reason\":\"%s\"",
            stream->stream_id, s->episode_start, now,
            now - s->episode_start, s->episode_peak, reason);
        xqc_observer_event(stream->stream_conn, "hol_episode", body);
        s->censored_episodes++;
    }
    stream->observer->end_reason = reason;
    s->ended = 1;
    observer_stream_record(stream, "stream_end");
    observer_aggregate(stream->stream_conn, stream->observer, now);
}

void
xqc_observer_ignore_stream(xqc_engine_t *engine, const xqc_cid_t *cid, uint64_t id)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    xqc_stream_t *stream = observer_stream(conn, id);
    if (!stream || (stream->observer && stream->observer->bound)) { return; }
    stream->stream_flag |= XQC_STREAM_FLAG_OBSERVER_IGNORED;
    if (stream->observer) {
        xqc_observer_stream_t *v = stream->observer;
        v->state.ended = 1;
        observer_aggregate(conn, v, observer_now(conn->observer));
        conn->observer->unbound_observed--;
        conn->observer->stream_count--;
        free(v->state.ranges);
        free(v);
        stream->observer = NULL;
    }
}

void
xqc_observer_bind(xqc_engine_t *engine, const xqc_cid_t *cid, uint64_t id,
    const char *attempt, int direction, uint64_t index, uint64_t offset,
    uint64_t length, uint64_t concurrency, uint64_t range_bytes)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    if (!conn || !conn->observer) { return; }
    xqc_observer_t *o = conn->observer;
    if (!observer_token(attempt) || (direction != 1 && direction != 2)) {
        o->invalid = 1;
        xqc_observer_event(conn, "observer_error", "\"reason\":\"attempt_binding_conflict\"");
        return;
    }
    int task_start = !*o->direction || strcmp(o->attempt, attempt);
    xqc_stream_t *stream = observer_stream(conn, id);
    if (!stream) {
        o->invalid = 1;
        xqc_observer_event(conn, "observer_error", "\"reason\":\"binding_stream_not_found\"");
        return;
    }
    xqc_observer_stream_t *v = stream->observer;
    const char *conflict = NULL;
    if (!task_start && strcmp(o->direction, direction == 1 ? "get" : "post")) {
        conflict = "direction";
    }
    if (v && v->bound) {
        if (task_start) { conflict = "attempt_id"; }
        else if (v->direction != direction) { conflict = "direction"; }
        else if (v->request_index != index) { conflict = "request_index"; }
        else if (v->file_offset != offset) { conflict = "file_offset"; }
        else if (v->fragment_length != length
            && !(direction == 1 && index == 0 && offset == 0
                 && v->fragment_length == 0 && length > 0 && !v->state.ended
                 && !v->body_bytes && !v->first_body_us && !v->last_body_us)) {
            conflict = "fragment_length";
        }
    }
    if (conflict) {
        char detail[1024];
        snprintf(detail, sizeof(detail),
            "\"reason\":\"stream_binding_conflict_%s\",\"stream_id\":%"PRIu64","
            "\"requested_attempt_id\":\"%s\",\"requested_direction\":%d,"
            "\"requested_index\":%"PRIu64",\"requested_offset\":%"PRIu64","
            "\"requested_length\":%"PRIu64",\"previous_direction\":%d,"
            "\"previous_index\":%"PRIu64",\"previous_offset\":%"PRIu64","
            "\"previous_length\":%"PRIu64,
            conflict, id, attempt, direction, index, offset, length,
            v ? v->direction : 0, v ? v->request_index : 0,
            v ? v->file_offset : 0, v ? v->fragment_length : 0);
        o->invalid = 1;
        xqc_observer_event(conn, "observer_error", detail);
        return;
    }
    if (task_start && *o->direction) {
        xqc_list_head_t *pos;
        xqc_list_for_each(pos, &conn->conn_all_streams) {
            xqc_stream_t *old = xqc_list_entry(pos, xqc_stream_t, all_stream_list);
            xqc_observer_stream_t *previous = old->observer;
            if (!previous || !previous->bound || previous->state.ended || old->stream_id == id) { continue; }
            int receiver = (previous->direction == 1 && !strcmp(o->endpoint, "board")) ||
                           (previous->direction == 2 && !strcmp(o->endpoint, "server"));
            if (previous->state.b || (receiver ? old->stream_state_recv < XQC_RECV_STREAM_ST_DATA_RECVD
                                              : old->stream_state_send < XQC_SEND_STREAM_ST_DATA_SENT)) {
                o->invalid = 1;
                xqc_observer_event(conn, "observer_error", "\"reason\":\"overlapping_attempts\"");
                return;
            }
        }
        o->aggregate_prebind_unobserved = !o->task_complete;
        o->any_hol_us = o->sum_b_peak = o->sum_b_byte_us = 0;
        o->stream_count = o->unbound_observed;
        o->aggregate_last_us = o->aggregate_from_us = observer_now(conn->observer);
        o->write_cost_us = o->write_samples = o->write_bytes = 0;
    }
    if (!task_start && index == 0 && o->first_request_id != UINT64_MAX && o->first_request_id != id) {
        o->invalid = 1;
        xqc_observer_event(conn, "observer_error", "\"reason\":\"attempt_reused_for_multiple_transfers\"");
        return;
    }
    if (task_start) {
        o->task_complete = 0;
        o->first_request_id = UINT64_MAX;
        o->body_bytes = o->first_body_us = o->last_body_us = 0;
        o->body_hol_running_us = o->body_peak_running_bytes = 0;
        o->body_hol_at_last_us = o->body_peak_at_last_bytes = 0;
    }
    if (index == 0) { o->first_request_id = id; }
    snprintf(o->attempt, sizeof(o->attempt), "%s", attempt);
    snprintf(o->direction, sizeof(o->direction), "%s", direction == 1 ? "get" : "post");
    xqc_observer_stream_update(stream, 0, 0);
    v = stream->observer;
    if (!v) { return; }
    if (v->bound && v->fragment_length == length && v->file_offset == offset) { return; }
    if (!v->bound && o->unbound_observed) { o->unbound_observed--; }
    v->bound = 1; v->direction = direction; v->request_index = index;
    v->file_offset = offset; v->fragment_length = length;
    v->bind_us = observer_now(conn->observer);
    observer_aggregate(conn, v, v->bind_us);
    char body[640], concurrent[32] = "null";
    if (concurrency) { snprintf(concurrent, sizeof(concurrent), "%"PRIu64, concurrency); }
    snprintf(body, sizeof(body),
        "\"stream_id\":%"PRIu64",\"request_index\":%"PRIu64",\"file_offset\":%"PRIu64","
        "\"fragment_length\":%"PRIu64",\"actual_concurrency\":%s,\"range_bytes\":%"PRIu64","
        "\"bind_time_us\":%"PRIu64",\"payload_kind\":\"file\",\"prebind_unobserved\":%s",
        id, index, offset, length, concurrent, range_bytes, v->bind_us,
        o->has_existing_streams && id <= o->existing_stream_max ? "true" : "false");
    xqc_observer_event(conn, "stream_bind", body);
    if (task_start) { xqc_observer_sample(engine, cid, "start", v->bind_us, 0, 0); }
}

void
xqc_observer_body(xqc_engine_t *engine, const xqc_cid_t *cid, uint64_t id, uint64_t bytes)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    xqc_stream_t *stream = observer_stream(conn, id);
    if (!stream || !stream->observer || !stream->observer->bound || !bytes) { return; }
    xqc_observer_stream_t *v = stream->observer;
    uint64_t now = observer_now(conn->observer);
    if (!v->first_body_us) { v->first_body_us = now; }
    v->last_body_us = now;
    v->body_bytes = xqc_observer_add(v->body_bytes, bytes, &v->state.invalid);
    xqc_observer_t *o = conn->observer;
    observer_aggregate(conn, NULL, now);
    int first = !o->first_body_us;
    if (first) { o->first_body_us = now; o->body_peak_running_bytes = o->sum_b; }
    o->last_body_us = now;
    o->body_bytes = xqc_observer_add(o->body_bytes, bytes, &o->invalid);
    o->body_hol_at_last_us = o->body_hol_running_us;
    o->body_peak_at_last_bytes = o->body_peak_running_bytes;
    if (first) {
        char detail[192];
        snprintf(detail, sizeof(detail), "\"body_first_us\":%"PRIu64",\"body_received_bytes\":%"PRIu64, now, o->body_bytes);
        xqc_observer_event(conn, "body_start", detail);
    }
}

static void
observer_addr(const unsigned char *address, socklen_t len, char *out, size_t cap)
{
    char host[NI_MAXHOST], service[NI_MAXSERV];
    if (!cap) { return; }
    out[0] = 0;
    if (len && !getnameinfo((const struct sockaddr *)address, len, host, sizeof(host),
        service, sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV)) {
        size_t host_len = strlen(host), service_len = strlen(service);
        if (host_len + service_len + 4 > cap) { return; }
        out[0] = '[';
        memcpy(out + 1, host, host_len);
        out[host_len + 1] = ']';
        out[host_len + 2] = ':';
        memcpy(out + host_len + 3, service, service_len + 1);
    }
}

void
xqc_observer_path_interface(xqc_engine_t *engine, const xqc_cid_t *cid, uint64_t id, const char *name)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    if (!conn || !conn->observer || id == UINT64_MAX || !name || strlen(name) >= 64) { return; }
    for (const char *c = name; *c; ++c) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
            (*c >= '0' && *c <= '9') || *c == '_' || *c == '-' || *c == '.')) { return; }
    }
    xqc_observer_t *o = conn->observer;
    unsigned slot = 8;
    for (unsigned i = 0; i < 8; ++i) {
        if (o->mappings[i].used && o->mappings[i].id == id) { slot = i; break; }
        if (!o->mappings[i].used && slot == 8) { slot = i; }
    }
    if (slot == 8) { o->invalid = 1; return; }
    o->mappings[slot].used = 1; o->mappings[slot].id = id;
    if (strcmp(o->mappings[slot].interface_name, name)) {
        snprintf(o->mappings[slot].interface_name, sizeof(o->mappings[slot].interface_name), "%s", name);
        o->mappings[slot].generation++;
    }
}

static void
observer_inflight_packets(xqc_connection_t *conn, uint64_t id, char *out, size_t cap)
{
    uint64_t count = 0, visited = 0;
    for (unsigned pns = 0; pns < XQC_PNS_N; ++pns) {
        xqc_list_head_t *pos;
        xqc_list_for_each(pos, &conn->conn_send_queue->sndq_unacked_packets[pns]) {
            const xqc_packet_out_t *packet = xqc_list_entry(pos, xqc_packet_out_t, po_list);
            if (++visited > 262144) { snprintf(out, cap, "null"); return; }
            if (packet->po_path_id == id && (packet->po_flag & XQC_POF_IN_FLIGHT)) { count++; }
        }
    }
    snprintf(out, cap, "%"PRIu64, count);
}

static int
observer_path_metrics(xqc_connection_t *conn, xqc_path_ctx_t *path, char *out, size_t cap)
{
    const xqc_send_ctl_t *ctl = path->path_send_ctl;
    const xqc_observer_feedback_t *f = &ctl->observer_feedback;
    char mode[24] = "null", full[8] = "null", rtt[32] = "null", rate[32] = "null";
    xqc_bbr_info_interface_t *info = ctl->ctl_cong_callback->xqc_cong_ctl_info_cb;
    if (info && info->mode && info->full_bw_reached) {
        snprintf(mode, sizeof(mode), "%u", info->mode(ctl->ctl_cong));
        snprintf(full, sizeof(full), "%s", info->full_bw_reached(ctl->ctl_cong) ? "true" : "false");
    }
    if (f->last_rtt_us) { snprintf(rtt, sizeof(rtt), "%"PRIu64, f->last_rtt_us); }
    if (f->last_rate_us) { snprintf(rate, sizeof(rate), "%"PRIu64, f->last_rate_us); }
    uint64_t raw = ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(ctl->ctl_cong);
    uint64_t eff = xqc_send_ctl_calc_effective_cwnd(raw, conn->conn_settings.so_sndbuf > 0 ? (uint64_t)conn->conn_settings.so_sndbuf : 0);
    uint64_t occupied = (uint64_t)ctl->ctl_bytes_in_flight + path->path_schedule_bytes;
    int window = eff < occupied || eff - occupied < 1200;
    int unavailable = path->path_state != XQC_PATH_STATE_ACTIVE || path->app_path_status == XQC_APP_PATH_STATUS_FROZEN;
    int pacing = ctl->ctl_pacing.pacing_on && (ctl->ctl_pacing.bytes_budget < 1200
        || xqc_timer_is_set((xqc_timer_manager_t *)&ctl->path_timer_manager, XQC_TIMER_PACING));
    int flow = (conn->conn_flag & XQC_CONN_FLAG_DATA_BLOCKED) != 0;
    xqc_list_head_t *pos;
    xqc_list_for_each(pos, &conn->conn_all_streams) {
        const xqc_stream_t *stream = xqc_list_entry(pos, xqc_stream_t, all_stream_list);
        if (stream->observer && stream->observer->bound && !stream->observer->state.ended
            && (stream->stream_flag & XQC_STREAM_FLAG_DATA_BLOCKED)) { flow = 1; }
    }
    xqc_send_queue_t *q = conn->conn_send_queue;
    int pending = path->path_schedule_bytes || (q && (!xqc_list_empty(&q->sndq_send_packets)
        || !xqc_list_empty(&q->sndq_send_packets_high_pri) || !xqc_list_empty(&q->sndq_lost_packets)
        || !xqc_list_empty(&q->sndq_pto_probe_packets) || !xqc_list_empty(&q->sndq_buff_1rtt_packets)));
    int n = snprintf(out, cap,
        ",\"bbr_mode\":%s,\"bbr_full_bandwidth\":%s,\"bbr_state_reason\":%s,"
        "\"rtt_samples\":%"PRIu64",\"delivery_rate_samples\":%"PRIu64","
        "\"app_limited_samples\":%"PRIu64",\"non_app_limited_samples\":%"PRIu64","
        "\"last_rtt_sample_us\":%s,\"last_rate_sample_us\":%s,"
        "\"sample_counter_scope\":\"connection_while_observer_attached\","
        "\"stream_data_sent_bytes\":%"PRIu64",\"stream_data_retrans_bytes\":%"PRIu64",\"stream_data_reinject_bytes\":%"PRIu64","
        "\"stream_data_basis\":\"STREAM_payload_including_H3_framing_and_repeats\","
        "\"retrans_reinject_overlap\":false,\"sent_includes_repeats\":true,"
        "\"cwnd_block_checks\":%"PRIu64",\"pacing_block_checks\":%"PRIu64","
        "\"snapshot_can_send_ref\":%s,\"blocked_cwnd_ref\":%s,\"blocked_pacing_ref\":%s,"
        "\"blocked_flow_control\":%s,\"blocked_no_pending_packets\":%s,\"blocked_path_unavailable\":%s,"
        "\"sendability_basis\":\"1200B_reference_stored_budget_and_connection_shared_queues_flow_flags\","
        "\"pacing_budget_bytes\":%u,\"pacing_rate_Bps\":%"PRIu64,
        mode, full, !strcmp(mode, "null") ? "\"congestion_controller_has_no_BBR_info\"" : "null",
        f->rtt_samples, f->rate_samples, f->app_samples, f->non_app_samples, rtt, rate,
        ctl->observer_stream_sent_bytes, ctl->observer_stream_retrans_bytes, ctl->observer_stream_reinject_bytes,
        ctl->observer_cwnd_block_checks, ctl->observer_pacing_block_checks,
        !window && !unavailable && !pacing && !flow && pending ? "true" : "false",
        window ? "true" : "false", pacing ? "true" : "false", flow ? "true" : "false", !pending ? "true" : "false",
        unavailable ? "true" : "false", ctl->ctl_pacing.bytes_budget, xqc_send_ctl_get_pacing_rate(path->path_send_ctl));
    return n >= 0 && (size_t)n < cap;
}

static size_t
observer_paths(xqc_connection_t *conn, char *out, size_t cap)
{
    size_t used = 0;
    xqc_list_head_t *pos;
    unsigned index = 0;
    xqc_list_for_each(pos, &conn->conn_paths_list) {
        xqc_path_ctx_t *p = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        xqc_send_ctl_t *ctl = p->path_send_ctl;
        if (!ctl) { continue; }
        uint64_t raw = ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(ctl->ctl_cong);
        uint64_t eff = xqc_send_ctl_calc_effective_cwnd(raw, conn->conn_settings.so_sndbuf > 0 ? (uint64_t)conn->conn_settings.so_sndbuf : 0);
        uint64_t z = p->path_schedule_bytes, i = ctl->ctl_bytes_in_flight;
        uint64_t occupied = xqc_observer_add(i, z, &conn->observer->invalid);
        char local[160], peer[160];
        observer_addr(p->local_addr, p->local_addrlen, local, sizeof(local));
        observer_addr(p->peer_addr, p->peer_addrlen, peer, sizeof(peer));
        xqc_observer_t *o = conn->observer;
        unsigned slot = 8;
        for (unsigned m = 0; m < 8; ++m) {
            if (o->mappings[m].used && o->mappings[m].id == p->path_id) { slot = m; break; }
        }
        if (slot == 8) {
            for (unsigned m = 0; m < 8; ++m) { if (!o->mappings[m].used) { slot = m; break; } }
            if (slot != 8) { o->mappings[slot].used = 1; o->mappings[slot].id = p->path_id; }
        }
        uint64_t generation = 0;
        const char *interface_name = "";
        if (slot != 8) {
            if (strcmp(local, o->mappings[slot].local) || strcmp(peer, o->mappings[slot].peer)) {
                o->mappings[slot].generation++;
                snprintf(o->mappings[slot].local, sizeof(o->mappings[slot].local), "%s", local);
                snprintf(o->mappings[slot].peer, sizeof(o->mappings[slot].peer), "%s", peer);
                char event[640];
                snprintf(event, sizeof(event), "\"path_id\":%"PRIu64",\"mapping_generation\":%"PRIu64","
                    "\"interface_name\":\"%s\",\"local_address\":\"%s\",\"peer_address\":\"%s\"",
                    p->path_id, o->mappings[slot].generation, o->mappings[slot].interface_name, local, peer);
                xqc_observer_event(conn, "path_map", event);
            }
            generation = o->mappings[slot].generation;
            interface_name = o->mappings[slot].interface_name;
        } else { o->invalid = 1; }
        char packet_count[32];
        observer_inflight_packets(conn, p->path_id, packet_count, sizeof(packet_count));
        char selected[6144] = {0}, metrics[4096] = {0};
        if (!observer_path_metrics(conn, p, metrics, sizeof(metrics))) { o->invalid = 1; }
        if (!xqc_adaptive_observer_path_json(conn, p->path_id, selected, sizeof(selected))) {
            snprintf(selected, sizeof(selected), ",\"score\":null,\"score_missing_reason\":\"no_adaptive_path_state\"");
        }
        int n = snprintf(out + used, cap - used,
            "%s{\"path_id\":%"PRIu64",\"mapping_generation\":%"PRIu64",\"path_index\":%u,"
            "\"interface_name\":\"%s\",\"inflight_packets\":%s,\"inflight_packets_reason\":%s,"
            "\"local_address\":\"%s\",\"peer_address\":\"%s\",\"path_state\":%d,\"app_status\":%d,"
            "\"cwnd_bytes\":%"PRIu64",\"effective_cwnd_bytes\":%"PRIu64","
            "\"inflight_bytes\":%"PRIu64",\"scheduled_bytes\":%"PRIu64","
            "\"occupied_bytes\":%"PRIu64",\"headroom_bytes\":%"PRIu64",\"srtt_us\":%"PRIu64","
            "\"wire_sent_bytes\":%"PRIu64",\"stream_packet_sent_bytes\":%"PRIu64","
            "\"retrans_sent_bytes\":%"PRIu64",\"reinject_sent_bytes\":%"PRIu64","
            "\"delivered_quic_bytes\":%"PRIu64",\"reference_packet_bytes\":1200,\"cwnd_eligible_ref\":%s%s%s}",
            index ? "," : "", p->path_id, generation, index, interface_name, packet_count,
            !strcmp(packet_count, "null") ? "\"scan_limit\"" : "null", local, peer, p->path_state, p->app_path_status,
            raw, eff, i, z, occupied, eff > occupied ? eff - occupied : 0,
            (uint64_t)ctl->ctl_srtt, ctl->ctl_bytes_send, ctl->ctl_app_bytes_send,
            ctl->ctl_retrans_bytes_send, ctl->ctl_reinjected_bytes_send, ctl->ctl_delivered,
            eff >= occupied && eff - occupied >= 1200 ? "true" : "false", selected, metrics);
        if (n < 0 || (size_t)n >= cap - used) { conn->observer->invalid = 1; break; }
        used += (size_t)n; ++index;
    }
    return used;
}

void
xqc_observer_sample(xqc_engine_t *engine, const xqc_cid_t *cid, const char *kind,
    uint64_t scheduled, uint64_t interval, uint64_t missed)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    if (!conn || !conn->observer) { return; }
    char *paths = conn->observer->paths_record, *scheduler = conn->observer->scheduler_record;
    if (!strcmp(kind, "end")) { xqc_adaptive_observer_task_end(conn); }
    char *body = conn->observer->body_record;
    paths[0] = scheduler[0] = body[0] = 0;
    observer_paths(conn, paths, sizeof(conn->observer->paths_record));
    if (!xqc_adaptive_observer_json(conn, scheduler, sizeof(conn->observer->scheduler_record))) {
        const char *name = "other";
        const xqc_scheduler_callback_t *callback = conn->scheduler_callback;
        if (callback != NULL) {
            if (callback->xqc_scheduler_get_path == xqc_minrtt_scheduler_cb.xqc_scheduler_get_path) {
                name = "minrtt";
            } else if (callback->xqc_scheduler_get_path == xqc_original_minrtt_scheduler_cb.xqc_scheduler_get_path) {
                name = "original_minrtt";
            } else if (callback->xqc_scheduler_get_path == xqc_peekaboo_scheduler_cb.xqc_scheduler_get_path) {
                name = "peekaboo";
            } else if (callback->xqc_scheduler_get_path == xqc_blest_scheduler_cb.xqc_scheduler_get_path) {
                name = "blest";
            } else if (callback->xqc_scheduler_get_path == xqc_ecf_scheduler_cb.xqc_scheduler_get_path) {
                name = "ecf";
            } else if (callback->xqc_scheduler_get_path == xqc_damps_scheduler_cb.xqc_scheduler_get_path) {
                name = "damps";
            } else if (callback->xqc_scheduler_get_path == xqc_cadamps_scheduler_cb.xqc_scheduler_get_path) {
                name = "cadamps";
            }
        }
        snprintf(scheduler, sizeof(conn->observer->scheduler_record), "\"scheduler_name\":\"%s\",\"primary_valid\":false,"
            "\"primary_path_id\":null,\"secondary_path_id\":null,\"target_secondary_pct\":null,"
            "\"adaptive_phase\":\"not_applicable\",\"role_epoch\":null", name);
    }
    uint64_t now = observer_now(conn->observer);
    snprintf(body, sizeof(conn->observer->body_record),
        "\"scheduled_mono_us\":%"PRIu64",\"interval_us\":%"PRIu64",\"lateness_us\":%"PRIu64","
        "\"missed_intervals\":%"PRIu64",\"connection_send_limit_bytes\":%"PRIu64","
        "\"connection_sent_offset_bytes\":%"PRIu64",\"paths\":[%s],%s,"
        "\"sent_bytes_basis\":\"encoded_QUIC_packet_bytes\",\"selected_bytes_basis\":\"scheduler_packet_size\"",
        scheduled, interval, now > scheduled ? now - scheduled : 0, missed,
        conn->conn_flow_ctl.fc_max_data_can_send, conn->conn_flow_ctl.fc_data_sent, paths, scheduler);
    size_t length = strlen(body);
    snprintf(body + length, sizeof(conn->observer->body_record) - length,
        ",\"post_write_us\":%"PRIu64",\"post_write_samples\":%"PRIu64","
        "\"post_write_bytes\":%"PRIu64",\"write_queue_bytes\":%"PRIu64",\"write_queue_depth\":%"PRIu64,
        conn->observer->write_cost_us, conn->observer->write_samples, conn->observer->write_bytes,
        conn->observer->queue_bytes, conn->observer->queue_depth);
    observer_aggregate(conn, NULL, now);
    length = strlen(body);
    snprintf(body + length, sizeof(conn->observer->body_record) - length,
        ",\"sum_B\":%"PRIu64",\"sum_B_peak_bytes\":%"PRIu64",\"sum_B_byte_us\":%"PRIu64","
        "\"any_stream_hol_us\":%"PRIu64",\"aggregate_from_us\":%"PRIu64","
        "\"aggregate_prebind_unobserved\":%s,\"aggregate_includes_unbound\":%s,\"aggregate_valid\":%s",
        conn->observer->sum_b, conn->observer->sum_b_peak, conn->observer->sum_b_byte_us,
        conn->observer->any_hol_us, conn->observer->aggregate_from_us,
        conn->observer->aggregate_prebind_unobserved ? "true" : "false",
        conn->observer->unbound_observed ? "true" : "false",
        conn->observer->unbound_observed || conn->observer->invalid || conn->observer->aggregate_prebind_unobserved ? "false" : "true");
    length = strlen(body);
    char first_body[32] = "null", last_body[32] = "null", body_hol[32] = "null", body_peak[32] = "null";
    xqc_observer_t *o = conn->observer;
    if (o->first_body_us) {
        snprintf(first_body, sizeof(first_body), "%"PRIu64, o->first_body_us);
        snprintf(last_body, sizeof(last_body), "%"PRIu64, o->last_body_us);
        snprintf(body_hol, sizeof(body_hol), "%"PRIu64, o->body_hol_at_last_us);
        snprintf(body_peak, sizeof(body_peak), "%"PRIu64, o->body_peak_at_last_bytes);
    }
    snprintf(body + length, sizeof(o->body_record) - length,
        ",\"body_received_bytes\":%"PRIu64",\"body_first_us\":%s,\"body_last_us\":%s,"
        "\"body_period_hol_union_us\":%s,\"body_period_sum_B_peak_bytes\":%s,"
        "\"body_bytes_basis\":\"unique_application_body_excluding_H3_framing\","
        "\"connection_flow_block_checks\":%"PRIu64",\"stream_flow_block_checks\":%"PRIu64","
        "\"headroom_basis\":\"max(0,effective_cwnd_bytes-inflight_bytes-scheduled_bytes)\",\"peer_path_id_namespace\":\"%s\"",
        o->body_bytes, first_body, last_body, body_hol, body_peak, o->flow_block_checks, o->stream_flow_block_checks,
        conn->enable_multipath && conn->conn_settings.multipath_version == XQC_MULTIPATH_10 ? "quic_multipath_10_shared" : "not_verified_shared");
    observer_emit(conn, 0, kind, body);
    xqc_list_head_t *pos;
    xqc_list_for_each(pos, &conn->conn_all_streams) {
        xqc_stream_t *stream = xqc_list_entry(pos, xqc_stream_t, all_stream_list);
        if (stream->observer && !stream->observer->state.ended) { observer_stream_record(stream, "stream_snapshot"); }
    }
}

void
xqc_observer_scheduler_snapshot(xqc_connection_t *conn, const char *kind, const char *reason)
{
    if (!conn || !conn->observer || conn->observer->task_complete) { return; }
    xqc_observer_t *o = conn->observer;
    observer_paths(conn, o->paths_record, sizeof(o->paths_record));
    if (!xqc_adaptive_observer_json(conn, o->scheduler_record, sizeof(o->scheduler_record))) {
        o->invalid = 1;
        return;
    }
    int n = snprintf(o->body_record, sizeof(o->body_record),
        "\"reason\":\"%s\",\"paths\":[%s],%s", reason, o->paths_record, o->scheduler_record);
    if (n < 0 || (size_t)n >= sizeof(o->body_record)) { o->invalid = 1; o->dropped++; return; }
    xqc_observer_event(conn, kind, o->body_record);
}

void
xqc_observer_path_state(xqc_path_ctx_t *path, int old_state, int old_status, const char *reason)
{
    xqc_connection_t *conn = path ? path->parent_conn : NULL;
    if (!conn || !conn->observer) { return; }
    char body[384];
    snprintf(body, sizeof(body), "\"path_id\":%"PRIu64",\"old_path_state\":%d,\"path_state\":%d,"
        "\"old_app_status\":%d,\"app_status\":%d,\"adaptive_phase_code\":%d,\"reason\":\"%s\"",
        path->path_id, old_state, path->path_state, old_status, path->app_path_status, conn->observer->phase, reason);
    xqc_observer_event(conn, "path_state_change", body);
}

void
xqc_observer_role(xqc_connection_t *conn, int valid, uint64_t primary,
    uint64_t secondary, double target, int phase)
{
    xqc_observer_t *o = conn->observer;
    if (!o) { return; }
    if (!o->role_initialized || o->role_valid != valid || o->primary_id != primary
        || o->secondary_id != secondary || o->target_pct != target || o->phase != phase) {
        int role_changed = !o->role_initialized || o->role_valid != valid
            || o->primary_id != primary || o->secondary_id != secondary;
        if (role_changed) { o->role_epoch++; }
        char primary_text[32] = "null", secondary_text[32] = "null", old_text[32] = "null", old_secondary[32] = "null";
        char old_target[32] = "null", old_phase[16] = "null";
        if (o->role_initialized) {
            snprintf(old_target, sizeof(old_target), "%.6f", o->target_pct);
            snprintf(old_phase, sizeof(old_phase), "%d", o->phase);
        }
        if (o->role_valid && o->secondary_id != UINT64_MAX) { snprintf(old_secondary, sizeof(old_secondary), "%"PRIu64, o->secondary_id); }
        if (valid) { snprintf(primary_text, sizeof(primary_text), "%"PRIu64, primary); }
        if (valid && secondary != UINT64_MAX) { snprintf(secondary_text, sizeof(secondary_text), "%"PRIu64, secondary); }
        if (o->role_valid) { snprintf(old_text, sizeof(old_text), "%"PRIu64, o->primary_id); }
        char *paths = o->paths_record, *body = o->body_record;
        paths[0] = body[0] = 0;
        observer_paths(conn, paths, sizeof(o->paths_record));
        const char *scheduler_name = conn->scheduler_callback
            && conn->scheduler_callback->xqc_scheduler_get_path
                == xqc_adaptive_v2_scheduler_cb.xqc_scheduler_get_path
            ? "adaptive-v2" : (xqc_ca_state(conn) ? "ca_adaptive" : "adaptive");
        snprintf(body, sizeof(o->body_record),
            "\"scheduler_name\":\"%s\",\"role_epoch\":%"PRIu64",\"primary_valid\":%s,\"old_primary_path_id\":%s,"
            "\"primary_path_id\":%s,\"secondary_path_id\":%s,"
            "\"target_secondary_pct\":%.6f,\"adaptive_phase_code\":%d,"
            "\"old_target_secondary_pct\":%s,\"old_secondary_path_id\":%s,\"old_adaptive_phase_code\":%s,"
            "\"reason\":\"%s\",\"paths\":[%s]",
            scheduler_name, o->role_epoch, valid ? "true" : "false", old_text, primary_text,
            secondary_text, target, phase, old_target, old_secondary, old_phase,
            o->control_reason ? o->control_reason : "scheduler_state_change", paths);
        xqc_observer_event(conn, role_changed ? "role_change" : "control_update", body);
        o->role_initialized = 1; o->role_valid = valid; o->primary_id = primary;
        o->secondary_id = secondary; o->target_pct = target; o->phase = phase;
        o->control_reason = NULL;
    }
}

void
xqc_observer_phase(xqc_engine_t *engine, const xqc_cid_t *cid, const char *phase,
    uint64_t bytes, uint64_t depth, uint64_t cost)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    if (!conn || !conn->observer) { return; }
    xqc_observer_t *o = conn->observer;
    if (cost == UINT64_MAX) { o->invalid = 1; cost = 0; }
    if (!strcmp(phase, "task_end")) {
        xqc_list_head_t *pos;
        xqc_list_for_each(pos, &conn->conn_all_streams) {
            xqc_stream_t *stream = xqc_list_entry(pos, xqc_stream_t, all_stream_list);
            xqc_observer_stream_end(stream, "task_end");
        }
    }
    if (!strcmp(phase, "post_write")) {
        if (!bytes) { return; }
        o->write_cost_us = xqc_observer_add(o->write_cost_us, cost, &o->invalid);
        o->write_bytes = xqc_observer_add(o->write_bytes, bytes, &o->invalid);
        o->write_samples++; return;
    }
    if (!strcmp(phase, "write_queue")) { o->queue_bytes = bytes; o->queue_depth = depth; return; }
    char body[512];
    snprintf(body, sizeof(body), "\"phase_name\":\"%s\",\"bytes\":%"PRIu64","
        "\"queue_depth\":%"PRIu64",\"cost_us\":%"PRIu64, phase, bytes, depth, cost);
    xqc_observer_event(conn, "phase_end", body);
}

void
xqc_observer_destroy(xqc_connection_t *conn)
{
    if (!conn || !conn->observer) { return; }
    xqc_list_head_t *pos;
    xqc_list_for_each(pos, &conn->conn_all_streams) {
        xqc_stream_t *stream = xqc_list_entry(pos, xqc_stream_t, all_stream_list);
        xqc_observer_stream_end(stream, "observer_end");
        if (stream->observer) {
            free(stream->observer->state.ranges); free(stream->observer); stream->observer = NULL;
        }
    }
    free(conn->observer); conn->observer = NULL;
}

void
xqc_observer_detach(xqc_engine_t *engine, const xqc_cid_t *cid)
{
    xqc_observer_destroy(observer_conn(engine, cid));
}

int
xqc_observer_checkpoint_metadata(xqc_engine_t *engine, const xqc_cid_t *cid,
    char *out, size_t capacity)
{
    xqc_connection_t *conn = observer_conn(engine, cid);
    if (!conn || !conn->observer || !out || !capacity) { return -1; }
    xqc_observer_t *o = conn->observer;
    int n = snprintf(out, capacity,
        "\"attempt_id\":\"%s\",\"conn_uid\":\"%s\",\"endpoint\":\"%s\","
        "\"transport_seq\":%"PRIu64",\"event_seq\":%"PRIu64",\"observer_valid\":%s,\"task_complete\":true",
        o->attempt, o->uid, o->endpoint, o->seq, o->event_seq,
        o->invalid || o->dropped ? "false" : "true");
    if (n < 0 || (size_t)n >= capacity) { return -1; }
    o->task_complete = 1;
    return 0;
}
