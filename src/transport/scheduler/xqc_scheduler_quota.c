/* Independent implementation of the Adaptive Q1 GET sender policy.
 * Keep legacy Q1 available as the reference when changing this scheduler. */
#include <xquic/xqc_observer_clock.h>
#include "xqc_scheduler_quota.h"
#include "src/transport/xqc_engine.h"
#include "src/transport/xqc_stream.h"
#include "src/transport/scheduler/xqc_scheduler_common.h"
#include "src/transport/xqc_multipath.h"
#include "src/transport/xqc_packet_out.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/common/xqc_time.h"
#include "src/congestion_control/xqc_bbr_common.h"

#include <inttypes.h>
#include "src/transport/xqc_observer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XQC_QUOTA_DEFAULT_QUEUE_US              10000
#define XQC_QUOTA_CAP_EMA_ALPHA              0.20
#define XQC_QUOTA_RATE_EMA_ALPHA             0.25
#define XQC_QUOTA_MIN_CAPACITY_BPS           1024.0
#define XQC_QUOTA_WARMUP_BYTES_PER_PATH      (256 * 1024)
#define XQC_QUOTA_WARMUP_DELIVERED_MIN       (64 * 1024)
#define XQC_QUOTA_WARMUP_MIN_US              500000
#define XQC_QUOTA_WARMUP_MAX_US              800000
#define XQC_QUOTA_ADJUST_INTERVAL_US          500000
#define XQC_QUOTA_PRIMARY_HOLD_US             1000000
#define XQC_QUOTA_SWITCH_MARGIN               1.20
#define XQC_QUOTA_SWITCH_STREAK               3
#define XQC_QUOTA_PROBE_MIN_PCT               0.0
#define XQC_QUOTA_PROBE_FLOOR_PCT             5.0
#define XQC_QUOTA_PROBE_MAX_PCT               45.0
#define XQC_QUOTA_PROBE_STEP_PCT              5.0
#define XQC_QUOTA_WINDOW_MAX_BYTES            (1024 * 1024)
#define XQC_QUOTA_WINDOW_MAX_US               500000
#define XQC_QUOTA_QUEUE_BAD_RATIO             1.75

typedef enum {
    XQC_QUOTA_PHASE_WAIT_PATHS = 0,
    XQC_QUOTA_PHASE_WARMUP,
    XQC_QUOTA_PHASE_BULK,
} xqc_quota_phase_t;

typedef enum {
    XQC_QUOTA_PICK_NONE = 0,
    XQC_QUOTA_PICK_WARMUP,
    XQC_QUOTA_PICK_PRIMARY,
    XQC_QUOTA_PICK_PROBE,
    XQC_QUOTA_PICK_CWND_FALLBACK,
    XQC_QUOTA_PICK_REINJECT_FALLBACK,
    XQC_QUOTA_PICK_BEST_FALLBACK,
    XQC_QUOTA_PICK_SINGLE,
    XQC_QUOTA_PICK_ORIGINAL,
} xqc_quota_pick_reason_t;

typedef struct {
    xqc_bool_t  in_use;
    uint64_t    path_id;
    uint64_t    min_srtt;
    uint64_t    init_delivered;
    uint64_t    last_delivered;
    xqc_usec_t  last_delivered_time;
    uint64_t    warmup_sent_base;
    uint64_t    warmup_sent_final;
    uint64_t    warmup_delivered_final;
    uint64_t    window_sent_base;
    uint64_t    adjust_sent_base;
    uint64_t    adjust_delivered_base;
    double      delivery_rate_ema;
    double      capacity_ema;
    double      score;
    uint64_t    score_bw_Bps, score_srtt_us, score_min_srtt_us, score_updated_us;
    double      score_queue_ratio, score_loss_pct;
    int         score_rtt_measured;
    uint64_t    delivery_ema_samples;
    uint64_t    warmup_delivery_ema_base, warmup_delivery_ema_final;
    xqc_observer_feedback_t warmup_feedback_base, warmup_feedback_final;
    int         warmup_feedback_valid, warmup_feedback_frozen;
    uint64_t    blocked_count;
    xqc_bool_t  diag_base_valid;
    uint64_t    diag_sent_base;
    uint64_t    diag_app_sent_base;
    uint64_t    diag_delivered_base;
    uint64_t    diag_reinject_base;
    uint64_t    diag_retrans_base;
    unsigned    diag_lost_base;
    uint64_t    observer_evaluation_us, observer_packet_bytes;
    int         observer_block_reason, observer_check_cwnd, observer_reinject_excluded;
    uint64_t    observer_reason_count[9];
    uint64_t    observer_reason_bytes[9];
    uint64_t    selected_count;
    uint64_t    selected_bytes;
    uint64_t    primary_pick_count;
    uint64_t    probe_pick_count;
    uint64_t    cwnd_fallback_pick_count;
    uint64_t    reinject_fallback_pick_count;
    uint64_t    warmup_pick_count;
    uint64_t    single_pick_count;
    uint64_t    best_fallback_pick_count;
    uint64_t    original_pick_count;
    uint64_t    reinject_pick_count;
    uint64_t    reinject_selected_bytes;
} xqc_quota_path_state_t;

typedef struct {
    xqc_path_ctx_t              *path;
    xqc_quota_path_state_t   *state;
    xqc_send_ctl_t              *ctl;
    uint64_t                     path_id;
    uint64_t                     srtt;
    uint64_t                     cwnd;
    uint64_t                     inflight;
    uint64_t                     sent_total;
    uint64_t                     delivered_total;
    uint64_t                     warmup_sent;
    uint64_t                     window_sent;
    double                       capacity;
    double                       score;
    double                       queue_ratio;
    xqc_bool_t                   can_send;
    xqc_bool_t                   excluded_by_reinject;
    xqc_sched_path_eval_t        cwnd_eval;
} xqc_quota_candidate_t;

typedef struct {
    xqc_quota_path_state_t    states[XQC_MAX_PATHS_COUNT];
    xqc_quota_phase_t         phase;
    xqc_usec_t                   phase_start_us;
    xqc_usec_t                   warmup_elapsed_us;
    uint64_t                     warmup_config_us;
    uint64_t                     warmup_observed_start_us, warmup_observed_end_us;
    const char                  *warmup_exit_reason;
    xqc_usec_t                   window_start_us;
    xqc_usec_t                   adjust_start_us;
    uint64_t                     primary_path_id;
    xqc_bool_t                   primary_valid;
    xqc_usec_t                   primary_since_us;
    uint64_t                     challenger_path_id;
    unsigned                     challenger_streak;
    double                       probe_pct;
    double                       primary_baseline_rate;
    xqc_bool_t                   probe_trial_active;
    double                       probe_before_trial;
    double                       probe_trial_reference_rate;
    unsigned                     probe_cooldown;
    uint64_t                     pick_count;
    xqc_usec_t                   diag_start_us;
    xqc_bool_t                   diag_emitted;
    uint64_t                     primary_pick_count;
    uint64_t                     probe_pick_count;
    uint64_t                     cwnd_fallback_pick_count;
    uint64_t                     reinject_fallback_pick_count;
    uint64_t                     warmup_pick_count;
    uint64_t                     single_pick_count;
    uint64_t                     best_fallback_pick_count;
    uint64_t                     original_pick_count;
    uint64_t                     reinject_pick_count;
    uint64_t                     no_sendable_count;
    uint64_t                     primary_select_count;
    uint64_t                     primary_switch_count;
    uint64_t                     adjust_count;
    uint64_t                     probe_increase_count;
    uint64_t                     probe_decrease_count;
    uint64_t                     trial_keep_count;
    uint64_t                     trial_revert_count;
    uint64_t                     primary_queue_shift_count;
    uint64_t                     secondary_queue_reduce_count;
    double                       min_probe_pct;
    double                       max_probe_pct;
    int                          observer_enabled;
    uint64_t                     observer_reason_count[9];
    uint64_t                     observer_reason_bytes[9];
    uint64_t                     observer_no_sendable_calls;
    uint64_t                     observer_reinject_bytes;
    uint64_t                     observer_real_bytes;
    uint64_t                     observer_reserved_bytes;
    uint64_t                     observer_secondary_id;
    xqc_sched_diag_t             sched_diag;
    uint64_t                     both_sendable;
    uint64_t                     primary_only;
    uint64_t                     secondary_only;
    uint64_t                     neither_sendable;
    uint64_t                     probe_considered;
    uint64_t                     probe_selected;
    uint64_t                     probe_denied_secondary_cwnd;
    uint64_t                     probe_denied_secondary_reinject;
    uint64_t                     probe_denied_secondary_other;
    uint64_t                     probe_denied_share_limit;
    uint64_t                     probe_denied_no_secondary;
    uint64_t                     fallback_real_inflight;
    uint64_t                     fallback_scheduled_reservation;
    uint32_t                     queue_us;
    uint64_t                     conn_uid;
    uint64_t                     paused_packet_uid, pause_since, wake_due;
    uint64_t                     pause_count, paused_us, bypass_count, wakeup_count;
    uint64_t                     top_up_count, top_up_bytes;
    uint64_t                     pause_paths[2];
    unsigned                     progress;
    int                          paused, top_up_only;
    xqc_arrival_sink_pt          sink;
    void                        *sink_data;
} xqc_quota_scheduler_t;


enum { XQC_QUOTA_ALLOW = 1, XQC_QUOTA_TOP_UP = 2, XQC_QUOTA_UNAVAILABLE = 4 };

uint32_t
xqc_quota_configured_us(void)
{
    const char *value = getenv("XQC_QUOTA_US");
    if (!value) {
        return XQC_QUOTA_DEFAULT_QUEUE_US;
    }
    if (!*value || strspn(value, "0123456789") != strlen(value)) {
        return 0;
    }
    unsigned long long us = strtoull(value, NULL, 10);
    return us <= UINT32_MAX ? (uint32_t)us : 0;
}

int
xqc_quota_active(const xqc_connection_t *conn)
{
    return conn && conn->scheduler && conn->scheduler_callback
        && conn->scheduler_callback->xqc_scheduler_get_path
            == xqc_quota_scheduler_cb.xqc_scheduler_get_path;
}

void
xqc_quota_frame_written(xqc_stream_t *stream, xqc_packet_out_t *packet, size_t written)
{
    /* A merged STREAM frame is body-only only if every append was body data. */
    for (unsigned i = 0; i < XQC_MAX_STREAM_FRAME_IN_PO; ++i) {
        xqc_po_stream_frame_t *frame = &packet->po_stream_frames[i];
        if (frame->ps_is_used && frame->ps_stream_id == stream->stream_id
            && frame->ps_offset + frame->ps_length == stream->stream_send_offset + written)
        {
            int body = stream->quota_get_body && stream->arrival_writing_body && written;
            frame->ps_arrival_body = frame->ps_offset < stream->stream_send_offset
                ? frame->ps_arrival_body && body : body;
        }
    }
}

static int
xqc_quota_body_packet(xqc_connection_t *conn, const xqc_packet_out_t *packet)
{
    if (packet->po_pkt.pkt_type != XQC_PTYPE_SHORT_HEADER || packet->po_origin
        || packet->po_path_flag
        || (packet->po_flag & (XQC_POF_LOST | XQC_POF_TLP | XQC_POF_RETRANSED | XQC_POF_RESEND
            | XQC_POF_REINJECTED_ORIGIN | XQC_POF_REINJECTED_REPLICA | XQC_POF_REINJECT_DIFF_PATH
            | XQC_POF_PMTUD_PROBING | XQC_POF_QOS_PROBING | XQC_POF_USE_FEC))
        || (packet->po_frame_types & ~(XQC_FRAME_BIT_STREAM | XQC_FRAME_BIT_PADDING))
        || !(packet->po_frame_types & XQC_FRAME_BIT_STREAM))
    {
        return 0;
    }
    const xqc_po_stream_frame_t *frame = &packet->po_stream_frames[0];
    if (!frame->ps_is_used || !frame->ps_length || frame->ps_is_reset
        || !frame->ps_arrival_body || packet->po_stream_frames[1].ps_is_used)
    {
        return 0;
    }
    xqc_stream_t *stream = xqc_find_stream_by_id(frame->ps_stream_id, conn->streams_hash);
    return stream && stream->quota_get_body && stream->stream_priority != XQC_STREAM_PRI_HIGH;
}

static int
xqc_quota_eligible(xqc_connection_t *c, xqc_packet_out_t *p, size_t count, int reinject)
{
    return xqc_quota_active(c) && ((xqc_quota_scheduler_t *)c->scheduler)->queue_us && !reinject && count == 2
        && p && p->po_arrival_uid && !c->conn_settings.enable_encode_fec
        && xqc_list_empty(&c->conn_send_queue->sndq_send_packets_high_pri) && xqc_quota_body_packet(c, p);
}

