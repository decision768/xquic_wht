#include "src/transport/xqc_conn.h"
#include "src/transport/xqc_frame.h"
#include "src/transport/xqc_multipath.h"
#include "src/transport/xqc_packet_out.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/transport/xqc_send_queue.h"
#include "xqc_scheduler_ca_adaptive.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define CA_STALE_US (3 * XQC_CA_REPORT_US)
#define CA_PROBE_US 2000000u
#define CA_BUCKET_US 20000u
#define CA_MIN_SAMPLES 10u
#define CA_ENTER_TICKS 3u
#define CA_USEC 1000000.0

/* Private, opt-in mini GET control datagram. Fixed big-endian integers,
 * cumulative measurements, first request stream ID scopes reordered reports. */
#define CA_MAGIC UINT64_C(0x5832504341303031)
#define CA_BYTES 48

static void
ca_put(unsigned char *p, uint64_t value)
{
    for (int i = 7; i >= 0; --i) { p[i] = (unsigned char)value; value >>= 8; }
}

static uint64_t
ca_get(const unsigned char *p)
{
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) { value = (value << 8) | p[i]; }
    return value;
}

int
xqc_ca_report_get(xqc_connection_t *c, uint64_t stream, uint64_t elapsed,
    uint64_t body, uint64_t cheap, uint64_t expensive)
{
    if (!c || !(c->conn_flag & XQC_CONN_FLAG_CAN_SEND_1RTT)
        || c->remote_settings.max_datagram_frame_size < CA_BYTES + 3
        || !xqc_send_queue_can_write(c->conn_send_queue)) {
        return XQC_ERROR;
    }
    unsigned char msg[CA_BYTES];
    ca_put(msg, CA_MAGIC);
    ca_put(msg + 8, stream);
    ca_put(msg + 16, elapsed);
    ca_put(msg + 24, body);
    ca_put(msg + 32, cheap);
    ca_put(msg + 40, expensive);
    /* Called from the HTTP read callback: enqueue only, never re-enter the engine. */
    return xqc_write_datagram_frame_to_packet(c, XQC_PTYPE_SHORT_HEADER,
        msg, sizeof(msg), NULL, XQC_FALSE, XQC_DATA_QOS_NORMAL);
}

static void
ca_stop(xqc_ca_state_t *s, const char *why)
{
    if (s->mode == CA_COST) {
        /* Relearn both paths for a full uncapped window after a setback. */
        s->mode = CA_RECOVERY;
        s->history = s->next = 0;
        s->tick_us = 0;
    }
    s->reason = why;
    s->streak = 0;
    s->cheap_share = s->target_wire = s->tokens = 0;
}

void
xqc_ca_unavailable(xqc_ca_state_t *s)
{
    ca_stop(s, "path_unavailable");
    s->history = s->next = 0;
    s->tick_us = 0;
}

static void
ca_feedback(xqc_connection_t *c, void *unused, const void *data, size_t len,
    uint64_t delay)
{
    (void)unused;
    (void)delay;
    const unsigned char *p = data;
    xqc_ca_state_t *s = xqc_ca_state(c);
    if (!s || !s->size || len != CA_BYTES || ca_get(p) != CA_MAGIC
        || ca_get(p + 8) != s->stream) { return; }

    uint64_t t = ca_get(p + 16), bytes = ca_get(p + 24);
    uint64_t a = ca_get(p + 32), b = ca_get(p + 40);
    if (t <= s->elapsed || bytes < s->received || bytes > s->size) { return; }
    s->elapsed = t;
    s->received = bytes;
    uint64_t now = xqc_monotonic_timestamp();
    if (s->feedback_us && now - s->feedback_us > CA_STALE_US) {
        xqc_ca_unavailable(s);
    }
    s->feedback_us = now;
    if (a == b || a == UINT64_MAX || b == UINT64_MAX
        || !xqc_conn_find_path_by_path_id(c, a) || !xqc_conn_find_path_by_path_id(c, b)) {
        xqc_ca_unavailable(s);
        s->feedback_us = 0;
        return;
    }
    if (a != s->path[0].id || b != s->path[1].id) {
        xqc_ca_unavailable(s);
        memset(s->path, 0, sizeof(s->path));
        s->path[0].id = a;
        s->path[1].id = b;
    }
    if (t >= s->deadline || bytes == s->size
        || (double)bytes * s->deadline <= (double)s->size * t) {
        ca_stop(s, bytes == s->size ? "complete" : "behind");
    }
}