static unsigned
xqc_quota_path_allow(xqc_quota_scheduler_t *quota, xqc_path_ctx_t *path, uint64_t size)
{
    xqc_send_ctl_t *ctl = path->path_send_ctl;
    xqc_pacing_t *pacing = &ctl->ctl_pacing;
    uint64_t rate = xqc_send_ctl_get_pacing_rate(ctl);
    if (!pacing->pacing_on || !rate || rate > UINT64_MAX / quota->queue_us) {
        return XQC_QUOTA_ALLOW | XQC_QUOTA_TOP_UP | XQC_QUOTA_UNAVAILABLE;
    }
    uint64_t budget = xqc_timer_is_set(&ctl->path_timer_manager, XQC_TIMER_PACING)
        ? 0 : pacing->bytes_budget;
    uint64_t horizon_bytes = rate * quota->queue_us / 1000000;
    uint64_t limit = xqc_max(size, budget + horizon_bytes);
    uint64_t scheduled = path->path_schedule_bytes;
    if (scheduled > limit - size) {
        return 0;
    }
    return XQC_QUOTA_ALLOW | (scheduled <= budget ? XQC_QUOTA_TOP_UP : 0);
}

static unsigned
xqc_quota_allow(xqc_connection_t *c, xqc_path_ctx_t *path, uint64_t size)
{
    xqc_quota_scheduler_t *quota = c->scheduler;
    unsigned allow = xqc_quota_path_allow(quota, path, size);
    quota->bypass_count += (allow & XQC_QUOTA_UNAVAILABLE) != 0;
    return allow;
}

static void
xqc_quota_record_top_up(xqc_connection_t *conn, uint64_t packet_size)
{
    xqc_quota_scheduler_t *quota = conn->scheduler;
    quota->top_up_count++;
    quota->top_up_bytes += packet_size;
}

static void
xqc_quota_finish_pause(xqc_quota_scheduler_t *quota, xqc_usec_t now)
{
    if (quota->paused_packet_uid) {
        quota->paused_us += now - quota->pause_since;
        quota->paused_packet_uid = 0;
    }
    quota->paused = 0;
    quota->wake_due = 0;
    quota->progress = 0;
}

static void
xqc_quota_pause(xqc_connection_t *c, xqc_packet_out_t *p, xqc_path_ctx_t *primary,
    xqc_path_ctx_t *secondary, int top_up, xqc_usec_t now)
{
    xqc_quota_scheduler_t *quota = c->scheduler;
    if (quota->paused_packet_uid != p->po_arrival_uid) {
        xqc_quota_finish_pause(quota, now);
        quota->paused_packet_uid = p->po_arrival_uid;
        quota->pause_since = now;
        quota->pause_count++;
    }
    quota->paused = 1;
    quota->top_up_only = top_up;
    quota->pause_paths[0] = primary->path_id;
    quota->pause_paths[1] = secondary->path_id;
    quota->progress = 0;
}

void
xqc_quota_scan(xqc_connection_t *c, xqc_list_head_t *head, xqc_usec_t now)
{
    xqc_quota_scheduler_t *quota = xqc_quota_active(c) ? c->scheduler : NULL;
    if (!quota || !quota->paused_packet_uid) return;
    quota->paused = 0;
    quota->wake_due = 0;
    xqc_packet_out_t *first = xqc_list_empty(head) ? NULL
        : xqc_list_entry(head->next, xqc_packet_out_t, po_list);
    if (!first || first->po_arrival_uid != quota->paused_packet_uid) {
        xqc_quota_finish_pause(quota, now);
    }
}

xqc_usec_t
xqc_quota_wakeup(xqc_connection_t *c, xqc_usec_t next)
{
    xqc_quota_scheduler_t *quota = xqc_quota_active(c) ? c->scheduler : NULL;
    if (!quota || !quota->paused || !quota->progress) return next;
    if (quota->wake_due) return xqc_min(next, quota->wake_due);

    xqc_list_head_t *head = &c->conn_send_queue->sndq_send_packets;
    if (xqc_list_empty(head)) return next;
    xqc_packet_out_t *p = xqc_list_entry(head->next, xqc_packet_out_t, po_list);
    if (p->po_arrival_uid != quota->paused_packet_uid) return next;

    xqc_list_head_t *pos;
    xqc_list_for_each(pos, &c->conn_paths_list) {
        xqc_path_ctx_t *path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        unsigned bit = path->path_id == quota->pause_paths[0] ? 1U
            : path->path_id == quota->pause_paths[1] ? 2U : 0;
        if (!(quota->progress & bit) || !xqc_scheduler_path_eligible(path, p, 0)
            || (path->path_flag & XQC_PATH_FLAG_SOCKET_ERROR)
            || !xqc_scheduler_evaluate_path(path, p, 1, NULL))
        {
            continue;
        }
        unsigned needed = bit == 2 && quota->top_up_only ? XQC_QUOTA_TOP_UP : XQC_QUOTA_ALLOW;
        if (xqc_quota_path_allow(quota, path, p->po_used_size) & needed) {
            xqc_usec_t due = xqc_monotonic_timestamp() + 1000;
            if (next > due) {
                quota->wake_due = due;
                quota->wakeup_count++;
                return due;
            }
            break;
        }
    }
    return next;
}


void
xqc_quota_packet_done(xqc_connection_t *conn, const xqc_packet_out_t *packet, xqc_usec_t now)
{
    if (xqc_quota_active(conn)) {
        xqc_quota_scheduler_t *quota = conn->scheduler;
        if (quota->paused_packet_uid && quota->paused_packet_uid == packet->po_arrival_uid) {
            xqc_quota_finish_pause(quota, now ? now : xqc_monotonic_timestamp());
        }
    }
}

void
xqc_quota_path_reset(xqc_connection_t *conn, uint64_t id)
{
    if (xqc_quota_active(conn)) {
        xqc_quota_scheduler_t *quota = conn->scheduler;
        if (quota->paused_packet_uid && (quota->pause_paths[0] == id || quota->pause_paths[1] == id)) {
            xqc_quota_finish_pause(quota, xqc_monotonic_timestamp());
        }
    }
}

void
xqc_quota_socket_result(xqc_connection_t *conn, xqc_path_ctx_t *path, int64_t result, uint64_t expected)
{
    if (!xqc_quota_active(conn)) {
        return;
    }
    xqc_quota_scheduler_t *quota = conn->scheduler;
    if (!quota->paused) {
        return;
    }
    unsigned bit = path->path_id == quota->pause_paths[0] ? 1U
        : path->path_id == quota->pause_paths[1] ? 2U : 0U;
    if (result > 0 && (uint64_t)result == expected) {
        quota->progress |= bit;
    } else {
        quota->progress &= ~bit;
    }
}

static void
xqc_quota_emit(xqc_quota_scheduler_t *quota, const char *event)
{
    if (quota->sink) {
        quota->sink(quota->sink_data, 0, event);
    }
}

void
xqc_quota_conn_close(xqc_connection_t *conn)
{
    if (!xqc_quota_active(conn)) {
        return;
    }
    xqc_quota_scheduler_t *quota = conn->scheduler;
    xqc_quota_finish_pause(quota, xqc_monotonic_timestamp());
    if (quota->sink) {
        char event[640];
        snprintf(event, sizeof(event),
            "{\"family\":\"adaptive_arrival_events\",\"schema_version\":1,\"event\":\"summary\","
            "\"scheduler_variant\":\"quota\",\"conn_uid\":%"PRIu64",\"quota_pauses\":%"PRIu64","
            "\"quota_pause_us\":%"PRIu64",\"quota_bypasses\":%"PRIu64",\"quota_wakeups\":%"PRIu64","
            "\"quota_top_up_count\":%"PRIu64",\"quota_top_up_bytes\":%"PRIu64"}",
            quota->conn_uid, quota->pause_count, quota->paused_us, quota->bypass_count,
            quota->wakeup_count, quota->top_up_count, quota->top_up_bytes);
        xqc_quota_emit(quota, event);
        quota->sink = NULL;
        quota->sink_data = NULL;
    }
}

int
xqc_quota_attach_sink(xqc_engine_t *engine, const xqc_cid_t *cid, xqc_arrival_sink_pt sink, void *data)
{
    xqc_connection_t *conn = engine && cid ? xqc_engine_conns_hash_find(engine, cid, 's') : NULL;
    if (!xqc_quota_active(conn)) {
        return -1;
    }
    if (!sink) {
        xqc_quota_conn_close(conn);
        return 0;
    }
    xqc_quota_scheduler_t *quota = conn->scheduler;
    quota->conn_uid = conn->conn_create_time;
    for (unsigned i = 0; i < conn->scid_set.user_scid.cid_len; ++i) {
        quota->conn_uid = (quota->conn_uid ^ conn->scid_set.user_scid.cid_buf[i]) * 1099511628211ULL;
    }
    quota->sink = sink;
    quota->sink_data = data;
    char event[400];
    snprintf(event, sizeof(event),
        "{\"family\":\"adaptive_arrival_events\",\"schema_version\":1,\"event\":\"config\","
        "\"scheduler_name\":\"quota\",\"scheduler_variant\":\"quota\",\"mode\":\"off\","
        "\"quota_queue_us\":%u,\"conn_uid\":%"PRIu64"}", quota->queue_us, quota->conn_uid);
    xqc_quota_emit(quota, event);
    return 0;
}

int
xqc_quota_register_get(xqc_engine_t *engine, const xqc_cid_t *cid, uint64_t id, const char *transfer,
    uint32_t index, uint64_t offset, uint64_t length)
{
    xqc_connection_t *conn = engine && cid ? xqc_engine_conns_hash_find(engine, cid, 's') : NULL;
    if (!xqc_quota_active(conn) || !length) {
        return 0;
    }
    xqc_stream_t *stream = xqc_find_stream_by_id(id, conn->streams_hash);
    if (!stream || stream->quota_get_body) {
        return -1;
    }
    stream->quota_get_body = 1;
    xqc_quota_scheduler_t *quota = conn->scheduler;
    if (quota->sink) {
        char fallback[64], escaped[381], event[950];
        if (!transfer || !*transfer) {
            snprintf(fallback, sizeof(fallback), "stream-%"PRIu64, id);
            transfer = fallback;
        }
        char *output = escaped;
        for (unsigned i = 0; i < 190 && transfer[i]; ++i) {
            unsigned char ch = transfer[i];
            if (ch == '"' || ch == '\\') {
                *output++ = '\\';
            }
            *output++ = ch < 32 ? '_' : ch;
        }
        *output = '\0';
        snprintf(event, sizeof(event),
            "{\"family\":\"adaptive_arrival_events\",\"schema_version\":1,\"event\":\"stream_bind\","
            "\"conn_uid\":%"PRIu64",\"transfer_id\":\"%s\",\"request_index\":%u,\"stream_id\":%"PRIu64","
            "\"file_offset\":%"PRIu64",\"body_length\":%"PRIu64",\"direction\":\"get\","
            "\"payload_role\":\"GET_FILE_BODY\",\"actual_mono_us\":%"PRIu64"}",
            quota->conn_uid, escaped, index, id, offset, length, xqc_monotonic_timestamp());
        xqc_quota_emit(quota, event);
    }
    return 0;
}

static size_t
xqc_quota_scheduler_size(void)
{
    return sizeof(xqc_quota_scheduler_t);
}

static void
xqc_quota_scheduler_init(void *scheduler, xqc_log_t *log,
    xqc_scheduler_params_t *params)
{
    (void)log;
    xqc_quota_scheduler_t *quota = scheduler;
    if (quota == NULL) {
        return;
    }

    memset(quota, 0, sizeof(*quota));
    quota->warmup_config_us = params ? params->adaptive_warmup_us : 0;
    quota->queue_us = xqc_quota_configured_us();
    quota->phase = XQC_QUOTA_PHASE_WAIT_PATHS;
    quota->primary_path_id = UINT64_MAX;
    quota->challenger_path_id = UINT64_MAX;
    quota->probe_pct = XQC_QUOTA_PROBE_FLOOR_PCT;
    xqc_scheduler_diag_init(&quota->sched_diag, "quota", params);
}

static double
xqc_quota_clamp(double value, double low, double high)
{
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

static uint64_t
xqc_quota_delta_u64(uint64_t value, uint64_t base)
{
    return value >= base ? value - base : 0;
}

static size_t
xqc_quota_packet_size(xqc_packet_out_t *packet_out)
{
    return packet_out && packet_out->po_used_size > 0
        ? packet_out->po_used_size : 1200;
}

static xqc_quota_path_state_t *
xqc_quota_find_state(xqc_quota_scheduler_t *quota, uint64_t path_id)
{
    for (size_t i = 0; i < XQC_MAX_PATHS_COUNT; i++) {
        if (quota->states[i].in_use
            && quota->states[i].path_id == path_id)
        {
            return &quota->states[i];
        }
    }
    return NULL;
}

static void
xqc_quota_diag_reset(xqc_quota_scheduler_t *quota,
    xqc_quota_candidate_t *candidates, size_t count, xqc_usec_t now)
{
    quota->diag_start_us = now;
    quota->diag_emitted = XQC_FALSE;
    quota->pick_count = 0;
    quota->primary_pick_count = 0;
    quota->probe_pick_count = 0;
    quota->cwnd_fallback_pick_count = 0;
    quota->reinject_fallback_pick_count = 0;
    quota->warmup_pick_count = 0;
    quota->single_pick_count = 0;
    quota->best_fallback_pick_count = 0;
    quota->original_pick_count = 0;
    quota->reinject_pick_count = 0;
    quota->no_sendable_count = 0;
    quota->primary_select_count = 0;
    quota->primary_switch_count = 0;
    quota->adjust_count = 0;
    quota->probe_increase_count = 0;
    quota->probe_decrease_count = 0;
    quota->trial_keep_count = 0;
    quota->trial_revert_count = 0;
    quota->primary_queue_shift_count = 0;
    quota->secondary_queue_reduce_count = 0;
    quota->min_probe_pct = quota->probe_pct;
    quota->max_probe_pct = quota->probe_pct;

    for (size_t i = 0; i < XQC_MAX_PATHS_COUNT; i++) {
        xqc_quota_path_state_t *state = &quota->states[i];
        state->diag_base_valid = XQC_FALSE;
        state->blocked_count = 0;
        state->warmup_sent_final = 0;
        state->warmup_delivered_final = 0;
        state->selected_count = 0;
        state->selected_bytes = 0;
        state->primary_pick_count = 0;
        state->probe_pick_count = 0;
        state->cwnd_fallback_pick_count = 0;
        state->reinject_fallback_pick_count = 0;
        state->warmup_pick_count = 0;
        state->single_pick_count = 0;
        state->best_fallback_pick_count = 0;
        state->original_pick_count = 0;
        state->reinject_pick_count = 0;
        state->reinject_selected_bytes = 0;
    }

    for (size_t i = 0; i < count; i++) {
        xqc_quota_path_state_t *state = candidates[i].state;
        xqc_send_ctl_t *ctl = candidates[i].ctl;
        if (state == NULL || ctl == NULL) {
            continue;
        }
        state->diag_base_valid = XQC_TRUE;
        state->diag_sent_base = ctl->ctl_bytes_send;
        state->diag_app_sent_base = ctl->ctl_app_bytes_send;
        state->diag_delivered_base = ctl->ctl_delivered;
        state->diag_reinject_base = ctl->ctl_reinjected_bytes_send;
        state->diag_retrans_base = ctl->ctl_retrans_bytes_send;
        state->diag_lost_base = ctl->ctl_lost_count;
    }
}

static void
xqc_quota_diag_record_pick(xqc_quota_scheduler_t *quota,
    xqc_quota_candidate_t *selected, size_t packet_size,
    xqc_quota_pick_reason_t reason, int reinject)
{
    if (quota == NULL || selected == NULL || selected->state == NULL) {
        return;
    }

    xqc_quota_path_state_t *state = selected->state;
    quota->pick_count++;
    if (quota->observer_enabled && (unsigned)reason < 9) {
        quota->observer_reason_count[reason]++;
        state->observer_reason_count[reason]++;
        state->observer_reason_bytes[reason] += packet_size;
        quota->observer_reason_bytes[reason] += packet_size;
    }
    if (quota->observer_enabled && reinject) { quota->observer_reinject_bytes += packet_size; }
    state->selected_count++;
    state->selected_bytes += packet_size;

    switch (reason) {
    case XQC_QUOTA_PICK_WARMUP:
        quota->warmup_pick_count++;
        state->warmup_pick_count++;
        break;
    case XQC_QUOTA_PICK_PRIMARY:
        quota->primary_pick_count++;
        state->primary_pick_count++;
        break;
    case XQC_QUOTA_PICK_PROBE:
        quota->probe_pick_count++;
        state->probe_pick_count++;
        break;
    case XQC_QUOTA_PICK_CWND_FALLBACK:
        quota->cwnd_fallback_pick_count++;
        state->cwnd_fallback_pick_count++;
        break;
    case XQC_QUOTA_PICK_REINJECT_FALLBACK:
        quota->reinject_fallback_pick_count++;
        state->reinject_fallback_pick_count++;
        break;
    case XQC_QUOTA_PICK_BEST_FALLBACK:
        quota->best_fallback_pick_count++;
        state->best_fallback_pick_count++;
        break;
    case XQC_QUOTA_PICK_SINGLE:
        quota->single_pick_count++;
        state->single_pick_count++;
        break;
    case XQC_QUOTA_PICK_ORIGINAL:
        quota->original_pick_count++;
        state->original_pick_count++;
        break;
    default:
        break;
    }

    if (reinject) {
        quota->reinject_pick_count++;
        state->reinject_pick_count++;
        state->reinject_selected_bytes += packet_size;
    }
}

static xqc_quota_path_state_t *
xqc_quota_get_state(xqc_quota_scheduler_t *quota,
    xqc_path_ctx_t *path, xqc_usec_t now)
{
    xqc_quota_path_state_t *free_slot = NULL;

    for (size_t i = 0; i < XQC_MAX_PATHS_COUNT; i++) {
        xqc_quota_path_state_t *state = &quota->states[i];
        if (state->in_use && state->path_id == path->path_id) {
            return state;
        }
        if (!state->in_use && free_slot == NULL) {
            free_slot = state;
        }
    }

    if (free_slot == NULL || path->path_send_ctl == NULL) {
        return NULL;
    }

    xqc_send_ctl_t *ctl = path->path_send_ctl;
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->in_use = XQC_TRUE;
    free_slot->path_id = path->path_id;
    free_slot->min_srtt = UINT64_MAX;
    free_slot->init_delivered = ctl->ctl_delivered;
    free_slot->last_delivered = ctl->ctl_delivered;
    free_slot->last_delivered_time = ctl->ctl_delivered_time > 0
        ? ctl->ctl_delivered_time : now;
    free_slot->warmup_sent_base = ctl->ctl_bytes_send;
    free_slot->window_sent_base = ctl->ctl_bytes_send;
    free_slot->adjust_sent_base = ctl->ctl_bytes_send;
    free_slot->adjust_delivered_base = ctl->ctl_delivered;
    if (quota->diag_start_us > 0) {
        free_slot->diag_base_valid = XQC_TRUE;
        free_slot->diag_sent_base = ctl->ctl_bytes_send;
        free_slot->diag_app_sent_base = ctl->ctl_app_bytes_send;
        free_slot->diag_delivered_base = ctl->ctl_delivered;
        free_slot->diag_reinject_base = ctl->ctl_reinjected_bytes_send;
        free_slot->diag_retrans_base = ctl->ctl_retrans_bytes_send;
        free_slot->diag_lost_base = ctl->ctl_lost_count;
    }
    return free_slot;
}

static void
xqc_quota_reclaim_stale_states(xqc_quota_scheduler_t *quota,
    xqc_connection_t *conn)
{
    for (size_t i = 0; i < XQC_MAX_PATHS_COUNT; i++) {
        xqc_quota_path_state_t *state = &quota->states[i];
        if (!state->in_use) {
            continue;
        }

        xqc_bool_t found = XQC_FALSE;
        xqc_list_head_t *pos, *next;
        xqc_list_for_each_safe(pos, next, &conn->conn_paths_list) {
            xqc_path_ctx_t *path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
            if (path->path_id == state->path_id
                && path->path_state == XQC_PATH_STATE_ACTIVE)
            {
                found = XQC_TRUE;
                break;
            }
        }

        if (!found) {
            memset(state, 0, sizeof(*state));
        }
    }
}

static void
xqc_quota_refresh_candidate(xqc_quota_candidate_t *candidate,
    xqc_usec_t now)
{
    xqc_send_ctl_t *ctl = candidate->ctl;
    xqc_quota_path_state_t *state = candidate->state;
    uint64_t est_bw = xqc_send_ctl_get_est_bw(ctl);
    double sample = 0;
    double loss_rate;

    candidate->srtt = xqc_send_ctl_get_srtt(ctl);
    if (candidate->srtt == 0) {
        candidate->srtt = ctl->ctl_conn
            ? ctl->ctl_conn->conn_settings.initial_rtt : 1;
    }
    if (candidate->srtt == 0) {
        candidate->srtt = 1;
    }

    candidate->cwnd = 0;
    if (ctl->ctl_cong_callback
        && ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd)
    {
        candidate->cwnd =
            ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(ctl->ctl_cong);
    }
    candidate->inflight = ctl->ctl_bytes_in_flight
                        + candidate->path->path_schedule_bytes;
    candidate->sent_total = ctl->ctl_bytes_send;
    candidate->delivered_total = ctl->ctl_delivered;

    xqc_usec_t delivered_time = ctl->ctl_delivered_time > 0
        ? ctl->ctl_delivered_time : now;
    if (ctl->ctl_delivered > state->last_delivered
        && delivered_time > state->last_delivered_time)
    {
        double delivered_rate =
            (double)(ctl->ctl_delivered - state->last_delivered) * 1000000.0
            / (double)(delivered_time - state->last_delivered_time);
        if (state->delivery_rate_ema <= 0) {
            state->delivery_rate_ema = delivered_rate;
        } else {
            state->delivery_rate_ema =
                (1.0 - XQC_QUOTA_RATE_EMA_ALPHA) * state->delivery_rate_ema
                + XQC_QUOTA_RATE_EMA_ALPHA * delivered_rate;
        }
        state->last_delivered = ctl->ctl_delivered;
        state->last_delivered_time = delivered_time;
        if (ctl->ctl_conn->observer) {
            state->delivery_ema_samples++;
        }
    }

    if (state->delivery_rate_ema > 0 && est_bw > 0) {
        sample = 0.5 * state->delivery_rate_ema + 0.5 * (double)est_bw;
    } else if (state->delivery_rate_ema > 0) {
        sample = state->delivery_rate_ema;
    } else if (est_bw > 0) {
        sample = (double)est_bw;
    } else if (candidate->cwnd > 0) {
        sample = (double)candidate->cwnd * 1000000.0
               / (double)candidate->srtt;
    }

    if (sample < XQC_QUOTA_MIN_CAPACITY_BPS) {
        sample = XQC_QUOTA_MIN_CAPACITY_BPS;
    }
    if (state->capacity_ema <= 0) {
        state->capacity_ema = sample;
    } else {
        state->capacity_ema =
            (1.0 - XQC_QUOTA_CAP_EMA_ALPHA) * state->capacity_ema
            + XQC_QUOTA_CAP_EMA_ALPHA * sample;
    }

    if (candidate->srtt < state->min_srtt) {
        state->min_srtt = candidate->srtt;
    }
    candidate->queue_ratio = state->min_srtt == 0
        || state->min_srtt == UINT64_MAX ? 1.0
        : (double)candidate->srtt / (double)state->min_srtt;
    candidate->queue_ratio = xqc_quota_clamp(candidate->queue_ratio, 1.0, 4.0);

    loss_rate = xqc_path_recent_loss_rate(candidate->path);
    candidate->capacity = state->capacity_ema;
    candidate->score = candidate->capacity
        / (1.0 + 0.75 * (candidate->queue_ratio - 1.0));
    if (loss_rate > 0) {
        candidate->score = candidate->score * 100.0
                         / (100.0 + 4.0 * loss_rate);
    }
    state->score = candidate->score;
    if (ctl->ctl_conn->observer) {
        state->score_bw_Bps = est_bw;
        state->score_srtt_us = candidate->srtt;
        state->score_min_srtt_us = state->min_srtt;
        state->score_queue_ratio = candidate->queue_ratio;
        state->score_loss_pct = loss_rate;
        state->score_updated_us = xqc_observer_clock_us();
        state->score_rtt_measured = ctl->ctl_first_rtt_sample_time != 0;
        if (!state->score_updated_us) { ctl->ctl_conn->observer->invalid = 1; }
    }
    candidate->warmup_sent = xqc_quota_delta_u64(candidate->sent_total,
                                                     state->warmup_sent_base);
    candidate->window_sent = xqc_quota_delta_u64(candidate->sent_total,
                                                     state->window_sent_base);
}

static size_t
xqc_quota_collect_candidates(xqc_quota_scheduler_t *quota,
    xqc_connection_t *conn, xqc_packet_out_t *packet_out, int check_cwnd,
    int reinject, xqc_quota_candidate_t *available,
    xqc_quota_candidate_t *standby, xqc_path_ctx_t **original_path,
    xqc_bool_t *has_active, xqc_bool_t *has_sendable, xqc_usec_t now)
{
    size_t available_cnt = 0;
    size_t standby_cnt = 0;
    xqc_list_head_t *pos, *next;

    *original_path = NULL;
    *has_active = XQC_FALSE;
    *has_sendable = XQC_FALSE;

    xqc_quota_reclaim_stale_states(quota, conn);

    xqc_list_for_each_safe(pos, next, &conn->conn_paths_list) {
        xqc_path_ctx_t *path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        if (path->path_state != XQC_PATH_STATE_ACTIVE
            || path->app_path_status == XQC_APP_PATH_STATUS_FROZEN)
        {
            continue;
        }

        *has_active = XQC_TRUE;
        xqc_quota_path_state_t *state =
            xqc_quota_get_state(quota, path, now);
        if (state == NULL || path->path_send_ctl == NULL) {
            continue;
        }

        xqc_quota_candidate_t candidate;
        memset(&candidate, 0, sizeof(candidate));
        candidate.path = path;
        candidate.path_id = path->path_id;
        candidate.state = state;
        candidate.ctl = path->path_send_ctl;
        candidate.can_send = xqc_scheduler_evaluate_path(path,
            packet_out, check_cwnd, &candidate.cwnd_eval);
        xqc_scheduler_diag_record_evaluation(&quota->sched_diag, path,
            &candidate.cwnd_eval);
        if (quota->observer_enabled) {
            state->observer_evaluation_us = xqc_observer_clock_us();
            if (!state->observer_evaluation_us) { conn->observer->invalid = 1; }
            state->observer_packet_bytes = candidate.cwnd_eval.packet_size;
            state->observer_block_reason = candidate.cwnd_eval.block_reason;
            state->observer_check_cwnd = check_cwnd;
            state->observer_reinject_excluded = reinject && packet_out && packet_out->po_path_id == path->path_id;
        }
        if (!candidate.can_send) {
            state->blocked_count++;
        } else {
            *has_sendable = XQC_TRUE;
        }

        if (reinject && packet_out && packet_out->po_path_id == path->path_id) {
            *original_path = path;
            candidate.can_send = XQC_FALSE;
            candidate.excluded_by_reinject = XQC_TRUE;
        }

        xqc_quota_refresh_candidate(&candidate, now);
        if (path->app_path_status == XQC_APP_PATH_STATUS_AVAILABLE) {
            if (available_cnt < XQC_MAX_PATHS_COUNT) {
                available[available_cnt++] = candidate;
            }
        } else if (path->app_path_status == XQC_APP_PATH_STATUS_STANDBY) {
            if (standby_cnt < XQC_MAX_PATHS_COUNT) {
                standby[standby_cnt++] = candidate;
            }
        }
    }

    if (available_cnt > 0) {
        return available_cnt;
    }
    if (standby_cnt > 0) {
        memcpy(available, standby,
               standby_cnt * sizeof(xqc_quota_candidate_t));
    }
    return standby_cnt;
}

static xqc_quota_candidate_t *
xqc_quota_find_candidate(xqc_quota_candidate_t *candidates,
    size_t count, uint64_t path_id)
{
    for (size_t i = 0; i < count; i++) {
        if (candidates[i].path_id == path_id) {
            return &candidates[i];
        }
    }
    return NULL;
}

static xqc_quota_candidate_t *
xqc_quota_best_candidate(xqc_quota_candidate_t *candidates,
    size_t count, xqc_bool_t require_sendable)
{
    xqc_quota_candidate_t *best = NULL;
    for (size_t i = 0; i < count; i++) {
        if (require_sendable && !candidates[i].can_send) {
            continue;
        }
        if (best == NULL || candidates[i].score > best->score
            || (candidates[i].score >= best->score
                && candidates[i].srtt < best->srtt))
        {
            best = &candidates[i];
        }
    }
    return best;
}

static void
xqc_quota_reset_window(xqc_quota_scheduler_t *quota,
    xqc_quota_candidate_t *candidates, size_t count, xqc_usec_t now)
{
    quota->window_start_us = now;
    for (size_t i = 0; i < count; i++) {
        candidates[i].state->window_sent_base = candidates[i].sent_total;
        candidates[i].window_sent = 0;
    }
}

static double
xqc_quota_initial_probe_pct(xqc_quota_candidate_t *primary,
    xqc_quota_candidate_t *secondary)
{
    if (primary == NULL || secondary == NULL || primary->score <= 0) {
        return XQC_QUOTA_PROBE_FLOOR_PCT;
    }

    double ratio = secondary->score / primary->score;
    if (ratio >= 0.85) {
        return 40.0;
    }
    if (ratio >= 0.65) {
        return 20.0;
    }
    if (ratio >= 0.40) {
        return 10.0;
    }
    return XQC_QUOTA_PROBE_FLOOR_PCT;
}

static void
xqc_quota_diag_print_primary_paths(xqc_quota_scheduler_t *quota,
    xqc_quota_candidate_t *candidates, size_t count, xqc_usec_t now,
    const char *reason)
{
    if (!quota->sched_diag.enabled) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        xqc_send_ctl_t *ctl = candidates[i].ctl;
        uint8_t bbr_mode = 255, full_bw = 0;
        xqc_bbr_info_interface_t *info = ctl->ctl_cong_callback
            ? ctl->ctl_cong_callback->xqc_cong_ctl_info_cb : NULL;
        if (info && info->mode && info->full_bw_reached) {
            bbr_mode = info->mode(ctl->ctl_cong);
            full_bw = info->full_bw_reached(ctl->ctl_cong);
        }
        printf("[diag_quota_primary_path] reason=%s path=%" PRIu64
               " warmup_elapsed=%" PRIu64 " warmup_sent=%" PRIu64
               " warmup_delivered=%" PRIu64 " est_bw=%" PRIu64
               " cwnd=%" PRIu64 " inflight=%u scheduled=%u"
               " srtt=%" PRIu64 " app_limited_samples=%" PRIu64
               " non_app_limited_samples=%" PRIu64
               " bbr_mode=%u full_bw_reached=%u\n", reason,
               candidates[i].path_id,
               quota->warmup_elapsed_us > 0
                   ? quota->warmup_elapsed_us
                   : (quota->phase_start_us > 0
                       ? now - quota->phase_start_us : 0),
               quota->warmup_elapsed_us > 0
                   ? candidates[i].state->warmup_sent_final
                   : candidates[i].warmup_sent,
               quota->warmup_elapsed_us > 0
                   ? candidates[i].state->warmup_delivered_final
                   : xqc_quota_delta_u64(candidates[i].delivered_total,
                       candidates[i].state->init_delivered),
               xqc_send_ctl_get_est_bw(ctl), candidates[i].cwnd,
               ctl->ctl_bytes_in_flight,
               candidates[i].path->path_schedule_bytes,
               candidates[i].srtt, ctl->diag.sample_app_limited,
               ctl->diag.sample_non_app_limited, bbr_mode, full_bw);
    }
}