int
xqc_ca_begin_get(xqc_connection_t *c, uint64_t stream, uint64_t size,
    const xqc_ca_config_t *config)
{
    xqc_ca_state_t *s = xqc_ca_state(c);
    if (!s || !size || !xqc_ca_config_valid(config) || !c->enable_multipath
        || c->conn_settings.multipath_version != XQC_MULTIPATH_10
        || c->local_settings.max_datagram_frame_size < CA_BYTES + 3
        || (c->app_proto_cbs.dgram_cbs.datagram_read_notify
            && c->app_proto_cbs.dgram_cbs.datagram_read_notify != ca_feedback)) {
        return 0;
    }
    if (s->size && s->stream == stream) { return 1; } /* header retry */
    if (s->timer >= 0) { xqc_conn_unregister_gp_timer(c, s->timer); }
    memset(s, 0, sizeof(*s));
    s->timer = -1;
    s->path[0].id = s->path[1].id = UINT64_MAX;
    s->unavailable = xqc_ca_unavailable;
    s->pick = xqc_ca_pick;
    s->json = xqc_ca_json;
    s->stream = stream;
    s->size = size;
    s->config = *config;
    s->deadline = config->baseline_us * (100 + config->slack_pct) / 100;
    s->start_us = xqc_monotonic_timestamp();
    s->efficiency = 0.92;
    s->reason = "await_feedback";
    c->app_proto_cbs.dgram_cbs.datagram_read_notify = ca_feedback;
    return 1;
}

/* Count real rate observations even when passive telemetry is disabled. */
void
xqc_ca_rate_sample(xqc_send_ctl_t *ctl, uint64_t now)
{
    xqc_ca_state_t *s = xqc_ca_state(ctl->ctl_conn);
    if (!s || !s->size || !ctl->ctl_path || !ctl->sampler.delivery_rate
        || !ctl->sampler.interval || ctl->sampler.is_app_limited) { return; }
    for (int i = 0; i < 2; ++i) {
        if (s->path[i].id == ctl->ctl_path->path_id) {
            s->path[i].samples++;
            s->path[i].last_sample_us = now;
        }
    }
}

static uint64_t
ca_new_stream(xqc_send_ctl_t *ctl)
{
    return ctl->observer_stream_sent_bytes - ctl->observer_stream_retrans_bytes
        - ctl->observer_stream_reinject_bytes;
}

static double
ca_mean(const xqc_ca_path_t *path, unsigned n, double *sigma)
{
    double sum = 0, squares = 0;
    for (unsigned i = 0; i < n; ++i) {
        sum += path->rates[i];
        squares += path->rates[i] * path->rates[i];
    }
    double avg = sum / n;
    double variance = squares / n - avg * avg;
    *sigma = variance > 0 ? sqrt(variance) : 0;
    return avg;
}

/* All rates below are bytes/s. The board's body count is the only progress
 * truth. Sender ACK deltas are smoothed estimates, never added to that count. */