static void
xqc_quota_select_primary(xqc_quota_scheduler_t *quota,
    xqc_connection_t *conn, xqc_quota_candidate_t *candidates,
    size_t count, xqc_usec_t now, const char *reason)
{
    xqc_quota_candidate_t *primary =
        xqc_quota_best_candidate(candidates, count, XQC_FALSE);
    if (primary == NULL) {
        return;
    }

    xqc_quota_candidate_t *secondary = NULL;
    for (size_t i = 0; i < count; i++) {
        if (candidates[i].path_id == primary->path_id) {
            continue;
        }
        if (secondary == NULL || candidates[i].score > secondary->score) {
            secondary = &candidates[i];
        }
    }

    xqc_bool_t primary_changed = quota->primary_valid
        && quota->primary_path_id != primary->path_id;
    quota->primary_path_id = primary->path_id;
    quota->primary_valid = XQC_TRUE;
    quota->primary_since_us = now;
    quota->challenger_path_id = UINT64_MAX;
    quota->challenger_streak = 0;
    quota->probe_pct = xqc_quota_initial_probe_pct(primary, secondary);
    /* Warmup ACK bursts are not a stable baseline. Calibrate on a full window. */
    quota->primary_baseline_rate = 0;
    quota->probe_trial_active = XQC_FALSE;
    quota->probe_before_trial = quota->probe_pct;
    quota->probe_trial_reference_rate = 0;
    quota->probe_cooldown = 0;
    quota->adjust_start_us = now;
    quota->primary_select_count++;
    if (primary_changed) {
        quota->primary_switch_count++;
    }
    if (quota->diag_start_us > 0) {
        quota->min_probe_pct = xqc_min(quota->min_probe_pct,
                                          quota->probe_pct);
        quota->max_probe_pct = xqc_max(quota->max_probe_pct,
                                          quota->probe_pct);
    }
    for (size_t i = 0; i < count; i++) {
        candidates[i].state->adjust_sent_base = candidates[i].sent_total;
        candidates[i].state->adjust_delivered_base =
            candidates[i].delivered_total;
    }
    xqc_quota_reset_window(quota, candidates, count, now);

    printf("[diag_quota] conn=%p event=primary_select reason=%s primary=%" PRIu64
           " score=%.0f srtt=%" PRIu64 " probe=%.1f secondary=%" PRIu64
           " secondary_score=%.0f\n",
           (void *)conn, reason, primary->path_id, primary->score, primary->srtt,
           quota->probe_pct,
           secondary ? secondary->path_id : UINT64_MAX,
           secondary ? secondary->score : 0.0);
    xqc_quota_diag_print_primary_paths(quota, candidates, count, now,
        reason);
    if (conn->observer) {
        quota->observer_secondary_id = secondary ? secondary->path_id : UINT64_MAX;
        conn->observer->control_reason = reason;
        xqc_observer_scheduler_snapshot(conn,
            quota->primary_select_count == 1 ? "primary_select" : "primary_change", reason);
    }
}

static void
xqc_quota_start_warmup(xqc_quota_scheduler_t *quota,
    xqc_connection_t *conn, xqc_quota_candidate_t *candidates,
    size_t count, xqc_usec_t now)
{
    quota->phase = XQC_QUOTA_PHASE_WARMUP;
    quota->phase_start_us = now;
    quota->warmup_elapsed_us = 0;
    quota->warmup_observed_start_us = conn->observer ? xqc_observer_clock_us() : 0;
    if (conn->observer && !quota->warmup_observed_start_us) { conn->observer->invalid = 1; }
    quota->warmup_observed_end_us = 0;
    quota->warmup_exit_reason = NULL;
    xqc_quota_diag_reset(quota, candidates, count, now);
    for (size_t i = 0; i < count; i++) {
        candidates[i].state->warmup_sent_base = candidates[i].sent_total;
        candidates[i].state->warmup_sent_final = 0;
        candidates[i].state->warmup_delivered_final = 0;
        candidates[i].state->init_delivered = candidates[i].delivered_total;
        candidates[i].warmup_sent = 0;
        candidates[i].state->warmup_feedback_base = candidates[i].ctl->observer_feedback;
        candidates[i].state->warmup_feedback_valid = conn->observer != NULL;
        candidates[i].state->warmup_feedback_frozen = 0;
        candidates[i].state->warmup_delivery_ema_base = candidates[i].state->delivery_ema_samples;
    }
    printf("[diag_quota] conn=%p event=warmup_start paths=%zu bytes_per_path=%u"
           " warmup_mode=%s warmup_config_us=%" PRIu64 "\n",
           (void *)conn, count, (unsigned)XQC_QUOTA_WARMUP_BYTES_PER_PATH,
           quota->warmup_config_us ? "fixed_duration" : "legacy_thresholds",
           quota->warmup_config_us);
    xqc_observer_scheduler_snapshot(conn, "warmup_start", "multiple_paths_available");
}

static xqc_bool_t
xqc_quota_warmup_complete(const xqc_quota_scheduler_t *quota,
    xqc_quota_candidate_t *candidates,
    size_t count, xqc_usec_t elapsed)
{
    /* Explicit duration replaces both legacy time bounds and byte thresholds.
     * Transition on the first scheduling call at/after the requested duration.
     */
    if (quota->warmup_config_us) {
        return elapsed >= quota->warmup_config_us;
    }
    xqc_bool_t all_sent = XQC_TRUE;
    xqc_bool_t all_delivered = XQC_TRUE;

    for (size_t i = 0; i < count; i++) {
        if (candidates[i].warmup_sent < XQC_QUOTA_WARMUP_BYTES_PER_PATH) {
            all_sent = XQC_FALSE;
        }
        if (xqc_quota_delta_u64(candidates[i].delivered_total,
                candidates[i].state->init_delivered)
            < XQC_QUOTA_WARMUP_DELIVERED_MIN)
        {
            all_delivered = XQC_FALSE;
        }
    }

    if (elapsed >= XQC_QUOTA_WARMUP_MAX_US) {
        return XQC_TRUE;
    }
    return all_sent && all_delivered
        && elapsed >= XQC_QUOTA_WARMUP_MIN_US;
}

static xqc_quota_candidate_t *
xqc_quota_pick_warmup(xqc_quota_candidate_t *candidates,
    size_t count)
{
    xqc_quota_candidate_t *selected = NULL;
    xqc_bool_t need_more = XQC_FALSE;

    for (size_t i = 0; i < count; i++) {
        if (candidates[i].can_send
            && candidates[i].warmup_sent < XQC_QUOTA_WARMUP_BYTES_PER_PATH)
        {
            need_more = XQC_TRUE;
            if (selected == NULL
                || candidates[i].warmup_sent < selected->warmup_sent
                || (candidates[i].warmup_sent == selected->warmup_sent
                    && candidates[i].score > selected->score))
            {
                selected = &candidates[i];
            }
        }
    }

    if (need_more) {
        return selected;
    }
    return xqc_quota_best_candidate(candidates, count, XQC_TRUE);
}

static void
xqc_quota_adjust(xqc_quota_scheduler_t *quota,
    xqc_connection_t *conn, xqc_quota_candidate_t *candidates,
    size_t count, xqc_usec_t now)
{
    if (quota->adjust_start_us == 0
        || now - quota->adjust_start_us < XQC_QUOTA_ADJUST_INTERVAL_US)
    {
        return;
    }

    double interval = (double)(now - quota->adjust_start_us);
    double rates[XQC_MAX_PATHS_COUNT] = {0};
    double total_rate = 0;
    xqc_quota_candidate_t *primary = xqc_quota_find_candidate(
        candidates, count, quota->primary_path_id);
    xqc_quota_candidate_t *challenger =
        xqc_quota_best_candidate(candidates, count, XQC_FALSE);
    double primary_rate = 0;

    for (size_t i = 0; i < count; i++) {
        rates[i] = (double)xqc_quota_delta_u64(
            candidates[i].delivered_total,
            candidates[i].state->adjust_delivered_base) * 1000000.0 / interval;
        total_rate += rates[i];
        if (candidates[i].path_id == quota->primary_path_id) {
            primary_rate = rates[i];
        }
    }

    if (primary == NULL) {
        xqc_quota_select_primary(quota, conn, candidates, count, now,
                                    "primary_missing");
        return;
    }

    xqc_bool_t baseline_calibrating = XQC_FALSE;
    if (primary_rate > 0) {
        if (quota->primary_baseline_rate <= 0) {
            quota->primary_baseline_rate = primary_rate;
            baseline_calibrating = XQC_TRUE;
        } else {
            double bounded_rate = xqc_quota_clamp(primary_rate,
                quota->primary_baseline_rate * 0.50,
                quota->primary_baseline_rate * 1.50);
            quota->primary_baseline_rate =
                0.80 * quota->primary_baseline_rate + 0.20 * bounded_rate;
        }
    }

    if (challenger != NULL && challenger->path_id != primary->path_id
        && challenger->score > primary->score * XQC_QUOTA_SWITCH_MARGIN
        && now - quota->primary_since_us >= XQC_QUOTA_PRIMARY_HOLD_US)
    {
        if (quota->challenger_path_id == challenger->path_id) {
            quota->challenger_streak++;
        } else {
            quota->challenger_path_id = challenger->path_id;
            quota->challenger_streak = 1;
        }
        if (quota->challenger_streak >= XQC_QUOTA_SWITCH_STREAK) {
            xqc_quota_select_primary(quota, conn, candidates, count, now,
                                        "challenger_stable");
            return;
        }
    } else {
        quota->challenger_path_id = UINT64_MAX;
        quota->challenger_streak = 0;
    }

    xqc_quota_candidate_t *secondary = NULL;
    for (size_t i = 0; i < count; i++) {
        if (candidates[i].path_id != primary->path_id
            && (secondary == NULL || candidates[i].score > secondary->score))
        {
            secondary = &candidates[i];
        }
    }

    double old_probe = quota->probe_pct;
    double next_probe = old_probe;
    double max_probe = secondary == NULL ? 0 : XQC_QUOTA_PROBE_MAX_PCT;
    const char *adjust_reason = "hold";
    xqc_bool_t primary_more_queued = secondary != NULL
        && primary->queue_ratio >= 1.50
        && primary->queue_ratio > secondary->queue_ratio + 0.25;
    xqc_bool_t secondary_more_queued = secondary != NULL
        && secondary->queue_ratio >= XQC_QUOTA_QUEUE_BAD_RATIO
        && secondary->queue_ratio > primary->queue_ratio + 0.25;

    if (secondary == NULL) {
        next_probe = 0;
        quota->probe_trial_active = XQC_FALSE;
        quota->probe_cooldown = 0;
        adjust_reason = "single_path";

    } else if (baseline_calibrating) {
        adjust_reason = "baseline_calibrate";

    } else if (quota->probe_trial_active) {
        xqc_bool_t trial_kept = quota->probe_trial_reference_rate <= 0
            || total_rate >= quota->probe_trial_reference_rate * 0.98;
        if (trial_kept && !secondary_more_queued) {
            quota->probe_trial_active = XQC_FALSE;
            quota->probe_cooldown = 0;
            quota->trial_keep_count++;
            adjust_reason = "trial_keep";
        } else {
            next_probe = quota->probe_before_trial;
            quota->probe_trial_active = XQC_FALSE;
            quota->probe_cooldown = 2;
            quota->trial_revert_count++;
            adjust_reason = "trial_revert";
        }

    } else if (secondary_more_queued) {
        next_probe = old_probe - XQC_QUOTA_PROBE_STEP_PCT;
        quota->probe_cooldown = 1;
        quota->secondary_queue_reduce_count++;
        adjust_reason = "secondary_queue";

    } else if (quota->probe_cooldown > 0) {
        quota->probe_cooldown--;
        adjust_reason = "cooldown";

    } else if (old_probe + XQC_QUOTA_PROBE_STEP_PCT <= max_probe) {
        quota->probe_trial_active = XQC_TRUE;
        quota->probe_before_trial = old_probe;
        quota->probe_trial_reference_rate = total_rate;
        next_probe = old_probe + XQC_QUOTA_PROBE_STEP_PCT;
        if (primary_more_queued) {
            quota->primary_queue_shift_count++;
        }
        adjust_reason = primary_more_queued ? "primary_queue_shift" : "explore_up";
    }

    quota->probe_pct = xqc_quota_clamp(next_probe,
        XQC_QUOTA_PROBE_MIN_PCT, max_probe);
    quota->adjust_count++;
    if (quota->probe_pct > old_probe) {
        quota->probe_increase_count++;
    } else if (quota->probe_pct < old_probe) {
        quota->probe_decrease_count++;
    }
    quota->min_probe_pct = xqc_min(quota->min_probe_pct,
                                      quota->probe_pct);
    quota->max_probe_pct = xqc_max(quota->max_probe_pct,
                                      quota->probe_pct);

    if (conn->observer && quota->probe_pct != old_probe) {
        conn->observer->control_reason = adjust_reason;
    }

    quota->adjust_start_us = now;
    for (size_t i = 0; i < count; i++) {
        candidates[i].state->adjust_sent_base = candidates[i].sent_total;
        candidates[i].state->adjust_delivered_base =
            candidates[i].delivered_total;
    }
    xqc_quota_reset_window(quota, candidates, count, now);
}

static xqc_quota_candidate_t *
xqc_quota_pick_bulk(xqc_quota_scheduler_t *quota,
    xqc_quota_candidate_t *candidates, size_t count,
    size_t packet_size, xqc_bool_t *queue_blocked,
    xqc_quota_pick_reason_t *pick_reason, xqc_connection_t *conn,
    xqc_packet_out_t *packet_out, int reinject, int check_cwnd, xqc_usec_t now)
{
    xqc_quota_candidate_t *primary = xqc_quota_find_candidate(
        candidates, count, quota->primary_path_id);
    xqc_quota_candidate_t *secondary = NULL;
    uint64_t window_total = 0;

    *pick_reason = XQC_QUOTA_PICK_NONE;
    for (size_t i = 0; i < count; i++) {
        window_total += candidates[i].window_sent;
        if (candidates[i].path_id != quota->primary_path_id
            && (secondary == NULL || candidates[i].score > secondary->score))
        {
            secondary = &candidates[i];
        }
    }

    if (primary == NULL) {
        *pick_reason = XQC_QUOTA_PICK_BEST_FALLBACK;
        return xqc_quota_best_candidate(candidates, count, XQC_TRUE);
    }
    if (secondary == NULL) {
        if (quota->sched_diag.enabled || quota->observer_enabled) {
            quota->probe_denied_no_secondary++;
        }
        if (primary->can_send) {
            *pick_reason = XQC_QUOTA_PICK_PRIMARY;
        }
        return primary->can_send ? primary : NULL;
    }
    int use_quota = check_cwnd && xqc_quota_eligible(conn, packet_out, count, reinject);
    unsigned secondary_allow = XQC_QUOTA_ALLOW | XQC_QUOTA_TOP_UP;
    if (use_quota && (primary->can_send || secondary->can_send)) {
        if (secondary->can_send) {
            secondary_allow = xqc_quota_allow(conn, secondary->path, packet_size);
        }
        if (primary->can_send
            && !(xqc_quota_allow(conn, primary->path, packet_size) & XQC_QUOTA_ALLOW))
        {
            if (secondary->can_send && (secondary_allow & XQC_QUOTA_TOP_UP)) {
                xqc_quota_record_top_up(conn, packet_size);
                *pick_reason = XQC_QUOTA_PICK_BEST_FALLBACK;
                return secondary;
            }
            xqc_quota_pause(conn, packet_out, primary->path, secondary->path, 1, now);
            *queue_blocked = XQC_TRUE;
            return NULL;
        }
        if (!primary->can_send && !(secondary_allow & XQC_QUOTA_ALLOW)) {
            xqc_quota_pause(conn, packet_out, primary->path, secondary->path, 0, now);
            *queue_blocked = XQC_TRUE;
            return NULL;
        }
    }
    if (!secondary->can_send) {
        if (quota->sched_diag.enabled || quota->observer_enabled) {
            quota->probe_considered++;
            if (secondary->excluded_by_reinject) {
                quota->probe_denied_secondary_reinject++;
            } else if (secondary->cwnd_eval.block_reason
                       != XQC_SCHED_BLOCK_NONE)
            {
                quota->probe_denied_secondary_cwnd++;
            } else {
                quota->probe_denied_secondary_other++;
            }
        }
        if (primary->can_send) {
            *pick_reason = XQC_QUOTA_PICK_PRIMARY;
        }
        return primary->can_send ? primary : NULL;
    }

    if (quota->sched_diag.enabled || quota->observer_enabled) {
        quota->probe_considered++;
    }

    xqc_bool_t probe_allowed = XQC_FALSE;
    if (window_total > 0) {
        double allowed = (double)(window_total + packet_size)
                       * quota->probe_pct / 100.0 + (double)packet_size;
        probe_allowed = (secondary_allow & XQC_QUOTA_ALLOW)
                        && (double)(secondary->window_sent + packet_size) <= allowed;
    }

    if (primary->can_send) {
        if (quota->sched_diag.enabled || quota->observer_enabled) {
            if (probe_allowed) {
                quota->probe_selected++;
            } else {
                quota->probe_denied_share_limit++;
            }
        }
        *pick_reason = probe_allowed
            ? XQC_QUOTA_PICK_PROBE : XQC_QUOTA_PICK_PRIMARY;
        return probe_allowed ? secondary : primary;
    }


    /* Do not idle the connection merely to preserve a target byte share. */
    if (quota->sched_diag.enabled || quota->observer_enabled) {
        if (primary->cwnd_eval.block_reason == XQC_SCHED_BLOCK_REAL_INFLIGHT) {
            quota->fallback_real_inflight++;
            quota->observer_real_bytes += packet_size;
        } else if (primary->cwnd_eval.block_reason
                   == XQC_SCHED_BLOCK_SCHEDULED_RESERVATION)
        {
            quota->fallback_scheduled_reservation++;
            quota->observer_reserved_bytes += packet_size;
        }
    }
    *pick_reason = primary->excluded_by_reinject
        ? XQC_QUOTA_PICK_REINJECT_FALLBACK
        : XQC_QUOTA_PICK_CWND_FALLBACK;
    return secondary;
}