static void
ca_tick(xqc_ca_state_t *s, xqc_path_ctx_t *paths[2], uint64_t now)
{
    uint64_t dt = now - s->tick_us;
    int init = !s->tick_us || dt > CA_STALE_US;
    if (init) {
        ca_stop(s, "collect");
        s->history = s->next = 0;
    }
    s->tick_us = now;
    int had_opportunity = s->low_opportunity;
    s->low_opportunity = 0;
    /* A zero cap deliberately silences the expensive path. Only the active
     * cost interval may reuse its last unrestricted estimate. */
    int high_paused = s->mode == CA_COST && s->target_wire == 0;
    int ready = 1;
    for (int i = 0; i < 2; ++i) {
        xqc_ca_path_t *p = &s->path[i];
        xqc_send_ctl_t *ctl = paths[i]->path_send_ctl;
        uint64_t fresh = ca_new_stream(ctl);
        if (!init && ctl->ctl_delivered >= p->delivered && fresh >= p->fresh
            && ctl->ctl_bytes_send >= p->wire) {
            /* ACKed QUIC bytes include framing. Bound useful capacity by
             * concurrent first-send throughput over the same interval. */
            double ack = (ctl->ctl_delivered - p->delivered) * 0.97;
            double sent = (double)(fresh - p->fresh);
            p->rates[s->next] = (ack < sent ? ack : sent) * CA_USEC / dt;
            if (i == 1 && ctl->ctl_bytes_send > p->wire) {
                double efficiency = sent / (ctl->ctl_bytes_send - p->wire);
                if (efficiency > 0 && efficiency <= 1) {
                    s->efficiency = 0.8 * s->efficiency + 0.2 * efficiency;
                }
            }
        } else if (!init) {
            xqc_ca_unavailable(s);
            return;
        }
        p->delivered = ctl->ctl_delivered;
        p->wire = ctl->ctl_bytes_send;
        p->fresh = fresh;
        p->share_base = fresh;
        if (p->samples < CA_MIN_SAMPLES || !p->last_sample_us
            || (now - p->last_sample_us > CA_STALE_US && !(i == 1 && high_paused))) {
            ready = 0;
        }
    }
    if (init) { return; }
    s->next = (s->next + 1) % CA_HISTORY;
    if (s->history < CA_HISTORY) { s->history++; }
    if (!s->config.alpha_pct) {
        ca_stop(s, "disabled");
        return;
    }
    if (!ready || s->history < CA_HISTORY) {
        ca_stop(s, "samples");
        return;
    }
    if (s->mode == CA_RECOVERY) { s->mode = CA_PERFORMANCE; }
    if (!had_opportunity || !s->path[0].rates[(s->next + CA_HISTORY - 1) % CA_HISTORY]) {
        ca_stop(s, "cheap_unavailable");
        return;
    }
    uint64_t t = s->elapsed + (now - s->feedback_us);
    if (t >= s->deadline || s->received >= s->size
        || (double)s->received * s->deadline <= (double)s->size * t) {
        ca_stop(s, "behind");
        return;
    }
    /* A missed report must not bypass the safety checks or the refresh timer. */
    int new_report = s->report_used != s->elapsed;
    s->report_used = s->elapsed;
    s->required = (s->size - s->received) * CA_USEC / (s->deadline - t);
    double sigma;
    double low = ca_mean(&s->path[0], s->history, &sigma);
    s->cheap_safe = low > sigma ? low - sigma : 0;
    double high = ca_mean(&s->path[1], s->history, &sigma);
    if (s->mode != CA_COST) {
        s->expensive_capacity = high;
    } else if (now - s->cost_since >= CA_PROBE_US) {
        /* Refresh unrestricted capacity instead of learning our own cap. */
        s->mode = CA_PERFORMANCE;
        ca_stop(s, "refresh");
        s->history = s->next = 0;
        return;
    }
    double spare = s->cheap_safe + s->expensive_capacity - s->required;
    if (spare <= 0 || s->cheap_safe <= 0 || (!high_paused && high <= 0)
        || (s->mode == CA_COST && high < 0.8 * s->target_wire * s->efficiency)) {
        ca_stop(s, "capacity");
        return;
    }
    double target = s->expensive_capacity - spare * s->config.alpha_pct / 100.0;
    if (high_paused && target > 0) {
        /* Demand returned. Relearn the idle path before limiting it again. */
        ca_stop(s, "resume_high");
        return;
    }
    if (!new_report) {
        s->streak = 0;
        /* Never enter cost mode or tighten a cap on repeated feedback. */
        if (s->mode != CA_COST || target <= s->target_wire * s->efficiency) {
            return;
        }
    }
    if (s->mode != CA_COST && ++s->streak < CA_ENTER_TICKS) {
        s->reason = "qualifying";
        return;
    }
    if (target < 0) { target = 0; }
    s->cheap_share = s->cheap_safe / (s->cheap_safe + target);
    s->target_wire = target / s->efficiency;
    if (s->mode != CA_COST) {
        s->mode = CA_COST;
        s->entries++;
        s->cost_since = s->refill_us = now;
        s->tokens = s->target_wire * CA_BUCKET_US / CA_USEC;
    }
    s->reason = "surplus";
}