static xqc_path_ctx_t *
xqc_quota_diag_return(xqc_quota_scheduler_t *quota,
    xqc_connection_t *conn, xqc_packet_out_t *packet_out,
    xqc_path_ctx_t *selected, xqc_bool_t no_sendable, xqc_usec_t now)
{
    if (conn->observer) {
    if (!selected) { quota->observer_no_sendable_calls++; }
    uint64_t secondary = UINT64_MAX;
    double secondary_score = -1.0;
    for (unsigned i = 0; i < XQC_MAX_PATHS_COUNT; ++i) {
        if (quota->states[i].in_use
            && quota->states[i].path_id != quota->primary_path_id) {
            xqc_path_ctx_t *candidate = xqc_conn_find_path_by_path_id(conn, quota->states[i].path_id);
            if (candidate && candidate->path_state == XQC_PATH_STATE_ACTIVE
                && quota->states[i].score > secondary_score) {
                secondary = quota->states[i].path_id; secondary_score = quota->states[i].score;
            }
        }
    }
    if (!quota->primary_valid) { secondary = UINT64_MAX; }
    quota->observer_secondary_id = secondary;
    xqc_observer_role(conn, quota->primary_valid, quota->primary_path_id,
        secondary, quota->probe_pct, quota->phase);
    }
    xqc_scheduler_diag_record_decision(&quota->sched_diag, selected,
        packet_out ? packet_out->po_used_size : 0, no_sendable);
    xqc_scheduler_diag_maybe_tick(&quota->sched_diag, conn, now);
    return selected;
}

static xqc_path_ctx_t *
xqc_quota_scheduler_get_path(void *scheduler, xqc_connection_t *conn,
    xqc_packet_out_t *packet_out, int check_cwnd, int reinject,
    xqc_bool_t *cc_blocked)
{
    xqc_quota_scheduler_t *quota = scheduler;
    xqc_quota_candidate_t candidates[XQC_MAX_PATHS_COUNT];
    xqc_quota_candidate_t standby[XQC_MAX_PATHS_COUNT];
    xqc_path_ctx_t *original_path = NULL;
    xqc_bool_t has_active = XQC_FALSE;
    xqc_bool_t has_sendable = XQC_FALSE;
    xqc_bool_t queue_blocked = XQC_FALSE;
    xqc_quota_pick_reason_t pick_reason = XQC_QUOTA_PICK_NONE;
    xqc_usec_t now = xqc_monotonic_timestamp();
    size_t packet_size = xqc_quota_packet_size(packet_out);
    size_t count;

    if (cc_blocked) {
        *cc_blocked = XQC_FALSE;
    }
    if (quota == NULL) {
        return NULL;
    }

    quota->observer_enabled = conn->observer != NULL;
    memset(candidates, 0, sizeof(candidates));
    memset(standby, 0, sizeof(standby));
    count = xqc_quota_collect_candidates(quota, conn, packet_out,
        check_cwnd, reinject, candidates, standby, &original_path,
        &has_active, &has_sendable, now);


    if ((quota->sched_diag.enabled || quota->observer_enabled) && count >= 2
        && quota->primary_valid)
    {
        xqc_quota_candidate_t *primary = xqc_quota_find_candidate(
            candidates, count, quota->primary_path_id);
        xqc_quota_candidate_t *secondary = NULL;
        for (size_t i = 0; i < count; i++) {
            if (candidates[i].path_id != quota->primary_path_id) {
                secondary = &candidates[i];
                break;
            }
        }
        if (primary && secondary) {
            quota->both_sendable += primary->can_send && secondary->can_send;
            quota->primary_only += primary->can_send && !secondary->can_send;
            quota->secondary_only += !primary->can_send && secondary->can_send;
            quota->neither_sendable += !primary->can_send && !secondary->can_send;
        }
    }

    if (count == 0) {
        if (has_active && !has_sendable) {
            quota->no_sendable_count++;
        }
        if (cc_blocked) {
            *cc_blocked = has_active && !has_sendable;
        }
        if (original_path != NULL && packet_out
            && !(packet_out->po_flag & XQC_POF_REINJECT_DIFF_PATH))
        {
            if (quota->observer_enabled) {
                quota->observer_reason_count[XQC_QUOTA_PICK_ORIGINAL]++;
                quota->observer_reason_bytes[XQC_QUOTA_PICK_ORIGINAL] += packet_size;
                if (reinject) { quota->observer_reinject_bytes += packet_size; }
                for (unsigned i = 0; i < XQC_MAX_PATHS_COUNT; ++i) {
                    if (quota->states[i].in_use && quota->states[i].path_id == original_path->path_id) {
                        quota->states[i].observer_reason_count[XQC_QUOTA_PICK_ORIGINAL]++;
                        quota->states[i].observer_reason_bytes[XQC_QUOTA_PICK_ORIGINAL] += packet_size;
                        break;
                    }
                }
            }
            return xqc_quota_diag_return(quota, conn, packet_out,
                original_path, XQC_FALSE, now);
        }
        return xqc_quota_diag_return(quota, conn, packet_out, NULL,
            has_active && !has_sendable, now);
    }

    if (count == 1) {
        if (quota->diag_start_us == 0) {
            xqc_quota_diag_reset(quota, candidates, count, now);
        }
        if (!candidates[0].can_send) {
            if (original_path != NULL && packet_out
                && !(packet_out->po_flag & XQC_POF_REINJECT_DIFF_PATH))
            {
                xqc_quota_diag_record_pick(quota, &candidates[0],
                    packet_size, XQC_QUOTA_PICK_ORIGINAL, reinject);
                return xqc_quota_diag_return(quota, conn, packet_out,
                    original_path, XQC_FALSE, now);
            }
            quota->no_sendable_count++;
            if (cc_blocked) {
                *cc_blocked = XQC_TRUE;
            }
            return xqc_quota_diag_return(quota, conn, packet_out, NULL,
                XQC_TRUE, now);
        }
        if (quota->phase == XQC_QUOTA_PHASE_BULK
            && (!quota->primary_valid
                || quota->primary_path_id != candidates[0].path_id))
        {
            xqc_bool_t primary_changed = quota->primary_valid
                && quota->primary_path_id != candidates[0].path_id;
            quota->primary_valid = XQC_TRUE;
            quota->primary_path_id = candidates[0].path_id;
            quota->primary_since_us = now;
            quota->challenger_path_id = UINT64_MAX;
            quota->challenger_streak = 0;
            quota->probe_pct = XQC_QUOTA_PROBE_MIN_PCT;
            quota->primary_baseline_rate = 0;
            quota->probe_trial_active = XQC_FALSE;
            quota->probe_before_trial = quota->probe_pct;
            quota->probe_trial_reference_rate = 0;
            quota->probe_cooldown = 0;
            quota->adjust_start_us = now;
            quota->primary_select_count++;
            if (primary_changed) {
                quota->primary_switch_count++;
            }
            quota->min_probe_pct = xqc_min(quota->min_probe_pct,
                                              quota->probe_pct);
            candidates[0].state->adjust_sent_base = candidates[0].sent_total;
            candidates[0].state->adjust_delivered_base =
                candidates[0].delivered_total;
            printf("[diag_quota] conn=%p event=failover_single primary=%" PRIu64 "\n",
                   (void *)conn, quota->primary_path_id);
            xqc_quota_diag_print_primary_paths(quota, candidates, 1,
                now, "failover_single");
        }
        xqc_quota_diag_record_pick(quota, &candidates[0], packet_size,
            XQC_QUOTA_PICK_SINGLE, reinject);
        return xqc_quota_diag_return(quota, conn, packet_out,
            candidates[0].path, XQC_FALSE, now);
    }

    if (quota->phase == XQC_QUOTA_PHASE_WAIT_PATHS) {
        xqc_quota_start_warmup(quota, conn, candidates, count, now);
    }

    xqc_quota_candidate_t *selected = NULL;
    if (quota->phase == XQC_QUOTA_PHASE_WARMUP) {
        xqc_usec_t elapsed = now - quota->phase_start_us;
        if (xqc_quota_warmup_complete(quota, candidates, count, elapsed)) {
            quota->warmup_elapsed_us = elapsed;
            quota->warmup_observed_end_us = conn->observer ? xqc_observer_clock_us() : 0;
            if (conn->observer && !quota->warmup_observed_end_us) { conn->observer->invalid = 1; }
            quota->warmup_exit_reason = quota->warmup_config_us ? "configured_duration_reached"
                : elapsed >= XQC_QUOTA_WARMUP_MAX_US ? "maximum_duration_reached" : "feedback_thresholds_met";
            for (size_t i = 0; i < count; i++) {
                candidates[i].state->warmup_sent_final =
                    candidates[i].warmup_sent;
                candidates[i].state->warmup_delivered_final =
                    xqc_quota_delta_u64(candidates[i].delivered_total,
                        candidates[i].state->init_delivered);
                candidates[i].state->warmup_feedback_final = candidates[i].ctl->observer_feedback;
                candidates[i].state->warmup_feedback_frozen = 1;
                candidates[i].state->warmup_delivery_ema_final = candidates[i].state->delivery_ema_samples;
            }
            xqc_observer_scheduler_snapshot(conn, "warmup_end", quota->warmup_exit_reason);
            xqc_quota_select_primary(quota, conn, candidates, count,
                                        now, "warmup_complete");
            quota->phase = XQC_QUOTA_PHASE_BULK;
        } else {
            selected = xqc_quota_pick_warmup(candidates, count);
            if (selected != NULL) {
                pick_reason = XQC_QUOTA_PICK_WARMUP;
            }
        }
    }

    if (quota->phase == XQC_QUOTA_PHASE_BULK) {
        xqc_quota_candidate_t *primary = xqc_quota_find_candidate(
            candidates, count, quota->primary_path_id);
        if (primary == NULL) {
            xqc_quota_select_primary(quota, conn, candidates, count,
                                        now, "path_failover");
        }

        uint64_t window_total = 0;
        for (size_t i = 0; i < count; i++) {
            window_total += candidates[i].window_sent;
        }
        if (quota->window_start_us == 0
            || now - quota->window_start_us >= XQC_QUOTA_WINDOW_MAX_US
            || window_total >= XQC_QUOTA_WINDOW_MAX_BYTES)
        {
            xqc_quota_reset_window(quota, candidates, count, now);
        }

        xqc_quota_adjust(quota, conn, candidates, count, now);
        selected = xqc_quota_pick_bulk(quota, candidates, count,
            packet_size, &queue_blocked, &pick_reason, conn,
            packet_out, reinject, check_cwnd, now);
    }

    if (queue_blocked) { return NULL; }

    if (selected == NULL) {
        selected = xqc_quota_best_candidate(candidates, count, XQC_TRUE);
        if (selected != NULL) {
            pick_reason = XQC_QUOTA_PICK_BEST_FALLBACK;
        }
    }
    if (selected == NULL && original_path != NULL && packet_out
        && !(packet_out->po_flag & XQC_POF_REINJECT_DIFF_PATH))
    {
        xqc_quota_candidate_t *original = xqc_quota_find_candidate(
            candidates, count, original_path->path_id);
        xqc_quota_diag_record_pick(quota, original, packet_size,
            XQC_QUOTA_PICK_ORIGINAL, reinject);
        return xqc_quota_diag_return(quota, conn, packet_out,
            original_path, XQC_FALSE, now);
    }

    if (selected != NULL) {
        xqc_quota_diag_record_pick(quota, selected, packet_size,
            pick_reason, reinject);
        return xqc_quota_diag_return(quota, conn, packet_out,
            selected->path, XQC_FALSE, now);
    }
    if (has_active && !has_sendable) {
        quota->no_sendable_count++;
    }
    if (cc_blocked) {
        *cc_blocked = has_active && !has_sendable;
    }
    return xqc_quota_diag_return(quota, conn, packet_out, NULL,
        has_active && !has_sendable, now);
}

static const char *
xqc_quota_phase_name(xqc_quota_phase_t phase)
{
    switch (phase) {
    case XQC_QUOTA_PHASE_WAIT_PATHS:
        return "wait_paths";
    case XQC_QUOTA_PHASE_WARMUP:
        return "warmup";
    case XQC_QUOTA_PHASE_BULK:
        return "bulk";
    default:
        return "unknown";
    }
}

static void
xqc_quota_scheduler_conn_close_diag(void *scheduler,
    xqc_connection_t *conn)
{
    xqc_quota_scheduler_t *quota = scheduler;
    if (quota == NULL || conn == NULL || quota->diag_emitted)
    {
        return;
    }
    quota->diag_emitted = XQC_TRUE;
    if (conn->observer && quota->phase == XQC_QUOTA_PHASE_WARMUP
        && quota->warmup_observed_start_us && !quota->warmup_observed_end_us)
    {
        quota->warmup_observed_end_us = xqc_observer_clock_us();
        if (!quota->warmup_observed_end_us) { conn->observer->invalid = 1; }
        quota->warmup_exit_reason = "connection_closed_before_completion";
        xqc_observer_scheduler_snapshot(conn, "warmup_end", quota->warmup_exit_reason);
    }

    if (quota->sched_diag.enabled || quota->observer_enabled) {
        printf("[diag_quota_probe] both_sendable=%" PRIu64
               " primary_only=%" PRIu64 " secondary_only=%" PRIu64
               " neither_sendable=%" PRIu64
               " probe_considered=%" PRIu64 " probe_selected=%" PRIu64
               " probe_denied_secondary_cwnd=%" PRIu64
               " probe_denied_secondary_reinject=%" PRIu64
               " probe_denied_secondary_other=%" PRIu64
               " probe_denied_share_limit=%" PRIu64
               " probe_denied_no_secondary=%" PRIu64
               " fallback_real_inflight=%" PRIu64
               " fallback_scheduled_reservation=%" PRIu64 "\n",
               quota->both_sendable, quota->primary_only,
               quota->secondary_only, quota->neither_sendable,
               quota->probe_considered, quota->probe_selected,
               quota->probe_denied_secondary_cwnd,
               quota->probe_denied_secondary_reinject,
               quota->probe_denied_secondary_other,
               quota->probe_denied_share_limit,
               quota->probe_denied_no_secondary,
               quota->fallback_real_inflight,
               quota->fallback_scheduled_reservation);
        xqc_scheduler_diag_close(&quota->sched_diag, conn);
    }

    xqc_usec_t now = xqc_monotonic_timestamp();
    xqc_usec_t start_us = quota->diag_start_us > 0
        ? quota->diag_start_us : conn->conn_create_time;
    xqc_usec_t end_us = 0;
    uint64_t total_selected = 0;
    uint64_t total_app_sent = 0;
    uint64_t total_wire_sent = 0;
    uint64_t total_delivered = 0;
    uint64_t total_reinject = 0;
    uint64_t total_retrans = 0;
    uint64_t total_lost = 0;
    xqc_list_head_t *pos, *next;

    xqc_list_for_each_safe(pos, next, &conn->conn_paths_list) {
        xqc_path_ctx_t *path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        xqc_send_ctl_t *ctl = path->path_send_ctl;
        if (ctl == NULL) {
            continue;
        }
        xqc_quota_path_state_t *state =
            xqc_quota_find_state(quota, path->path_id);
        uint64_t sent_base = state && state->diag_base_valid
            ? state->diag_sent_base : 0;
        uint64_t app_sent_base = state && state->diag_base_valid
            ? state->diag_app_sent_base : 0;
        uint64_t delivered_base = state && state->diag_base_valid
            ? state->diag_delivered_base : 0;
        uint64_t reinject_base = state && state->diag_base_valid
            ? state->diag_reinject_base : 0;
        uint64_t retrans_base = state && state->diag_base_valid
            ? state->diag_retrans_base : 0;
        unsigned lost_base = state && state->diag_base_valid
            ? state->diag_lost_base : 0;

        total_selected += state ? state->selected_bytes : 0;
        total_app_sent += xqc_quota_delta_u64(
            ctl->ctl_app_bytes_send, app_sent_base);
        total_wire_sent += xqc_quota_delta_u64(
            ctl->ctl_bytes_send, sent_base);
        total_delivered += xqc_quota_delta_u64(
            ctl->ctl_delivered, delivered_base);
        total_reinject += xqc_quota_delta_u64(
            ctl->ctl_reinjected_bytes_send, reinject_base);
        total_retrans += xqc_quota_delta_u64(
            ctl->ctl_retrans_bytes_send, retrans_base);
        total_lost += ctl->ctl_lost_count >= lost_base
            ? ctl->ctl_lost_count - lost_base : 0;
        if (ctl->ctl_delivered_time > end_us) {
            end_us = ctl->ctl_delivered_time;
        }
    }

    if (end_us <= start_us) {
        end_us = now;
    }
    uint64_t duration_us = end_us > start_us ? end_us - start_us : 1;
    double duration_ms = (double)duration_us / 1000.0;
    double delivered_mbps = (double)total_delivered * 8.0
                          / (double)duration_us;

    printf("[diag_quota_summary] event=conn_close phase=%s duration_ms=%.3f"
           " primary=%" PRIu64 " final_probe_pct=%.1f min_probe_pct=%.1f"
           " max_probe_pct=%.1f picks_total=%" PRIu64
           " picks_primary=%" PRIu64 " picks_probe=%" PRIu64
           " picks_cwnd_fallback=%" PRIu64
           " picks_reinject_fallback=%" PRIu64
           " picks_warmup=%" PRIu64
           " picks_single=%" PRIu64 " picks_best_fallback=%" PRIu64
           " picks_original=%" PRIu64 " picks_reinject=%" PRIu64
           " no_sendable_calls=%" PRIu64 " primary_selects=%" PRIu64
           " primary_switches=%" PRIu64 " adjustments=%" PRIu64
           " probe_up=%" PRIu64 " probe_down=%" PRIu64
           " trial_keep=%" PRIu64 " trial_revert=%" PRIu64
           " primary_queue_shift=%" PRIu64
           " secondary_queue_reduce=%" PRIu64 "\n",
           xqc_quota_phase_name(quota->phase), duration_ms,
           quota->primary_valid ? quota->primary_path_id : UINT64_MAX,
           quota->probe_pct, quota->min_probe_pct,
           quota->max_probe_pct, quota->pick_count,
           quota->primary_pick_count, quota->probe_pick_count,
           quota->cwnd_fallback_pick_count,
           quota->reinject_fallback_pick_count,
           quota->warmup_pick_count,
           quota->single_pick_count, quota->best_fallback_pick_count,
           quota->original_pick_count, quota->reinject_pick_count,
           quota->no_sendable_count, quota->primary_select_count,
           quota->primary_switch_count, quota->adjust_count,
           quota->probe_increase_count, quota->probe_decrease_count,
           quota->trial_keep_count, quota->trial_revert_count,
           quota->primary_queue_shift_count,
           quota->secondary_queue_reduce_count);

    printf("[diag_quota_totals] duration_ms=%.3f selected_bytes=%" PRIu64
           " app_sent_bytes=%" PRIu64 " wire_sent_bytes=%" PRIu64
           " delivered_bytes=%" PRIu64 " delivered_mbps=%.3f"
           " reinject_bytes=%" PRIu64 " retrans_bytes=%" PRIu64
           " lost_pkts=%" PRIu64 "\n",
           duration_ms, total_selected, total_app_sent, total_wire_sent,
           total_delivered, delivered_mbps, total_reinject, total_retrans,
           total_lost);

    xqc_list_for_each_safe(pos, next, &conn->conn_paths_list) {
        xqc_path_ctx_t *path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        xqc_send_ctl_t *ctl = path->path_send_ctl;
        if (ctl == NULL) {
            continue;
        }
        xqc_quota_path_state_t *state =
            xqc_quota_find_state(quota, path->path_id);
        uint64_t sent_base = state && state->diag_base_valid
            ? state->diag_sent_base : 0;
        uint64_t app_sent_base = state && state->diag_base_valid
            ? state->diag_app_sent_base : 0;
        uint64_t delivered_base = state && state->diag_base_valid
            ? state->diag_delivered_base : 0;
        uint64_t reinject_base = state && state->diag_base_valid
            ? state->diag_reinject_base : 0;
        uint64_t retrans_base = state && state->diag_base_valid
            ? state->diag_retrans_base : 0;
        unsigned lost_base = state && state->diag_base_valid
            ? state->diag_lost_base : 0;
        uint64_t selected_bytes = state ? state->selected_bytes : 0;
        uint64_t app_sent = xqc_quota_delta_u64(
            ctl->ctl_app_bytes_send, app_sent_base);
        uint64_t wire_sent = xqc_quota_delta_u64(
            ctl->ctl_bytes_send, sent_base);
        uint64_t delivered = xqc_quota_delta_u64(
            ctl->ctl_delivered, delivered_base);
        uint64_t reinject_bytes = xqc_quota_delta_u64(
            ctl->ctl_reinjected_bytes_send, reinject_base);
        uint64_t retrans_bytes = xqc_quota_delta_u64(
            ctl->ctl_retrans_bytes_send, retrans_base);
        uint64_t lost_pkts = ctl->ctl_lost_count >= lost_base
            ? ctl->ctl_lost_count - lost_base : 0;
        uint64_t srtt = xqc_send_ctl_get_srtt(ctl);
        uint64_t min_srtt = state && state->min_srtt != UINT64_MAX
            ? state->min_srtt : 0;
        double queue_ratio = min_srtt > 0
            ? (double)srtt / (double)min_srtt : 0.0;
        uint64_t cwnd = 0;
        if (ctl->ctl_cong_callback
            && ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd)
        {
            cwnd = ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(
                ctl->ctl_cong);
        }
        double selected_share = total_selected > 0
            ? (double)selected_bytes * 100.0 / (double)total_selected : 0.0;
        double delivered_share = total_delivered > 0
            ? (double)delivered * 100.0 / (double)total_delivered : 0.0;
        double path_delivered_mbps = (double)delivered * 8.0
                                   / (double)duration_us;

        printf("[diag_quota_path] id=%" PRIu64
               " selected_picks=%" PRIu64 " selected_bytes=%" PRIu64
               " selected_share=%.2f%%"
               " app_sent_bytes=%" PRIu64 " wire_sent_bytes=%" PRIu64
               " delivered_bytes=%" PRIu64 " delivered_share=%.2f%%"
               " delivered_mbps=%.3f reinject_bytes=%" PRIu64
               " retrans_bytes=%" PRIu64 " lost_pkts=%" PRIu64
               " blocked_checks=%" PRIu64 " srtt_us=%" PRIu64
               " min_srtt_us=%" PRIu64 " queue_ratio=%.3f"
               " cwnd=%" PRIu64 " inflight=%u est_bw_Bps=%" PRIu64
               " delivery_ema_Bps=%.0f capacity_ema_Bps=%.0f score=%.0f"
               " picks_primary=%" PRIu64 " picks_probe=%" PRIu64
               " picks_cwnd_fallback=%" PRIu64
               " picks_reinject_fallback=%" PRIu64
               " picks_warmup=%" PRIu64
               " picks_single=%" PRIu64 " picks_reinject=%" PRIu64
               " reinject_selected_bytes=%" PRIu64 "\n",
               path->path_id, state ? state->selected_count : 0,
               selected_bytes, selected_share,
               app_sent, wire_sent, delivered, delivered_share,
               path_delivered_mbps, reinject_bytes, retrans_bytes,
               lost_pkts, state ? state->blocked_count : 0,
               srtt, min_srtt, queue_ratio, cwnd, ctl->ctl_bytes_in_flight,
               xqc_send_ctl_get_est_bw(ctl),
               state ? state->delivery_rate_ema : 0.0,
               state ? state->capacity_ema : 0.0,
               state ? state->score : 0.0,
               state ? state->primary_pick_count : 0,
               state ? state->probe_pick_count : 0,
               state ? state->cwnd_fallback_pick_count : 0,
               state ? state->reinject_fallback_pick_count : 0,
               state ? state->warmup_pick_count : 0,
               state ? state->single_pick_count : 0,
               state ? state->reinject_pick_count : 0,
               state ? state->reinject_selected_bytes : 0);
    }
}