static void
ca_refill(xqc_ca_state_t *s, uint64_t now)
{
    double cap = s->target_wire * CA_BUCKET_US / CA_USEC;
    if (cap < 4096) { cap = 4096; }
    if (now > s->refill_us) {
        s->tokens += (now - s->refill_us) * s->target_wire / CA_USEC;
        s->refill_us = now;
    }
    if (s->tokens > cap) { s->tokens = cap; }
}

void
xqc_ca_sent(xqc_ca_state_t *s, uint64_t id, uint64_t bytes, uint64_t now)
{
    if (s->mode == CA_COST && id == s->path[1].id) {
        ca_refill(s, now);
        s->tokens -= bytes;
        /* Recovery traffic is never held up for a token deficit. */
        if (s->tokens < 0) { s->tokens = 0; }
    }
}

static void
ca_timeout(xqc_gp_timer_id_t timer, xqc_usec_t now, void *data)
{
    (void)timer;
    (void)now;
    /* Timer expiry already puts the connection back on the active queue. */
    ((xqc_ca_state_t *)data)->wake_us = 0;
}

static int
ca_arm(xqc_ca_state_t *s, xqc_connection_t *c, uint64_t now, double missing)
{
    if (s->timer < 0) {
        s->timer = xqc_conn_register_gp_timer(c, "ca_refill", ca_timeout, s);
        if (s->timer < 0) { return XQC_ERROR; }
    }
    double wait = s->target_wire > 0 ? missing * CA_USEC / s->target_wire : 5000;
    if (wait < 1000) { wait = 1000; }
    if (wait > 5000) { wait = 5000; }
    uint64_t due = now + (uint64_t)wait;
    if (s->wake_us > now && s->wake_us <= due) { return XQC_OK; }
    if (xqc_conn_gp_timer_set(c, s->timer, due) != XQC_OK) { return XQC_ERROR; }
    s->wake_us = due;
    return XQC_OK;
}

/* Never defer ACKs, probes, retransmissions, mixed control packets or FINs. */
static int
ca_plain_body(const xqc_packet_out_t *po)
{
    if (po->po_origin || po->po_path_flag || po->po_pkt.pkt_type != XQC_PTYPE_SHORT_HEADER
        || (po->po_flag & (XQC_POF_LOST | XQC_POF_TLP | XQC_POF_RETRANSED
            | XQC_POF_RESEND | XQC_POF_REINJECTED_REPLICA | XQC_POF_REINJECT_DIFF_PATH
            | XQC_POF_PMTUD_PROBING | XQC_POF_QOS_PROBING))
        || (po->po_frame_types & ~(XQC_FRAME_BIT_STREAM | XQC_FRAME_BIT_PADDING))) {
        return 0;
    }
    int body = 0;
    for (unsigned i = 0; i < XQC_MAX_STREAM_FRAME_IN_PO; i++) {
        const xqc_po_stream_frame_t *f = &po->po_stream_frames[i];
        if (!f->ps_is_used) { continue; }
        if (!f->ps_arrival_body || f->ps_is_reset || f->ps_has_fin
            || !f->ps_length || (f->ps_stream_id & 3)) { return 0; }
        body = 1;
    }
    return body;
}