const xqc_scheduler_callback_t xqc_quota_scheduler_cb = {
    .xqc_scheduler_size             = xqc_quota_scheduler_size,
    .xqc_scheduler_init             = xqc_quota_scheduler_init,
    .xqc_scheduler_get_path         = xqc_quota_scheduler_get_path,
    .xqc_scheduler_conn_close_diag  = xqc_quota_scheduler_conn_close_diag,
};

/* Finalize observation only. The scheduler phase and all decisions are untouched. */
void
xqc_quota_observer_task_end(xqc_connection_t *conn)
{
    if (!xqc_quota_active(conn) || !conn->observer) { return; }
    xqc_quota_scheduler_t *a = conn->scheduler;
    if (a->phase != XQC_QUOTA_PHASE_WARMUP || !a->warmup_observed_start_us || a->warmup_observed_end_us) { return; }
    a->warmup_observed_end_us = xqc_observer_clock_us();
    if (!a->warmup_observed_end_us) { conn->observer->invalid = 1; }
    a->warmup_exit_reason = "task_ended_before_warmup_complete";
    for (unsigned i = 0; i < XQC_MAX_PATHS_COUNT; ++i) {
        xqc_quota_path_state_t *s = &a->states[i];
        xqc_path_ctx_t *p = s->in_use ? xqc_conn_find_path_by_path_id(conn, s->path_id) : NULL;
        if (!p || !p->path_send_ctl || !s->warmup_feedback_valid) { continue; }
        s->warmup_feedback_final = p->path_send_ctl->observer_feedback;
        s->warmup_feedback_frozen = 1;
        s->warmup_delivery_ema_final = s->delivery_ema_samples;
        s->warmup_sent_final = xqc_quota_delta_u64(p->path_send_ctl->ctl_bytes_send, s->warmup_sent_base);
        s->warmup_delivered_final = xqc_quota_delta_u64(p->path_send_ctl->ctl_delivered, s->init_delivered);
    }
    xqc_observer_scheduler_snapshot(conn, "warmup_end", a->warmup_exit_reason);
}

/* Pure diagnostic export; does not refresh candidates, rates or EMA. */
int
xqc_quota_observer_json(xqc_connection_t *conn, char *out, size_t cap)
{
    if (!xqc_quota_active(conn)) { return 0; }
    const xqc_quota_scheduler_t *a = conn->scheduler;
    const char *names[] = {"none", "warmup", "primary", "probe", "cwnd_fallback",
        "reinject_fallback", "best_fallback", "single", "original"};
    char primary[32] = "null", secondary[32] = "null", warmup[32] = "null";
    char started[32] = "null", ended[32] = "null", duration[32] = "null", exit_reason[96] = "null";
    if (a->warmup_observed_start_us) { snprintf(started, sizeof(started), "%"PRIu64, a->warmup_observed_start_us); }
    if (a->warmup_observed_end_us) { snprintf(ended, sizeof(ended), "%"PRIu64, a->warmup_observed_end_us); }
    if (a->warmup_observed_start_us && a->warmup_observed_end_us >= a->warmup_observed_start_us) {
        snprintf(duration, sizeof(duration), "%"PRIu64, a->warmup_observed_end_us - a->warmup_observed_start_us);
    }
    if (a->warmup_exit_reason) { snprintf(exit_reason, sizeof(exit_reason), "\"%s\"", a->warmup_exit_reason); }
    if (a->warmup_config_us) { snprintf(warmup, sizeof(warmup), "%"PRIu64, a->warmup_config_us); }
    if (a->primary_valid) { snprintf(primary, sizeof(primary), "%"PRIu64, a->primary_path_id); }
    if (a->primary_valid && a->observer_secondary_id != UINT64_MAX) {
        snprintf(secondary, sizeof(secondary), "%"PRIu64, a->observer_secondary_id);
    }
    int n = snprintf(out, cap,
        "\"scheduler_name\":\"%s\",\"adaptive_phase\":\"%s\","
        "\"warmup_mode\":\"%s\",\"warmup_config_us\":%s,"
        "\"warmup_legacy_min_us\":500000,\"warmup_legacy_max_us\":800000,"
        "\"warmup_start_us\":%s,\"warmup_end_us\":%s,\"warmup_duration_us\":%s,\"warmup_exit_reason\":%s,\"warmup_completed\":%s,"
        "\"score_rate_unit\":\"B/s\",\"delivery_ema_alpha\":0.25,\"capacity_ema_alpha\":0.2,"
        "\"delivery_ema_window\":\"new_delivered_increment_since_previous_scheduler_refresh\","
        "\"capacity_ema_window\":\"each_scheduler_refresh\",\"loss_proxy_scale\":\"100_times_lost_over_sent_not_clamped\","
        "\"loss_proxy_window\":\"max_current_previous_buckets_rotated_at_5_srtt\","
        "\"primary_valid\":%s,\"primary_path_id\":%s,\"secondary_path_id\":%s,"
        "\"target_secondary_pct\":%.6f,\"role_epoch\":%"PRIu64","
        "\"both_sendable\":%"PRIu64",\"primary_only\":%"PRIu64","
        "\"secondary_only\":%"PRIu64",\"neither_sendable\":%"PRIu64","
        "\"no_sendable_calls\":%"PRIu64",\"fallback_real_inflight_count\":%"PRIu64","
        "\"fallback_scheduled_reservation_count\":%"PRIu64","
        "\"fallback_real_inflight_bytes\":%"PRIu64",\"fallback_scheduled_reservation_bytes\":%"PRIu64","
        "\"reinject_selected_bytes\":%"PRIu64,
        "quota",
        xqc_quota_phase_name(a->phase), a->warmup_config_us ? "fixed_duration" : "legacy_thresholds",
        warmup, started, ended, duration, exit_reason, a->warmup_elapsed_us ? "true" : "false", a->primary_valid ? "true" : "false", primary, secondary,
        a->probe_pct, conn->observer ? conn->observer->role_epoch : 0,
        a->both_sendable, a->primary_only, a->secondary_only, a->neither_sendable,
        a->observer_no_sendable_calls, a->fallback_real_inflight, a->fallback_scheduled_reservation,
        a->observer_real_bytes, a->observer_reserved_bytes, a->observer_reinject_bytes);
    if (n < 0 || (size_t)n >= cap) { return 0; }
    size_t used = (size_t)n;
    for (unsigned i = 1; i < 9; ++i) {
        n = snprintf(out + used, cap - used,
            ",\"%s_selected_count\":%"PRIu64",\"%s_selected_bytes\":%"PRIu64,
            names[i], a->observer_reason_count[i], names[i], a->observer_reason_bytes[i]);
        if (n < 0 || (size_t)n >= cap - used) { return 0; }
        used += (size_t)n;
    }
    return 1;
}

int
xqc_quota_observer_path_json(xqc_connection_t *conn, uint64_t id, char *out, size_t cap)
{
    if (!xqc_quota_active(conn)) { return 0; }
    const xqc_quota_scheduler_t *a = conn->scheduler;
    const xqc_quota_path_state_t *state = NULL;
    for (unsigned i = 0; i < XQC_MAX_PATHS_COUNT; ++i) {
        if (a->states[i].in_use && a->states[i].path_id == id) { state = &a->states[i]; break; }
    }
    if (!state) { return 0; }
    const char *names[] = {"none", "warmup", "primary", "probe", "cwnd_fallback",
        "reinject_fallback", "best_fallback", "single", "original"};
    int initial = snprintf(out, cap,
        ",\"last_evaluation_us\":%"PRIu64",\"evaluated_packet_bytes\":%"PRIu64","
        "\"evaluation_block_reason\":%d,\"evaluation_check_cwnd\":%d,\"evaluation_reinject_excluded\":%d",
        state->observer_evaluation_us, state->observer_packet_bytes, state->observer_block_reason,
        state->observer_check_cwnd, state->observer_reinject_excluded);
    if (initial < 0 || (size_t)initial >= cap) { return 0; }
    size_t used = (size_t)initial;
    for (unsigned i = 1; i < 9; ++i) {
        int n = snprintf(out + used, cap - used,
            ",\"path_%s_selected_count\":%"PRIu64",\"path_%s_selected_bytes\":%"PRIu64,
            names[i], state->observer_reason_count[i], names[i], state->observer_reason_bytes[i]);
        if (n < 0 || (size_t)n >= cap - used) { return 0; }
        used += (size_t)n;
    }
    int n;
    if (state->score_updated_us) {
        n = snprintf(out + used, cap - used,
        ",\"score\":%.17g,\"score_est_bw_Bps\":%"PRIu64",\"delivery_ema_Bps\":%.17g,"
        "\"capacity_ema_Bps\":%.17g,\"score_srtt_us\":%"PRIu64",\"score_min_srtt_us\":%"PRIu64","
        "\"score_queue_ratio\":%.17g,\"score_loss_proxy_pct\":%.17g,\"score_updated_us\":%"PRIu64",\"score_srtt_source\":\"%s\"",
        state->score, state->score_bw_Bps, state->delivery_rate_ema, state->capacity_ema,
        state->score_srtt_us, state->score_min_srtt_us, state->score_queue_ratio,
        state->score_loss_pct, state->score_updated_us, state->score_rtt_measured ? "measured_srtt" : "initial_or_safe_fallback");
    } else {
        n = snprintf(out + used, cap - used,
            ",\"score\":null,\"score_est_bw_Bps\":null,\"delivery_ema_Bps\":null,\"capacity_ema_Bps\":null,"
            "\"score_srtt_us\":null,\"score_min_srtt_us\":null,\"score_queue_ratio\":null,\"score_loss_proxy_pct\":null,"
            "\"score_updated_us\":null,\"score_missing_reason\":\"not_observed_or_clock_failed\"");
    }
    if (n < 0 || (size_t)n >= cap - used) { return 0; }
    used += (size_t)n;
    xqc_path_ctx_t *path = xqc_conn_find_path_by_path_id(conn, id);
    if (!state->warmup_feedback_valid || !path || !path->path_send_ctl) {
        n = snprintf(out + used, cap - used,
            ",\"warmup_feedback_valid\":false,\"warmup_feedback_reason\":\"no_warmup_baseline\","
            "\"warmup_rtt_samples\":null,\"warmup_rate_samples\":null,\"warmup_sent_bytes\":null,\"warmup_delivered_bytes\":null");
    } else {
        const xqc_send_ctl_t *ctl = path->path_send_ctl;
        const xqc_observer_feedback_t *f = state->warmup_feedback_frozen
            ? &state->warmup_feedback_final : &ctl->observer_feedback;
        const xqc_observer_feedback_t *b = &state->warmup_feedback_base;
        char last_rtt[32] = "null", last_rate[32] = "null";
        if (f->rtt_samples > b->rtt_samples && f->last_rtt_us) { snprintf(last_rtt, sizeof(last_rtt), "%"PRIu64, f->last_rtt_us); }
        if (f->rate_samples > b->rate_samples && f->last_rate_us) { snprintf(last_rate, sizeof(last_rate), "%"PRIu64, f->last_rate_us); }
        n = snprintf(out + used, cap - used,
            ",\"warmup_feedback_valid\":true,\"warmup_feedback_reason\":null,"
            "\"warmup_sent_bytes\":%"PRIu64",\"warmup_delivered_bytes\":%"PRIu64","
            "\"warmup_rtt_samples\":%"PRIu64",\"warmup_rate_samples\":%"PRIu64","
            "\"warmup_app_limited_samples\":%"PRIu64",\"warmup_non_app_limited_samples\":%"PRIu64","
            "\"warmup_last_rtt_sample_us\":%s,\"warmup_last_rate_sample_us\":%s,"
            "\"warmup_delivery_ema_samples\":%"PRIu64","
            "\"warmup_sample_counter_scope\":\"delta_from_warmup_start_frozen_at_end\"",
            state->warmup_feedback_frozen ? state->warmup_sent_final : xqc_quota_delta_u64(ctl->ctl_bytes_send, state->warmup_sent_base),
            state->warmup_feedback_frozen ? state->warmup_delivered_final : xqc_quota_delta_u64(ctl->ctl_delivered, state->init_delivered),
            xqc_quota_delta_u64(f->rtt_samples, b->rtt_samples), xqc_quota_delta_u64(f->rate_samples, b->rate_samples),
            xqc_quota_delta_u64(f->app_samples, b->app_samples), xqc_quota_delta_u64(f->non_app_samples, b->non_app_samples),
            last_rtt, last_rate, xqc_quota_delta_u64(state->warmup_feedback_frozen
                ? state->warmup_delivery_ema_final : state->delivery_ema_samples, state->warmup_delivery_ema_base));
    }
    return n >= 0 && (size_t)n < cap - used;
}