xqc_ca_action_t
xqc_ca_pick(xqc_ca_state_t *s, xqc_connection_t *c, xqc_path_ctx_t *a, int can_a,
    xqc_path_ctx_t *b, int can_b, xqc_packet_out_t *po, uint64_t now)
{
    if (!s->size || !s->feedback_us) { return CA_PASS; }
    if (now - s->feedback_us > CA_STALE_US || now - s->start_us >= s->deadline
        || s->elapsed >= s->deadline || now - s->feedback_us >= s->deadline - s->elapsed
        || s->received >= s->size) {
        ca_stop(s, s->received >= s->size ? "complete" : "stale_or_deadline");
        return CA_PASS;
    }
    int first = a->path_id == s->path[0].id;
    xqc_path_ctx_t *paths[2] = {first ? a : b, first ? b : a};
    if (paths[0]->path_id != s->path[0].id || paths[1]->path_id != s->path[1].id) {
        xqc_ca_unavailable(s);
        return CA_PASS;
    }
    if (!s->tick_us || now - s->tick_us >= XQC_CA_REPORT_US) { ca_tick(s, paths, now); }
    if (first ? can_a : can_b) { s->low_opportunity = 1; }
    if (s->mode != CA_COST || !ca_plain_body(po)) { return CA_PASS; }

    int low_ok = first ? can_a : can_b;
    int high_ok = first ? can_b : can_a;
    if (!low_ok && !high_ok) { return CA_PASS; }

    /* path_schedule_bytes is already reserved on append and released on
     * cancel/remove. Never double-charge queued bytes as actual spending. */
    ca_refill(s, now);
    double missing = (double)paths[1]->path_schedule_bytes + po->po_used_size + 16 - s->tokens;
    double bytes[2];
    for (int i = 0; i < 2; ++i) {
        bytes[i] = (double)ca_new_stream(paths[i]->path_send_ctl)
            - s->path[i].share_base + paths[i]->path_schedule_bytes;
    }
    if (low_ok && (!high_ok || missing > 0 || !s->target_wire
        || bytes[0] < s->cheap_share * (bytes[0] + bytes[1] + po->po_used_size))) {
        s->cheap_picks++;
        return CA_CHEAP;
    }
    if (high_ok && missing <= 0 && s->target_wire > 0) {
        s->expensive_picks++;
        return CA_EXPENSIVE;
    }
    if (ca_arm(s, c, now, missing) != XQC_OK) {
        ca_stop(s, "timer_failed");
        return CA_PASS;
    }
    s->waits++;
    return CA_WAIT;
}

int
xqc_ca_json(xqc_connection_t *c, xqc_ca_state_t *s, char *out, size_t cap)
{
    /* Same connection-level scope as paths[].wire_sent_bytes. A transfer
     * sharing a connection uses the difference of its boundary counters. */
    char cost[64] = "null";
    if (s->feedback_us) {
        xqc_path_ctx_t *lo = xqc_conn_find_path_by_path_id(c, s->path[0].id);
        xqc_path_ctx_t *hi = xqc_conn_find_path_by_path_id(c, s->path[1].id);
        if (lo && hi && lo->path_send_ctl && hi->path_send_ctl) {
            double total = (double)lo->path_send_ctl->ctl_bytes_send * s->config.cheap_price
                + (double)hi->path_send_ctl->ctl_bytes_send * s->config.expensive_price;
            snprintf(cost, sizeof(cost), "%.6f", total / 1048576.0);
        }
    }
    const char *mode = s->mode == CA_COST ? "cost"
        : s->mode == CA_RECOVERY ? "recovery" : "performance";
    int n = snprintf(out, cap,
        ",\"ca_mode\":\"%s\",\"ca_reason\":\"%s\",\"ca_ref_us\":%"PRIu64
        ",\"ca_elapsed_us\":%"PRIu64",\"ca_body_bytes\":%"PRIu64
        ",\"ca_cheap_id\":%"PRIu64",\"ca_expensive_id\":%"PRIu64
        ",\"ca_required_Bps\":%.0f,\"ca_cheap_safe_Bps\":%.0f,\"ca_high_capacity_Bps\":%.0f"
        ",\"ca_cheap_share\":%.5f,\"ca_high_wire_Bps\":%.0f,\"ca_tokens\":%.0f"
        ",\"ca_entries\":%"PRIu64",\"ca_waits\":%"PRIu64
        ",\"ca_cheap_picks\":%"PRIu64",\"ca_high_picks\":%"PRIu64
        ",\"ca_conn_cost\":%s,\"ca_cheap_price\":%u,\"ca_high_price\":%u,\"ca_slack_pct\":%u,\"ca_alpha_pct\":%u",
        mode, s->reason ? s->reason : "no_get", s->deadline, s->elapsed, s->received,
        s->path[0].id, s->path[1].id, s->required, s->cheap_safe, s->expensive_capacity,
        s->cheap_share, s->target_wire, s->tokens, s->entries, s->waits,
        s->cheap_picks, s->expensive_picks, cost, s->config.cheap_price, s->config.expensive_price,
        s->config.slack_pct, s->config.alpha_pct);
    return n > 0 && (size_t)n < cap;
}
