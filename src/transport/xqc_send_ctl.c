#include "src/transport/scheduler/xqc_scheduler_damps.h"
#include "src/transport/scheduler/xqc_scheduler_adaptive_v2.h"
#include "src/transport/scheduler/xqc_scheduler_ca_adaptive.h"
/**
 * @copyright Copyright (c) 2022, Alibaba Group Holding Limited
 */

#include "src/congestion_control/xqc_bbr.h"
#include "src/congestion_control/xqc_bbr2.h"
#include "src/congestion_control/xqc_cubic.h"
#include "src/congestion_control/xqc_bbr_common.h"
#include "src/transport/xqc_engine.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/transport/xqc_pacing.h"
#include "src/transport/xqc_packet.h"
#include "src/transport/xqc_packet_out.h"
#include "src/transport/xqc_frame.h"
#include "src/transport/xqc_conn.h"
#include "src/transport/xqc_stream.h"
#include "src/common/xqc_memory_pool.h"
#include "src/common/xqc_algorithm.h"
#include "src/congestion_control/xqc_sample.h"
#include "src/transport/xqc_pacing.h"
#include "src/transport/xqc_utils.h"
#include "src/transport/xqc_datagram.h"
#include "src/transport/xqc_reinjection.h"
#include "src/transport/xqc_observer.h"
#include <xquic/xqc_observer_clock.h>

#include <inttypes.h>
#include <stdio.h>

#define XQC_MP_DIAG_HIST_BUCKETS 11

static const uint64_t xqc_mp_diag_hist_limits_us[XQC_MP_DIAG_HIST_BUCKETS - 1] = {
    100, 250, 500, 1000, 2500, 5000, 10000, 20000, 50000, 100000
};

static size_t
xqc_send_ctl_diag_hist_index(uint64_t value)
{
    for (size_t i = 0; i < XQC_MP_DIAG_HIST_BUCKETS - 1; i++) {
        if (value <= xqc_mp_diag_hist_limits_us[i]) {
            return i;
        }
    }
    return XQC_MP_DIAG_HIST_BUCKETS - 1;
}

static const char *
xqc_send_ctl_diag_bbr_mode(uint8_t mode)
{
    switch (mode) {
    case 0: return "STARTUP";
    case 1: return "DRAIN";
    case 2: return "PROBE_BW";
    case 3: return "PROBE_RTT";
    default: return "UNKNOWN";
    }
}

static void
xqc_send_ctl_diag_maybe_tick(xqc_send_ctl_t *send_ctl, xqc_usec_t now)
{
    if (!send_ctl->diag.enabled || now - send_ctl->diag.last_tick_us
        < send_ctl->diag.interval_us)
    {
        return;
    }
    uint8_t mode = 255, full_bw = 0;
    xqc_bbr_info_interface_t *info =
        send_ctl->ctl_cong_callback->xqc_cong_ctl_info_cb;
    if (info && info->mode && info->full_bw_reached) {
        mode = info->mode(send_ctl->ctl_cong);
        full_bw = info->full_bw_reached(send_ctl->ctl_cong);
    }
    uint64_t cwnd = send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(
        send_ctl->ctl_cong);
    uint64_t sample_rate = send_ctl->sampler.delivery_rate;
    printf("[diag_bbr_tick] path=%" PRIu64 " mode=%s full_bw=%u"
           " est_bw_Bps=%" PRIu64 " sample_rate_Bps=%" PRIu64
           " sample_interval_us=%" PRIu64 " ack_elapse_us=%" PRIu64
           " send_elapse_us=%" PRIu64 " sample_app_limited=%u"
           " cwnd=%" PRIu64 " inflight=%u scheduled=%u"
           " pacing_Bps=%" PRIu64 " srtt_us=%" PRIu64
           " min_rtt_us=%" PRIu64 "\n", send_ctl->ctl_path->path_id,
           xqc_send_ctl_diag_bbr_mode(mode), full_bw,
           xqc_send_ctl_get_est_bw(send_ctl), sample_rate,
           send_ctl->sampler.interval, send_ctl->sampler.ack_elapse,
           send_ctl->sampler.send_elapse, send_ctl->sampler.is_app_limited,
           cwnd, send_ctl->ctl_bytes_in_flight,
           send_ctl->ctl_path->path_schedule_bytes,
           xqc_send_ctl_get_pacing_rate(send_ctl), send_ctl->ctl_srtt,
           send_ctl->ctl_minrtt);
    send_ctl->diag.last_tick_us = now;
}

static void
xqc_send_ctl_diag_record_sample(xqc_send_ctl_t *send_ctl,
    xqc_sample_type_t sample_type)
{
    if (send_ctl->ctl_conn->observer && sample_type == XQC_RATE_SAMPLE_VALID
        && send_ctl->sampler.interval > 0 && send_ctl->sampler.delivery_rate > 0)
    {
        xqc_observer_feedback_t *f = &send_ctl->observer_feedback;
        f->rate_samples++;
        f->app_samples += send_ctl->sampler.is_app_limited != 0;
        f->non_app_samples += send_ctl->sampler.is_app_limited == 0;
        f->last_rate_us = xqc_observer_clock_us();
        if (!f->last_rate_us) { send_ctl->ctl_conn->observer->invalid = 1; }
    }
    if (!send_ctl->diag.enabled) {
        return;
    }
    if (sample_type == XQC_RATE_SAMPLE_ACK_NOTHING) {
        send_ctl->diag.sample_ack_nothing++;
        return;
    }
    if (sample_type == XQC_RATE_SAMPLE_INTERVAL_TOO_SAMLL) {
        send_ctl->diag.sample_interval_too_small++;
        return;
    }
    send_ctl->diag.sample_valid++;
    send_ctl->diag.sample_app_limited += send_ctl->sampler.is_app_limited != 0;
    send_ctl->diag.sample_non_app_limited += send_ctl->sampler.is_app_limited == 0;
    uint64_t rate = send_ctl->sampler.delivery_rate;
    if (send_ctl->diag.sample_valid == 1
        || rate < send_ctl->diag.sample_rate_min)
    {
        send_ctl->diag.sample_rate_min = rate;
    }
    send_ctl->diag.sample_rate_max = xqc_max(send_ctl->diag.sample_rate_max,
        rate);
    send_ctl->diag.sample_rate_sum += rate;
}

void
xqc_send_ctl_diag_record_ack_mp(xqc_send_ctl_t *send_ctl,
    xqc_usec_t now, xqc_usec_t generation_delay, int has_gap,
    xqc_packet_number_t largest_ack)
{
    if (!send_ctl || !send_ctl->diag.enabled) {
        return;
    }
    send_ctl->diag.ack_mp_generated++;
    if (send_ctl->diag.last_ack_mp_us > 0) {
        uint64_t gap = now - send_ctl->diag.last_ack_mp_us;
        send_ctl->diag.ack_gap_sum_us += gap;
        if (send_ctl->diag.ack_mp_generated == 2
            || gap < send_ctl->diag.ack_gap_min_us)
        {
            send_ctl->diag.ack_gap_min_us = gap;
        }
        send_ctl->diag.ack_gap_max_us = xqc_max(
            send_ctl->diag.ack_gap_max_us, gap);
    }
    send_ctl->diag.last_ack_mp_us = now;
    send_ctl->diag.ack_generation_delay_sum_us += generation_delay;
    if (send_ctl->diag.ack_mp_generated == 1
        || generation_delay < send_ctl->diag.ack_generation_delay_min_us)
    {
        send_ctl->diag.ack_generation_delay_min_us = generation_delay;
    }
    send_ctl->diag.ack_generation_delay_max_us = xqc_max(
        send_ctl->diag.ack_generation_delay_max_us, generation_delay);
    if (send_ctl->diag.ack_mp_generated > 1
        && largest_ack >= send_ctl->diag.last_largest_ack)
    {
        send_ctl->diag.largest_ack_delta_max = xqc_max(
            send_ctl->diag.largest_ack_delta_max,
            largest_ack - send_ctl->diag.last_largest_ack);
    }
    send_ctl->diag.last_largest_ack = largest_ack;
    send_ctl->diag.ack_has_gap += has_gap != 0;
}

int 
xqc_send_ctl_may_remove_unacked_dgram(xqc_connection_t *conn, xqc_packet_out_t *po)
{
    // it is only called from loss detection function
    // po must not be inflight
    // po must be in unacked list
    po->po_flag |= XQC_POF_DROPPED_DGRAM;
    if (po->po_origin == NULL) {
        if (po->po_origin_ref_cnt == 0) {
            xqc_send_queue_remove_unacked(po, conn->conn_send_queue);
            xqc_send_queue_insert_free(po, &conn->conn_send_queue->sndq_free_packets, conn->conn_send_queue);
            return 1;
        }
        return 0;
    }

    po->po_origin->po_flag |= XQC_POF_DROPPED_DGRAM;
    if (po->po_origin->po_origin_ref_cnt >= 1) {
        po->po_origin->po_origin_ref_cnt--;
    }

    if (po->po_origin->po_origin_ref_cnt == 0) {
        // po_origin must be in unacked list && po_origin must be ahead of po in unacked list
        // if po_origin is still inflight, it will be removed when it is detected as lost
        if (!(po->po_origin->po_flag & XQC_POF_IN_FLIGHT)) {
            xqc_send_queue_remove_unacked(po->po_origin, conn->conn_send_queue);
            xqc_send_queue_insert_free(po->po_origin, &conn->conn_send_queue->sndq_free_packets, conn->conn_send_queue);
        } 
    }
    // remove po: it must not be inflight
    xqc_send_queue_remove_unacked(po, conn->conn_send_queue);
    xqc_send_queue_insert_free(po, &conn->conn_send_queue->sndq_free_packets, conn->conn_send_queue);
        
    return 1;
}

void 
xqc_send_ctl_on_dgram_dropped(xqc_connection_t *conn, xqc_packet_out_t *po)
{
    if (po->po_flag & XQC_POF_IN_FLIGHT) {
        xqc_send_ctl_decrease_inflight(conn, po);
    }

    po->po_flag |= XQC_POF_DROPPED_DGRAM;
    if (po->po_origin) {
        po->po_origin->po_flag |= XQC_POF_DROPPED_DGRAM;
    }
}

int
xqc_send_ctl_indirectly_ack_or_drop_po(xqc_connection_t *conn, xqc_packet_out_t *packet_out)
{
    xqc_path_ctx_t *path = xqc_conn_find_path_by_path_id(conn, packet_out->po_path_id);
    if (path == NULL) {
        return XQC_FALSE;
    }

    xqc_send_ctl_t *send_ctl = path->path_send_ctl;
    xqc_send_queue_t *send_queue = conn->conn_send_queue;

    if (packet_out->po_acked
        || (packet_out->po_origin && packet_out->po_origin->po_acked))
    {
        if (packet_out->po_origin && packet_out->po_origin->po_acked) {
            /* We should not do congestion control here. */
            xqc_send_ctl_on_packet_acked(send_ctl, packet_out, 0, 0);
        }
        xqc_send_queue_maybe_remove_unacked(packet_out, send_queue, path);
        return XQC_TRUE;
    }

    if (packet_out->po_frame_types & XQC_FRAME_BIT_DATAGRAM) {
        if ((packet_out->po_flag & XQC_POF_DROPPED_DGRAM)
            || (packet_out->po_origin && (packet_out->po_origin->po_flag & XQC_POF_DROPPED_DGRAM)))
        {
            xqc_send_ctl_on_dgram_dropped(conn, packet_out);
            xqc_send_queue_maybe_remove_unacked(packet_out, send_queue, path);
            return XQC_TRUE;
        }
    }

    return XQC_FALSE;
}


xqc_send_ctl_t *
xqc_send_ctl_create(xqc_path_ctx_t *path)
{
    xqc_connection_t *conn = path->parent_conn;

    xqc_send_ctl_t *send_ctl;
    send_ctl = xqc_pcalloc(conn->conn_pool, sizeof(xqc_send_ctl_t));
    if (send_ctl == NULL) {
        return NULL;
    }

    send_ctl->ctl_path = path;
    send_ctl->ctl_conn = conn;

    send_ctl->ctl_pto_count = 0;
    send_ctl->ctl_minrtt = XQC_MAX_UINT32_VALUE;
    send_ctl->ctl_srtt = conn->conn_settings.initial_rtt;
    send_ctl->ctl_rttvar = send_ctl->ctl_srtt / 2;
    send_ctl->ctl_latest_rtt = 0;
    send_ctl->ctl_max_bytes_in_flight = 0;
    send_ctl->ctl_reordering_packet_threshold = conn->conn_settings.loss_detection_pkt_thresh;
    send_ctl->ctl_reordering_time_threshold_shift = XQC_kTimeThresholdShift;
    send_ctl->ctl_first_rtt_sample_time = 0;

    for (size_t i = 0; i < XQC_PNS_N; i++) {
        send_ctl->ctl_largest_acked[i] = XQC_MAX_UINT64_VALUE;
        send_ctl->ctl_largest_received[i] = XQC_MAX_UINT64_VALUE;
        send_ctl->ctl_time_of_last_sent_ack_eliciting_packet[i] = 0;
        send_ctl->ctl_loss_time[i] = 0;
    }

    memset(&send_ctl->ctl_largest_acked_sent_time, 0,
           sizeof(send_ctl->ctl_largest_acked_sent_time));

    memset(&send_ctl->ctl_largest_recv_time, 0,
           sizeof(send_ctl->ctl_largest_recv_time));

    send_ctl->ctl_is_cwnd_limited = 0;
    send_ctl->ctl_delivered = 0;
    send_ctl->ctl_lost_pkts_number = 0;
    send_ctl->ctl_last_inflight_pkt_sent_time = 0;

    xqc_timer_init(&send_ctl->path_timer_manager, conn->log, send_ctl);
    xqc_timer_set(&send_ctl->path_timer_manager, XQC_TIMER_PATH_IDLE,
                  xqc_monotonic_timestamp(), xqc_path_get_idle_timeout(path) * 1000);

    if (conn->conn_settings.cong_ctrl_callback.xqc_cong_ctl_init_bbr) {
        send_ctl->ctl_cong_callback = &conn->conn_settings.cong_ctrl_callback;

    } else if (conn->conn_settings.cong_ctrl_callback.xqc_cong_ctl_init) {
        send_ctl->ctl_cong_callback = &conn->conn_settings.cong_ctrl_callback;

    } else {
        send_ctl->ctl_cong_callback = &xqc_cubic_cb;
    }
    send_ctl->ctl_cong = xqc_pcalloc(conn->conn_pool, send_ctl->ctl_cong_callback->xqc_cong_ctl_size());

    if (conn->conn_settings.cong_ctrl_callback.xqc_cong_ctl_init_bbr) {
        send_ctl->ctl_cong_callback->xqc_cong_ctl_init_bbr(send_ctl->ctl_cong,
                                                           &send_ctl->sampler, conn->conn_settings.cc_params);

    } else {
        send_ctl->ctl_cong_callback->xqc_cong_ctl_init(send_ctl->ctl_cong, send_ctl, conn->conn_settings.cc_params);
    }

    xqc_pacing_init(&send_ctl->ctl_pacing, conn->conn_settings.pacing_on, send_ctl);

    send_ctl->ctl_info.record_interval = XQC_DEFAULT_RECORD_INTERVAL;
    send_ctl->ctl_info.last_record_time = 0;
    send_ctl->ctl_info.last_rtt_time = 0;
    send_ctl->ctl_info.last_lost_time = 0;
    send_ctl->ctl_info.last_bw_time = 0;
    send_ctl->ctl_info.rtt_change_threshold = XQC_DEFAULT_RTT_CHANGE_THRESHOLD;
    send_ctl->ctl_info.bw_change_threshold = XQC_DEFAULT_BW_CHANGE_THRESHOLD;

    send_ctl->sampler.send_ctl = send_ctl;
    send_ctl->diag.enabled = conn->conn_settings.scheduler_params.mp_diag_enabled;
    send_ctl->diag.interval_us =
        (xqc_usec_t)(conn->conn_settings.scheduler_params.mp_diag_interval_ms
            ? conn->conn_settings.scheduler_params.mp_diag_interval_ms : 250)
        * 1000;
    send_ctl->diag.start_us = xqc_monotonic_timestamp();
    send_ctl->diag.last_tick_us = send_ctl->diag.start_us;

    xqc_log_event(conn->log, REC_PARAMETERS_SET, send_ctl, XQC_kGranularity, conn->conn_settings.cc_params);
    return send_ctl;
}

void
xqc_send_ctl_destroy(xqc_send_ctl_t *send_ctl)
{
    xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG, "|destroy|");

    if (send_ctl->diag.enabled && !send_ctl->diag.emitted) {
        send_ctl->diag.emitted = 1;
        uint64_t sample_avg = send_ctl->diag.sample_valid
            ? send_ctl->diag.sample_rate_sum / send_ctl->diag.sample_valid : 0;
        uint64_t ack_gap_avg = send_ctl->diag.ack_mp_generated > 1
            ? send_ctl->diag.ack_gap_sum_us
                / (send_ctl->diag.ack_mp_generated - 1) : 0;
        uint64_t ack_delay_avg = send_ctl->diag.ack_mp_generated
            ? send_ctl->diag.ack_generation_delay_sum_us
                / send_ctl->diag.ack_mp_generated : 0;
        printf("[diag_ack_path] path=%" PRIu64
               " ack_frames=%" PRIu64 " acked_packets=%" PRIu64
               " acked_bytes=%" PRIu64 " same_path_ack=%" PRIu64
               " cross_path_ack=%" PRIu64
               " inter_ack_gap_hist=%" PRIu64 ",%" PRIu64 ",%" PRIu64
               ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
               ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
               " ack_delay_hist=%" PRIu64 ",%" PRIu64 ",%" PRIu64
               ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
               ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
               "\n", send_ctl->ctl_path->path_id,
               send_ctl->diag.ack_frames, send_ctl->diag.acked_packets,
               send_ctl->diag.acked_bytes, send_ctl->diag.same_path_ack,
               send_ctl->diag.cross_path_ack,
               send_ctl->diag.inter_ack_gap_hist[0], send_ctl->diag.inter_ack_gap_hist[1],
               send_ctl->diag.inter_ack_gap_hist[2], send_ctl->diag.inter_ack_gap_hist[3],
               send_ctl->diag.inter_ack_gap_hist[4], send_ctl->diag.inter_ack_gap_hist[5],
               send_ctl->diag.inter_ack_gap_hist[6], send_ctl->diag.inter_ack_gap_hist[7],
               send_ctl->diag.inter_ack_gap_hist[8], send_ctl->diag.inter_ack_gap_hist[9],
               send_ctl->diag.inter_ack_gap_hist[10], send_ctl->diag.ack_delay_hist[0],
               send_ctl->diag.ack_delay_hist[1], send_ctl->diag.ack_delay_hist[2],
               send_ctl->diag.ack_delay_hist[3], send_ctl->diag.ack_delay_hist[4],
               send_ctl->diag.ack_delay_hist[5], send_ctl->diag.ack_delay_hist[6],
               send_ctl->diag.ack_delay_hist[7], send_ctl->diag.ack_delay_hist[8],
               send_ctl->diag.ack_delay_hist[9], send_ctl->diag.ack_delay_hist[10]);
        printf("[diag_bbr_path] path=%" PRIu64
               " sample_valid=%" PRIu64 " sample_ack_nothing=%" PRIu64
               " sample_interval_too_small=%" PRIu64
               " sample_app_limited=%" PRIu64
               " sample_non_app_limited=%" PRIu64
               " sample_rate_min=%" PRIu64 " sample_rate_avg=%" PRIu64
               " sample_rate_max=%" PRIu64 "\n",
               send_ctl->ctl_path->path_id, send_ctl->diag.sample_valid,
               send_ctl->diag.sample_ack_nothing,
               send_ctl->diag.sample_interval_too_small,
               send_ctl->diag.sample_app_limited,
               send_ctl->diag.sample_non_app_limited,
               send_ctl->diag.sample_rate_min, sample_avg,
               send_ctl->diag.sample_rate_max);
        printf("[diag_send_path] path=%" PRIu64
               " send_cwnd_block_count=%" PRIu64
               " send_cwnd_block_duration_us=%" PRIu64
               " pacing_block_count=%" PRIu64
               " pacing_block_duration_us=%" PRIu64
               " first_block_cwnd=%" PRIu64
               " first_block_pacing=%" PRIu64
               " both_blocked_cwnd_first=%" PRIu64
               " both_blocked_pacing_first=%" PRIu64
               " send_burst_events=%" PRIu64
               " send_burst_packets=%" PRIu64 " send_burst_bytes=%" PRIu64
               " send_burst_max_packets=%" PRIu64
               " send_burst_max_bytes=%" PRIu64
               " ack_mp_generated=%" PRIu64
               " ack_gap_us_min=%" PRIu64 " ack_gap_us_avg=%" PRIu64
               " ack_gap_us_max=%" PRIu64
               " ack_generation_delay_us_min=%" PRIu64
               " ack_generation_delay_us_avg=%" PRIu64
               " ack_generation_delay_us_max=%" PRIu64
               " largest_ack_delta_max=%" PRIu64
               " ack_has_gap=%" PRIu64 "\n",
               send_ctl->ctl_path->path_id,
               send_ctl->diag.send_cwnd_block_count,
               send_ctl->diag.send_cwnd_block_duration_us,
               send_ctl->diag.pacing_block_count,
               send_ctl->diag.pacing_block_duration_us,
               send_ctl->diag.first_block_cwnd,
               send_ctl->diag.first_block_pacing,
               send_ctl->diag.both_blocked_cwnd_first,
               send_ctl->diag.both_blocked_pacing_first,
               send_ctl->diag.send_burst_events,
               send_ctl->diag.send_burst_packets,
               send_ctl->diag.send_burst_bytes,
               send_ctl->diag.send_burst_max_packets,
               send_ctl->diag.send_burst_max_bytes,
               send_ctl->diag.ack_mp_generated,
               send_ctl->diag.ack_gap_min_us, ack_gap_avg,
               send_ctl->diag.ack_gap_max_us,
               send_ctl->diag.ack_generation_delay_min_us,
               ack_delay_avg,
               send_ctl->diag.ack_generation_delay_max_us,
               send_ctl->diag.largest_ack_delta_max,
               send_ctl->diag.ack_has_gap);
    }

    /* 从上到下4个pns的遍历，全都不一样 */
    for (xqc_pkt_num_space_t pns = 0; pns < XQC_PNS_N; ++pns) {
        send_ctl->ctl_bytes_ack_eliciting_inflight[pns] = 0;
    }

    send_ctl->ctl_bytes_in_flight = 0;
}

void
xqc_send_ctl_reset(xqc_send_ctl_t *send_ctl)
{
    xqc_arrival_path_reset(send_ctl->ctl_conn, send_ctl->ctl_path->path_id);
    xqc_connection_t *conn = send_ctl->ctl_conn;
    xqc_path_ctx_t *path = send_ctl->ctl_path;

    send_ctl->ctl_pto_count = 0;
    send_ctl->ctl_minrtt = XQC_MAX_UINT32_VALUE;
    send_ctl->ctl_srtt = conn->conn_settings.initial_rtt;
    send_ctl->ctl_rttvar = send_ctl->ctl_srtt / 2;
    send_ctl->ctl_max_bytes_in_flight = 0;
    send_ctl->ctl_reordering_packet_threshold = XQC_kPacketThreshold;
    send_ctl->ctl_reordering_time_threshold_shift = XQC_kTimeThresholdShift;
    send_ctl->ctl_ack_sent_cnt = 0;
    send_ctl->ctl_first_rtt_sample_time = 0;

    for (size_t i = 0; i < XQC_PNS_N; i++) {
        send_ctl->ctl_largest_acked[i] = XQC_MAX_UINT64_VALUE;
        send_ctl->ctl_largest_received[i] = XQC_MAX_UINT64_VALUE;
        send_ctl->ctl_time_of_last_sent_ack_eliciting_packet[i] = 0;
        send_ctl->ctl_loss_time[i] = 0;
    }

    memset(&send_ctl->ctl_largest_acked_sent_time, 0,
           sizeof(send_ctl->ctl_largest_acked_sent_time));

    memset(&send_ctl->ctl_largest_recv_time, 0,
           sizeof(send_ctl->ctl_largest_recv_time));

    send_ctl->ctl_is_cwnd_limited = 0;
    send_ctl->ctl_delivered = 0;
    send_ctl->ctl_lost_pkts_number = 0;
    send_ctl->ctl_last_inflight_pkt_sent_time = 0;

    xqc_timer_init(&send_ctl->path_timer_manager, conn->log, send_ctl);
    xqc_timer_set(&send_ctl->path_timer_manager, XQC_TIMER_PATH_IDLE,
                  xqc_monotonic_timestamp(), xqc_path_get_idle_timeout(path) * 1000);

    xqc_pacing_init(&send_ctl->ctl_pacing, conn->conn_settings.pacing_on, send_ctl);

    send_ctl->ctl_info.record_interval = XQC_DEFAULT_RECORD_INTERVAL;
    send_ctl->ctl_info.last_record_time = 0;
    send_ctl->ctl_info.last_rtt_time = 0;
    send_ctl->ctl_info.last_lost_time = 0;
    send_ctl->ctl_info.last_bw_time = 0;
    send_ctl->ctl_info.rtt_change_threshold = XQC_DEFAULT_RTT_CHANGE_THRESHOLD;
    send_ctl->ctl_info.bw_change_threshold = XQC_DEFAULT_BW_CHANGE_THRESHOLD;

    send_ctl->sampler.send_ctl = send_ctl;

    /*
     * Move all sent/unsent packets to the send queue for resending
     * Initial packets and 0-RTT packets with new packet header.
     * 
     * TODO: Refactoring packet generation: generate packet header before sent.
     * Then all we need to do is move the packets from the unack queue to the
     * send queue, and the rest of the queues will send normally.
     */

    xqc_list_head_t *pos, *next;
    xqc_packet_out_t *packet_out;
    xqc_send_queue_t *send_queue = conn->conn_send_queue;

    for (xqc_pkt_num_space_t pns = 0; pns < XQC_PNS_N; ++pns) {
        xqc_list_for_each_safe(pos, next, &send_queue->sndq_unacked_packets[pns]) {
            packet_out = xqc_list_entry(pos, xqc_packet_out_t, po_list);
            xqc_send_queue_remove_unacked(packet_out, send_queue);
            xqc_send_queue_move_to_tail(pos, &send_queue->sndq_send_packets);
            xqc_send_ctl_decrease_inflight(conn, packet_out);
        }
    }

    xqc_list_for_each_safe(pos, next, &send_queue->sndq_send_packets_high_pri) {
        xqc_send_queue_move_to_tail(pos, &send_queue->sndq_send_packets);
    }

    xqc_list_for_each_safe(pos, next, &send_queue->sndq_lost_packets) {
        xqc_send_queue_move_to_tail(pos, &send_queue->sndq_send_packets);
    }

    xqc_list_for_each_safe(pos, next, &send_queue->sndq_pto_probe_packets) {
        xqc_send_queue_move_to_tail(pos, &send_queue->sndq_send_packets);
    }

    xqc_log_event(conn->log, REC_PARAMETERS_SET, send_ctl, XQC_kGranularity, conn->conn_settings.cc_params);
}

xqc_pn_ctl_t *
xqc_pn_ctl_create(xqc_connection_t *conn)
{
    xqc_pn_ctl_t *pn_ctl;
    pn_ctl = xqc_pcalloc(conn->conn_pool, sizeof(xqc_pn_ctl_t));
    if (pn_ctl == NULL) {
        return NULL;
    }

    for (xqc_pkt_num_space_t i = XQC_PNS_INIT; i < XQC_PNS_N; i++) {
        xqc_memzero(&pn_ctl->ctl_recv_record[i], sizeof(xqc_recv_record_t));
        xqc_init_list_head(&pn_ctl->ctl_recv_record[i].list_head);
    }

    for (xqc_pkt_num_space_t i = XQC_PNS_INIT; i < XQC_PNS_N; i++) {
        if (xqc_ack_sent_record_init(&pn_ctl->ack_sent_record[i]) == XQC_ERROR) {
            return NULL;
        }
    }

    return pn_ctl;
}

void
xqc_pn_ctl_destroy(xqc_pn_ctl_t *pn_ctl)
{
    for (xqc_pkt_num_space_t pns = XQC_PNS_INIT; pns < XQC_PNS_N; pns++) {
        xqc_recv_record_destroy(&pn_ctl->ctl_recv_record[pns]);
    }

    for (xqc_pkt_num_space_t pns = XQC_PNS_INIT; pns < XQC_PNS_N; pns++) {
        xqc_ack_sent_record_destroy(&pn_ctl->ack_sent_record[pns]);
    }
}


xqc_pn_ctl_t *
xqc_get_pn_ctl(xqc_connection_t *conn, xqc_path_ctx_t *path)
{
    return path->path_pn_ctl;
}

void 
xqc_send_ctl_info_circle_record(xqc_send_ctl_t *send_ctl)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;
    if (conn->conn_type != XQC_CONN_TYPE_SERVER) {
        return; /* client do not need record */
    }
    if (conn->log->log_level < XQC_LOG_STATS) {
        return;
    }

    xqc_send_ctl_info_t *ctl_info = &send_ctl->ctl_info;

    xqc_usec_t now = xqc_monotonic_timestamp();
    if (ctl_info->record_interval < 10000) { /* minimum 10ms interval to avoid log flooding */
        return;
    }

    if (ctl_info->last_record_time + ctl_info->record_interval > now) { /* not yet time to record */
        return;
    }
    ctl_info->last_record_time = now;

    uint64_t cwnd = send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(send_ctl->ctl_cong);

    uint64_t bw = 0;
    uint64_t pacing_rate = 0;
    int mode = 0;
    int recovery = 0;
    int slow_start = 0;
    xqc_usec_t min_rtt = 0;

    if (send_ctl->ctl_cong_callback->xqc_cong_ctl_init_bbr) {
        bw = send_ctl->ctl_cong_callback->
             xqc_cong_ctl_get_bandwidth_estimate(send_ctl->ctl_cong);
        pacing_rate = send_ctl->ctl_cong_callback->
                      xqc_cong_ctl_get_pacing_rate(send_ctl->ctl_cong);
        mode = send_ctl->ctl_cong_callback->
               xqc_cong_ctl_info_cb->mode(send_ctl->ctl_cong);
        min_rtt = send_ctl->ctl_cong_callback->
                  xqc_cong_ctl_info_cb->min_rtt(send_ctl->ctl_cong);
    }
    recovery = send_ctl->ctl_cong_callback->xqc_cong_ctl_in_recovery(send_ctl->ctl_cong);
    if (send_ctl->ctl_cong_callback->xqc_cong_ctl_in_slow_start) {
        slow_start = send_ctl->ctl_cong_callback->xqc_cong_ctl_in_slow_start(send_ctl->ctl_cong);
    }
    uint64_t srtt = send_ctl->ctl_srtt;
    xqc_conn_log(conn, XQC_LOG_STATS,
                 "|path:%ui|"
                 "|cwnd:%ui|inflight:%ud|mode:%ud|applimit:%ud|pacing_rate:%ui|bw:%ui|"
                 "srtt:%ui|latest_rtt:%ui|min_rtt:%ui|send:%ud|lost:%ud|tlp:%ud|recv:%ud|"
                 "recovery:%ud|slow_start:%ud|conn_life:%ui|acked:%ui|delivered:%ui|"
                 "is_cwnd_limited:%d|",
                 send_ctl->ctl_path->path_id,
                 cwnd, send_ctl->ctl_bytes_in_flight,
                 mode, send_ctl->ctl_app_limited, pacing_rate, bw,
                 srtt, send_ctl->ctl_latest_rtt, min_rtt,
                 send_ctl->ctl_send_count, send_ctl->ctl_lost_count,
                 send_ctl->ctl_tlp_count,
                 send_ctl->ctl_recv_count,
                 recovery, slow_start,
                 now - conn->conn_create_time,
                 send_ctl->ctl_delivered - send_ctl->ctl_prior_delivered,
                 send_ctl->ctl_delivered,
                 send_ctl->ctl_is_cwnd_limited);

}


/*
 * QUIC's congestion control is based on TCP NewReno [RFC6582].  NewReno
 * is a congestion window based congestion control.  QUIC specifies the
 * congestion window in bytes rather than packets due to finer control
 * and the ease of appropriate byte counting [RFC3465].
 *
 * QUIC hosts MUST NOT send packets if they would increase
 * bytes_in_flight (defined in Appendix B.2) beyond the available
 * congestion window, unless the packet is a probe packet sent after a
 * PTO timer expires, as described in Section 6.3.

 * Implementations MAY use other congestion control algorithms, such as
 * Cubic [RFC8312], and endpoints MAY use different algorithms from one
 * another.  The signals QUIC provides for congestion control are
 * generic and are designed to support different algorithms.
 */
unsigned
xqc_send_ctl_calc_effective_cwnd(uint64_t raw_cwnd, uint64_t so_sndbuf)
{
    unsigned effective_cwnd = (unsigned)raw_cwnd;
    if (so_sndbuf > 0) {
        effective_cwnd = xqc_min(effective_cwnd, so_sndbuf);
    }
    return effective_cwnd;
}

int
xqc_send_ctl_can_send(xqc_send_ctl_t *send_ctl, xqc_packet_out_t *packet_out, uint32_t schedule_bytes)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;

    int can = 1;
    uint64_t raw_cwnd = send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(
        send_ctl->ctl_cong);
    unsigned congestion_window = xqc_send_ctl_calc_effective_cwnd(raw_cwnd,
        conn->conn_settings.so_sndbuf > 0
            ? (uint64_t)conn->conn_settings.so_sndbuf : 0);

    if (send_ctl->ctl_bytes_in_flight + schedule_bytes + packet_out->po_used_size > congestion_window) {
        can = 0;
    }

    xqc_conn_log(conn, XQC_LOG_DEBUG,
                 "|path:%ui|can:%d|pkt_sz:%ud|schedule_bytes:%ud|inflight:%ud|cwnd:%ud|conn:%p|stream_id:%ui|stream_offset:%ui|",
                 send_ctl->ctl_path->path_id,
                 can, packet_out->po_used_size, schedule_bytes, send_ctl->ctl_bytes_in_flight,
                 congestion_window, conn,
                 packet_out->po_stream_id, packet_out->po_stream_offset);
    return can;
}

xqc_bool_t
xqc_send_packet_cwnd_allows(xqc_send_ctl_t *send_ctl, 
    xqc_packet_out_t *packet_out, uint32_t schedule_bytes, xqc_usec_t now)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;

    if (XQC_CAN_IN_FLIGHT(packet_out->po_frame_types)) {
        /* packet with high priority first */
        if (!xqc_send_ctl_can_send(send_ctl, packet_out, schedule_bytes)) {
            xqc_log(conn->log, XQC_LOG_DEBUG, 
                    "|blocked by congestion control|po_sz:%ud|", packet_out->po_used_size);
            if (packet_out->po_send_cwnd_blk_ts == 0) {
                if (send_ctl->diag.enabled
                    && packet_out->po_send_pacing_blk_ts == 0)
                {
                    send_ctl->diag.first_block_cwnd++;
                }
                packet_out->po_send_cwnd_blk_ts = now;
            }
            if (send_ctl->diag.enabled) {
                send_ctl->diag.send_cwnd_block_count++;
            }
            if (conn->observer) { send_ctl->observer_cwnd_block_checks++; }
            return XQC_FALSE;
        }
    }

    return XQC_TRUE;
}

xqc_bool_t
xqc_send_packet_pacer_allows(xqc_send_ctl_t *send_ctl, 
    xqc_packet_out_t *packet_out, uint32_t schedule_bytes, xqc_usec_t now)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;

    if (XQC_CAN_IN_FLIGHT(packet_out->po_frame_types)) {

        if (xqc_pacing_is_on(&send_ctl->ctl_pacing)) {
            if (!xqc_pacing_can_write(&send_ctl->ctl_pacing, 
                    schedule_bytes + packet_out->po_used_size)) 
            {
                xqc_log(conn->log, XQC_LOG_DEBUG, "|pacing blocked|");
                if (packet_out->po_send_pacing_blk_ts == 0) {
                    if (send_ctl->diag.enabled
                        && packet_out->po_send_cwnd_blk_ts == 0)
                    {
                        send_ctl->diag.first_block_pacing++;
                    }
                    packet_out->po_send_pacing_blk_ts = now;
                }
                if (send_ctl->diag.enabled) {
                    send_ctl->diag.pacing_block_count++;
                }
                if (conn->observer) { send_ctl->observer_pacing_block_checks++; }
                return XQC_FALSE;
            }
        }
    }

    return XQC_TRUE;
}

xqc_bool_t
xqc_send_packet_check_cc(xqc_send_ctl_t *send_ctl, 
    xqc_packet_out_t *po, uint32_t schedule_bytes, xqc_usec_t now)
{
    return xqc_send_packet_cwnd_allows(send_ctl, po, schedule_bytes, now)
           && xqc_send_packet_pacer_allows(send_ctl, po, schedule_bytes, now);
}


void
xqc_send_queue_maybe_remove_unacked(xqc_packet_out_t *packet_out, xqc_send_queue_t *send_queue, xqc_path_ctx_t *path)
{
    /* it is origin & some pkt ref to this packet */
    if (packet_out->po_origin == NULL && packet_out->po_origin_ref_cnt != 0) {
        return;
    }

    if (path && (packet_out->po_flag & XQC_POF_IN_PATH_BUF_LIST)) {
        xqc_path_send_buffer_remove(path, packet_out);

    } else {
        xqc_send_queue_remove_unacked(packet_out, send_queue);
    }

    if (packet_out->po_origin
        && (--packet_out->po_origin->po_origin_ref_cnt) == 0)
    {
        /* po_origin could be an inflight one, thus requiring decrease inflight. */
        xqc_send_ctl_decrease_inflight(send_queue->sndq_conn, packet_out->po_origin);
        xqc_send_queue_remove_unacked(packet_out->po_origin, send_queue); /* TODO: ensure reinject packet will in path buf (not support yet) */
        xqc_send_queue_insert_free(packet_out->po_origin, &send_queue->sndq_free_packets, send_queue);
    }

    xqc_send_queue_insert_free(packet_out, &send_queue->sndq_free_packets, send_queue);
}

void
xqc_send_ctl_on_reset_stream_acked(xqc_send_ctl_t *send_ctl, xqc_packet_out_t *packet_out)
{
    if (packet_out->po_frame_types & XQC_FRAME_BIT_RESET_STREAM) {
        xqc_stream_t *stream;
        for (int i = 0; i < XQC_MAX_STREAM_FRAME_IN_PO; i++) {
            if (packet_out->po_stream_frames[i].ps_is_used == 0) {
                break;
            }
            stream = xqc_find_stream_by_id(packet_out->po_stream_frames[i].ps_stream_id, send_ctl->ctl_conn->streams_hash);
            if (stream != NULL && packet_out->po_stream_frames[i].ps_is_reset) {
                if (stream->stream_state_send == XQC_SEND_STREAM_ST_RESET_SENT) {
                    xqc_stream_send_state_update(stream, XQC_SEND_STREAM_ST_RESET_RECVD);
                    xqc_stream_maybe_need_close(stream);
                }
            }
        }
    }
}

void
xqc_send_ctl_increase_inflight(xqc_connection_t *conn, xqc_packet_out_t *packet_out)
{
    xqc_path_ctx_t *path = xqc_conn_find_path_by_path_id(conn, packet_out->po_path_id);
    if (path == NULL) {
        xqc_log(conn->log, XQC_LOG_WARN, "|can't find path by id|%ui|", packet_out->po_path_id);
        return;
    }

    xqc_send_ctl_t *send_ctl = path->path_send_ctl;
    if (!(packet_out->po_flag & XQC_POF_IN_FLIGHT) && XQC_CAN_IN_FLIGHT(packet_out->po_frame_types)) {
        if (XQC_IS_ACK_ELICITING(packet_out->po_frame_types)) {
            send_ctl->ctl_bytes_in_flight += packet_out->po_used_size;
            send_ctl->ctl_bytes_ack_eliciting_inflight[packet_out->po_pkt.pkt_pns] += packet_out->po_used_size;
            packet_out->po_flag |= XQC_POF_IN_FLIGHT;
        }
    }
}

void
xqc_send_ctl_decrease_inflight(xqc_connection_t *conn, xqc_packet_out_t *packet_out)
{
    xqc_path_ctx_t *path = xqc_conn_find_path_by_path_id(conn, packet_out->po_path_id);
    if (path == NULL) {
        xqc_log(conn->log, XQC_LOG_WARN, "|can't find path by id|%ui|", packet_out->po_path_id);
        return;
    }

    xqc_send_ctl_t *send_ctl = path->path_send_ctl;
    if (packet_out->po_flag & XQC_POF_IN_FLIGHT) {
        if (XQC_IS_ACK_ELICITING(packet_out->po_frame_types)) {
            send_ctl->ctl_bytes_ack_eliciting_inflight[packet_out->po_pkt.pkt_pns] = xqc_uint32_bounded_subtract(send_ctl->ctl_bytes_ack_eliciting_inflight[packet_out->po_pkt.pkt_pns], packet_out->po_used_size);
            send_ctl->ctl_bytes_in_flight = xqc_uint32_bounded_subtract(send_ctl->ctl_bytes_in_flight, packet_out->po_used_size);
            packet_out->po_flag &= ~XQC_POF_IN_FLIGHT;
        }
    }
}

void
xqc_send_ctl_on_pns_discard(xqc_send_ctl_t *send_ctl, xqc_pkt_num_space_t pns)
{
    send_ctl->ctl_time_of_last_sent_ack_eliciting_packet[pns] = 0;
    send_ctl->ctl_loss_time[pns] = 0;
    send_ctl->ctl_pto_count = 0;
    xqc_log(send_ctl->ctl_conn->log, XQC_LOG_INFO, "|xqc_send_ctl_set_loss_detection_timer on discard pns:%ud", pns);
    xqc_send_ctl_set_loss_detection_timer(send_ctl);
}


static void 
xqc_send_ctl_update_cwnd_limited(xqc_send_ctl_t *send_ctl, xqc_usec_t now)
{
    if (send_ctl->ctl_bytes_in_flight > send_ctl->ctl_max_bytes_in_flight) {
        send_ctl->ctl_max_bytes_in_flight = send_ctl->ctl_bytes_in_flight;
    }
    uint32_t cwnd_bytes = send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(send_ctl->ctl_cong);
    /* If we can not send the next full-size packet, we are CWND limited. */
    xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG, "|path:%ui|cwnd:%ud|inflight:%ud|",
            send_ctl->ctl_path->path_id, cwnd_bytes, send_ctl->ctl_bytes_in_flight);
      
    send_ctl->ctl_is_cwnd_limited = 0;
    uint32_t actual_mss = xqc_conn_get_mss(send_ctl->ctl_conn);
    if ((send_ctl->ctl_bytes_in_flight + actual_mss) > cwnd_bytes) {
        send_ctl->ctl_is_cwnd_limited = 1;
        /* record the time of cwnd limited */
        send_ctl->ctl_recent_cwnd_limitation_time[send_ctl->ctl_cwndlim_update_idx] = now;
        send_ctl->ctl_cwndlim_update_idx = (send_ctl->ctl_cwndlim_update_idx + 1) % 3;
    }
}


/**
 * OnPacketSent
 */
void
xqc_send_ctl_on_packet_sent(xqc_send_ctl_t *send_ctl, xqc_pn_ctl_t *pn_ctl, xqc_packet_out_t *packet_out, xqc_usec_t now)
{
    xqc_pkt_num_space_t pns = packet_out->po_pkt.pkt_pns;

    if (send_ctl->diag.enabled) {
        if (packet_out->po_send_cwnd_blk_ts > 0
            && now >= packet_out->po_send_cwnd_blk_ts)
        {
            send_ctl->diag.send_cwnd_block_duration_us +=
                now - packet_out->po_send_cwnd_blk_ts;
        }
        if (packet_out->po_send_pacing_blk_ts > 0
            && now >= packet_out->po_send_pacing_blk_ts)
        {
            send_ctl->diag.pacing_block_duration_us +=
                now - packet_out->po_send_pacing_blk_ts;
        }
        if (packet_out->po_send_cwnd_blk_ts > 0
            && packet_out->po_send_pacing_blk_ts > 0)
        {
            if (packet_out->po_send_cwnd_blk_ts
                <= packet_out->po_send_pacing_blk_ts)
            {
                send_ctl->diag.both_blocked_cwnd_first++;
            } else {
                send_ctl->diag.both_blocked_pacing_first++;
            }
        }
        if (send_ctl->diag.last_send_us == 0
            || now - send_ctl->diag.last_send_us > 1000)
        {
            send_ctl->diag.send_burst_events++;
            send_ctl->diag.current_burst_packets = 0;
            send_ctl->diag.current_burst_bytes = 0;
        }
        send_ctl->diag.current_burst_packets++;
        send_ctl->diag.current_burst_bytes += packet_out->po_enc_size;
        send_ctl->diag.send_burst_packets++;
        send_ctl->diag.send_burst_bytes += packet_out->po_enc_size;
        send_ctl->diag.send_burst_max_packets = xqc_max(
            send_ctl->diag.send_burst_max_packets,
            send_ctl->diag.current_burst_packets);
        send_ctl->diag.send_burst_max_bytes = xqc_max(
            send_ctl->diag.send_burst_max_bytes,
            send_ctl->diag.current_burst_bytes);
        send_ctl->diag.last_send_us = now;
    }

    xqc_sample_on_sent(packet_out, send_ctl, now);

    xqc_packet_number_t orig_pktnum = packet_out->po_origin ? packet_out->po_origin->po_pkt.pkt_num : 0;
    xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG,
            "|conn:%p|path:%ui|pkt_num:%ui|origin_pktnum:%ui|size:%ud|enc_size:%ud|pkt_type:%s|frame:%s|conn_state:%s|po_in_flight:%d|"
            "|retrans:%d|",
            send_ctl->ctl_conn, send_ctl->ctl_path->path_id, packet_out->po_pkt.pkt_num, orig_pktnum, packet_out->po_used_size, packet_out->po_enc_size,
            xqc_pkt_type_2_str(packet_out->po_pkt.pkt_type),
            xqc_frame_type_2_str(send_ctl->ctl_conn->engine, packet_out->po_frame_types),
            xqc_conn_state_2_str(send_ctl->ctl_conn->conn_state),
            packet_out->po_flag & XQC_POF_IN_FLIGHT ? 1: 0,
            packet_out->po_flag & (XQC_POF_LOST | XQC_POF_TLP));

    if (packet_out->po_frame_types 
        & (XQC_FRAME_BIT_DATA_BLOCKED 
           | XQC_FRAME_BIT_STREAM_DATA_BLOCKED 
           | XQC_FRAME_BIT_MAX_STREAM_DATA 
           | XQC_FRAME_BIT_MAX_DATA))
    {
        xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG,
            "|conn:%p|path:%ui|pkt_num:%ui|origin_pktnum:%ui|size:%ud|"
            "pkt_type:%s|frame:%s|conn_state:%s|po_in_flight:%d|",
            send_ctl->ctl_conn, send_ctl->ctl_path->path_id, 
            packet_out->po_pkt.pkt_num, orig_pktnum, packet_out->po_used_size,
            xqc_pkt_type_2_str(packet_out->po_pkt.pkt_type),
            xqc_frame_type_2_str(send_ctl->ctl_conn->engine, packet_out->po_frame_types),
            xqc_conn_state_2_str(send_ctl->ctl_conn->conn_state), 
            packet_out->po_flag & XQC_POF_IN_FLIGHT ? 1: 0);
    }

    if (packet_out->po_pkt.pkt_num > pn_ctl->ctl_largest_sent[pns]) {
        pn_ctl->ctl_largest_sent[pns] = packet_out->po_pkt.pkt_num;
    }

    send_ctl->ctl_bytes_send += packet_out->po_enc_size;
    if (pns == XQC_PNS_APP_DATA && (packet_out->po_frame_types & XQC_FRAME_BIT_STREAM)) {
        if (packet_out->po_flag & XQC_POF_REINJECTED_REPLICA) {
            ++send_ctl->ctl_conn->stream_replica;
        } else if (packet_out->po_origin) {
            ++send_ctl->ctl_conn->stream_retrans;
        } else {
            ++send_ctl->ctl_conn->stream_original;
        }
    }
    xqc_observer_on_packet_sent(send_ctl, packet_out);
    xqc_ca_state_t *ca = xqc_ca_state(send_ctl->ctl_conn);
    if (ca && send_ctl->ctl_path) {
        xqc_ca_sent(ca, send_ctl->ctl_path->path_id, packet_out->po_enc_size, now);
    }
    if (packet_out->po_flag & XQC_POF_REINJECTED_REPLICA) {
        send_ctl->ctl_reinjected_bytes_send += packet_out->po_enc_size;
    }
    if (packet_out->po_origin != NULL
        && !(packet_out->po_flag & XQC_POF_REINJECTED_REPLICA))
    {
        send_ctl->ctl_retrans_bytes_send += packet_out->po_enc_size;
    }
    if (packet_out->po_frame_types & (XQC_FRAME_BIT_STREAM | XQC_FRAME_BIT_DATAGRAM)) {
        send_ctl->ctl_app_bytes_send += packet_out->po_enc_size;
    }

    if (packet_out->po_largest_ack > 0) {
        xqc_ack_sent_record_add(&pn_ctl->ack_sent_record[pns], packet_out, send_ctl->ctl_srtt, now);
    }

    if (XQC_CAN_IN_FLIGHT(packet_out->po_frame_types)) {

        if (XQC_IS_ACK_ELICITING(packet_out->po_frame_types)) {
            send_ctl->ctl_time_of_last_sent_ack_eliciting_packet[pns] =
            packet_out->po_sent_time;
            send_ctl->ctl_last_sent_ack_eliciting_packet_number[pns] =
            packet_out->po_pkt.pkt_num;
        }

        xqc_conn_update_stream_stats_on_sent(send_ctl->ctl_conn, send_ctl, packet_out, now);

        xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG,
                "|path:%ui|inflight:%ud|applimit:%ui|",
                send_ctl->ctl_path->path_id, send_ctl->ctl_bytes_in_flight, send_ctl->ctl_app_limited);

        if (send_ctl->ctl_bytes_in_flight == 0) {

            if (send_ctl->ctl_cong_callback->xqc_cong_ctl_init_bbr
                && send_ctl->ctl_app_limited > 0)
            {

                send_ctl->ctl_cong_callback->xqc_cong_ctl_restart_from_idle(send_ctl->ctl_cong, send_ctl->ctl_delivered);
                xqc_log_event(send_ctl->ctl_conn->log, REC_CONGESTION_STATE_UPDATED, "restart");
            }

            if (!send_ctl->ctl_cong_callback->xqc_cong_ctl_init_bbr) {
                xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG, "|Restart from idle|");
                send_ctl->ctl_cong_callback->xqc_cong_ctl_restart_from_idle(send_ctl->ctl_cong, send_ctl->ctl_last_inflight_pkt_sent_time);
                xqc_log_event(send_ctl->ctl_conn->log, REC_CONGESTION_STATE_UPDATED, "restart");
            }
        }

        if (!(packet_out->po_flag & XQC_POF_IN_FLIGHT)) {
            xqc_send_ctl_increase_inflight(send_ctl->ctl_conn, packet_out);
            xqc_conn_increase_unacked_stream_ref(send_ctl->ctl_conn, packet_out);
        }

        if (XQC_IS_ACK_ELICITING(packet_out->po_frame_types)
            /* do not set loss detection timer for PMTUD probing */
            && !(packet_out->po_flag & XQC_POF_PMTUD_PROBING)) 
        {
            xqc_send_ctl_set_loss_detection_timer(send_ctl);
        }

        if (packet_out->po_flag & XQC_POF_LOST) {
            ++send_ctl->ctl_lost_count;
            send_ctl->ctl_recent_lost_count[0]++;
            packet_out->po_flag &= ~XQC_POF_LOST;

        }
        
        if (packet_out->po_flag & XQC_POF_TLP) {
            ++send_ctl->ctl_tlp_count;
            send_ctl->ctl_recent_lost_count[0]++;
            packet_out->po_flag &= ~XQC_POF_TLP;
        }

        /* record dgram stats */
        if (packet_out->po_frame_types & XQC_FRAME_BIT_DATAGRAM) {
            send_ctl->ctl_conn->dgram_stats.total_dgram++;
            send_ctl->ctl_dgram_send_count++;

            if (packet_out->po_flag & XQC_POF_REINJECTED_REPLICA) {
                send_ctl->ctl_reinj_dgram_send_count++;
            }

            if (packet_out->po_flag & XQC_POF_QOS_HIGH) {
                send_ctl->ctl_conn->dgram_stats.hp_dgram++;
                if (packet_out->po_flag & XQC_POF_REINJECTED_REPLICA) {
                    send_ctl->ctl_conn->dgram_stats.hp_red_dgram++;
                    if (packet_out->po_origin 
                        && packet_out->po_path_id != packet_out->po_origin->po_path_id)
                    {
                        send_ctl->ctl_conn->dgram_stats.hp_red_dgram_mp++;
                    }
                }
            }
            if (packet_out->po_flag & XQC_POF_QOS_PROBING) {
                send_ctl->ctl_conn->dgram_stats.timer_red_dgram++;
            }
        }

        ++send_ctl->ctl_send_count;
        send_ctl->ctl_recent_send_count[0]++;
        xqc_stream_path_metrics_on_send(send_ctl->ctl_conn, packet_out);

        send_ctl->ctl_last_inflight_pkt_sent_time = now;
        xqc_send_ctl_update_cwnd_limited(send_ctl, now);
    }

    if (packet_out->po_frame_types & XQC_FRAME_BIT_CONNECTION_CLOSE) {
        if (send_ctl->ctl_conn->conn_close_send_time == 0) {
            send_ctl->ctl_conn->conn_close_send_time = now;
        }
    }

    if (packet_out->po_frame_types & XQC_FRAME_BIT_HANDSHAKE_DONE) {
        send_ctl->ctl_conn->conn_flag |= XQC_CONN_FLAG_HANDSHAKE_DONE_SENT;
    }

    send_ctl->ctl_conn->conn_last_send_time = now;

    if (!send_ctl->ctl_recent_stats_timestamp) {
        send_ctl->ctl_recent_stats_timestamp = now;
    }

    if (now >= send_ctl->ctl_recent_stats_timestamp + (5 * send_ctl->ctl_srtt)) {
        send_ctl->ctl_recent_stats_timestamp = now;
        send_ctl->ctl_recent_lost_count[1] = send_ctl->ctl_recent_lost_count[0];
        send_ctl->ctl_recent_send_count[1] = send_ctl->ctl_recent_send_count[0];
        send_ctl->ctl_recent_lost_count[0] = 0;
        send_ctl->ctl_recent_send_count[0] = 0;
    }
}


xqc_int_t 
xqc_send_ctl_detect_optimistic_ack_attack(xqc_send_ctl_t *send_ctl, 
    xqc_pn_ctl_t *pn_ctl, xqc_ack_info_t *const ack_info, xqc_usec_t ack_recv_time)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;
    xqc_pktno_range_t *range = NULL;
    xqc_pkt_num_space_t pns = ack_info->pns;
    int i;
    
    if (!conn->conn_settings.disable_pn_skipping
        /* only check application data */
        && pns == XQC_PNS_APP_DATA 
        /* if ack is received after the next skip chance, 
           it is unlikely to be optimistic ack */
        && ack_recv_time < pn_ctl->ctl_next_skip_chance) 
    {
        for (i = ack_info->n_ranges - 1; i >= 0; i--) {
            range = &ack_info->ranges[i];
            /* check if skipped packet numbers are acked */
            if (xqc_max(range->low, pn_ctl->ctl_skipped_pn_low) <= xqc_min(range->high, pn_ctl->ctl_skipped_pn_high)) {
                xqc_log(conn->log, XQC_LOG_ERROR, "|optimistic ack attack detected|ack_range:%ui-%ui|skipped_range:%ui-%ui|", range->low, range->high, pn_ctl->ctl_skipped_pn_low, pn_ctl->ctl_skipped_pn_high);
                return -XQC_EPROTO;
            }
        }
    }

    return XQC_OK;
}


/**
 * OnAckReceived
 */
int
xqc_send_ctl_on_ack_received(xqc_send_ctl_t *send_ctl, xqc_pn_ctl_t *pn_ctl, xqc_send_queue_t *send_queue, xqc_ack_info_t *const ack_info, xqc_usec_t ack_recv_time, xqc_bool_t ack_on_same_path)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;

    xqc_packet_out_t *packet_out;
    xqc_list_head_t *pos, *next;
    xqc_pktno_range_t *range = &ack_info->ranges[ack_info->n_ranges - 1];
    xqc_pkt_num_space_t pns = ack_info->pns;

    uint64_t arrival_ack_freed = 0;
    xqc_damps_ack_t damps_ack = {0};
    int damps_feedback = 0;
    /* 标记ack info里是否有这条路径发出的包 */
    unsigned char has_acked = 0, update_largest_ack = 0, ignore_rtt = 0;
    unsigned char has_ack_eliciting = 0, spurious_loss_detected = 0;
    xqc_packet_number_t frame_largest_ack = ack_info->ranges[0].high;
    xqc_packet_number_t spurious_loss_pktnum = 0;
    xqc_usec_t spurious_loss_sent_time = 0;
    unsigned char need_del_record = 0;
    int stream_frame_acked = 0;

    if (xqc_send_ctl_detect_optimistic_ack_attack(send_ctl, pn_ctl, ack_info, ack_recv_time) < 0) {
        XQC_CONN_ERR(conn, TRA_PROTOCOL_VIOLATION);
        return -XQC_EPROTO;
    }

    if (send_ctl->diag.enabled) {
        send_ctl->diag.ack_frames++;
        send_ctl->diag.same_path_ack += ack_on_same_path != 0;
        send_ctl->diag.cross_path_ack += ack_on_same_path == 0;
        if (send_ctl->diag.last_ack_recv_us > 0) {
            uint64_t gap = ack_recv_time - send_ctl->diag.last_ack_recv_us;
            send_ctl->diag.inter_ack_gap_hist[
                xqc_send_ctl_diag_hist_index(gap)]++;
        }
        send_ctl->diag.last_ack_recv_us = ack_recv_time;
        send_ctl->diag.ack_delay_hist[
            xqc_send_ctl_diag_hist_index(ack_info->ack_delay)]++;
    }

    xqc_packet_number_t largest_acked_ack = xqc_ack_sent_record_on_ack(&pn_ctl->ack_sent_record[pns], ack_info);
    if (largest_acked_ack > pn_ctl->ctl_largest_acked_ack[pns]) {
        pn_ctl->ctl_largest_acked_ack[pns] = largest_acked_ack;
        need_del_record = 1;
    }

    /* 记录ack info里这条路径发出的最大pn的包 */
    xqc_packet_number_t path_largest_pkt_num = 0;

    xqc_init_sample_before_ack(&send_ctl->sampler);

    /* detect and remove acked packets */
    xqc_list_for_each_safe(pos, next, &send_queue->sndq_unacked_packets[pns]) {
        packet_out = xqc_list_entry(pos, xqc_packet_out_t, po_list);

        // 筛选出当前路径的packet
        if (packet_out->po_path_id != send_ctl->ctl_path->path_id) {
            continue;
        }

        // 直到pn超过frame_largest_ack，结束遍历
        if (packet_out->po_pkt.pkt_num > frame_largest_ack) {
            break;
        }

        // 如果pn大于pns所发的最大pn，报错
        if (packet_out->po_pkt.pkt_num > pn_ctl->ctl_largest_sent[pns]) {
            xqc_log(conn->log, XQC_LOG_ERROR, "|pkt is not sent yet|%ui|", packet_out->po_pkt.pkt_num);
            return -XQC_EPROTO;
        }

        // range从后数，ack range递增
        while (packet_out->po_pkt.pkt_num > range->high && range != ack_info->ranges) {
            --range;
        }

        if (packet_out->po_pkt.pkt_num >= range->low) {
            // this packet is acked
            if (send_ctl->diag.enabled) {
                send_ctl->diag.acked_packets++;
                send_ctl->diag.acked_bytes += packet_out->po_used_size;
            }

            // 修改标志位
            if (has_acked == 0) {
                /* 初始化 */
                send_ctl->ctl_prior_delivered = send_ctl->ctl_delivered;
                send_ctl->ctl_prior_bytes_in_flight = send_ctl->ctl_bytes_in_flight;

                has_acked = 1;
            }

            path_largest_pkt_num = packet_out->po_pkt.pkt_num;

            // 更新ctl_largest_acked
            // 若ack info里此路径最大pn大于path largest acked，更新 largest acked
            if (packet_out->po_pkt.pkt_num > send_ctl->ctl_largest_acked[pns] ||
                send_ctl->ctl_largest_acked[pns] == XQC_MAX_UINT64_VALUE)
			{
                update_largest_ack = 1;
                ignore_rtt = 0;
                send_ctl->ctl_largest_acked[pns] = packet_out->po_pkt.pkt_num;
                send_ctl->ctl_largest_acked_sent_time[pns] = packet_out->po_sent_time;
                if (packet_out->po_flag & XQC_POF_PMTUD_PROBING) {
                    ignore_rtt = 1;
                }
            }

            // 更新 largest_ack_both
            if (packet_out->po_largest_ack > pn_ctl->ctl_largest_acked_ack[pns]) {
                pn_ctl->ctl_largest_acked_ack[pns] = packet_out->po_largest_ack;
                need_del_record = 1;
            }

            xqc_log(conn->log, XQC_LOG_DEBUG,
                "|conn:%p|path:%ui|pkt_num:%ui|origin_pktnum:%ui|size:%ud|pns:%d|pkt_type:%s|frame:%s|conn_state:%s|frame_largest_ack:%ui|path_largest_ack:%ui|",
                conn, send_ctl->ctl_path->path_id, packet_out->po_pkt.pkt_num,
                (xqc_packet_number_t)packet_out->po_origin ? packet_out->po_origin->po_pkt.pkt_num : 0,
                packet_out->po_used_size, pns,
                xqc_pkt_type_2_str(packet_out->po_pkt.pkt_type),
                xqc_frame_type_2_str(conn->engine, packet_out->po_frame_types),
                xqc_conn_state_2_str(conn->conn_state),
                frame_largest_ack, send_ctl->ctl_largest_acked[pns]);

            // 更新sample
            xqc_update_sample(&send_ctl->sampler, packet_out, send_ctl, ack_recv_time);

            /* Packet previously declared lost gets acked */
            if (!(packet_out->po_flag & XQC_POF_SPURIOUS_LOSS) && (packet_out->po_flag & XQC_POF_RETRANSED)) {
                ++send_ctl->ctl_spurious_loss_count;
                if (!spurious_loss_detected) {
                    spurious_loss_detected = 1;
                    spurious_loss_pktnum = packet_out->po_pkt.pkt_num;
                    spurious_loss_sent_time = packet_out->po_sent_time;
                }
                packet_out->po_flag |= XQC_POF_SPURIOUS_LOSS;
            }

            if (packet_out->po_frame_types & XQC_FRAME_BIT_DATAGRAM) {
                xqc_datagram_notify_ack(conn, packet_out);
            }

            /* Count the first direct confirmation of the original, never a
             * retransmission ACK or a later duplicate range. */
            if (pns == XQC_PNS_APP_DATA && (packet_out->po_frame_types & XQC_FRAME_BIT_STREAM)
                && !packet_out->po_origin && !packet_out->po_acked
                && !(packet_out->po_flag & XQC_POF_REINJECTED_REPLICA)) {
                ++conn->stream_original_acked;
            }
            /* ACK_MP dispatch has already selected the acknowledged path.
             * Time feedback is usable even if the ACK travelled elsewhere. */
            int actual = 0, met = 0;
            uint32_t limit = conn->conn_settings.scheduler_params.damps_clock_us;
            if (limit && !packet_out->po_acked && packet_out->po_damps_arm && packet_out->po_damps_arm <= DAMPS_ARMS) {
                if (ack_info->times.count && ack_info->path_id == send_ctl->ctl_path->path_id) {
                    actual = xqc_mp_classify(&ack_info->times, packet_out->po_pkt.pkt_num,
                        packet_out->po_sent_time, ack_recv_time, packet_out->po_damps_deadline,
                        xqc_mp_clock_error(&conn->mp_clock, ack_recv_time), limit, &met);
                }
                if (actual > 0) {
                    damps_sample_t *sample = &damps_ack.arm[packet_out->po_damps_arm - 1];
                    ++sample->total;
                    sample->met += met;
                    ++conn->mp_actual;
                    conn->mp_actual_met += met;
                    damps_feedback = 1;
                } else if (actual < 0) {
                    ++conn->mp_uncertain;
                } else {
                    ++conn->mp_missing;
                }
            }
            /* Never turn a boundary-ambiguous observation into a training label. */
            if (!actual && !packet_out->po_acked && packet_out->po_damps_arm && ack_on_same_path
                && packet_out->po_damps_arm <= DAMPS_ARMS
                && send_ctl->ctl_minrtt < XQC_MAX_UINT32_VALUE
                && ack_recv_time >= packet_out->po_sent_time)
            {
                uint64_t elapsed = ack_recv_time - packet_out->po_sent_time;
                uint64_t delay = xqc_min(ack_info->ack_delay,
                    (uint64_t) conn->remote_settings.max_ack_delay * 1000);
                uint64_t reverse = send_ctl->ctl_minrtt / 2;
                if (elapsed >= send_ctl->ctl_minrtt + delay) {
                    reverse += delay;
                }
                uint64_t arrival = ack_recv_time - xqc_min(elapsed, reverse);
                damps_sample_t *sample = &damps_ack.arm[packet_out->po_damps_arm - 1];
                ++sample->total;
                sample->met += arrival <= packet_out->po_damps_deadline;
                if (limit) ++conn->mp_estimated;
                damps_feedback = 1;
            }

            uint64_t arrival_before_I = send_ctl->ctl_bytes_in_flight;
            xqc_send_ctl_on_packet_acked(send_ctl, packet_out, ack_recv_time, 1);
            if (arrival_before_I >= send_ctl->ctl_bytes_in_flight) {
                arrival_ack_freed += arrival_before_I - send_ctl->ctl_bytes_in_flight;
            }
            
            if (packet_out->po_used_size > conn->max_acked_po_size) {
                conn->max_acked_po_size = packet_out->po_used_size + XQC_TLS_AEAD_OVERHEAD_MAX_LEN;
            }
            

            xqc_send_queue_maybe_remove_unacked(packet_out, send_queue, NULL);

            xqc_log(conn->log, XQC_LOG_DEBUG, "|sndq_packets_used:%ud||sndq_packets_used_bytes:%ud|sndq_packets_free:%ud|",
                    send_queue->sndq_packets_used, send_queue->sndq_packets_used_bytes, send_queue->sndq_packets_free);

            if (XQC_IS_ACK_ELICITING(packet_out->po_frame_types)) {
                has_ack_eliciting = 1;
            }
        }
    }

    /* 此path没有ack */
    if (!has_acked) {
        if (send_ctl->diag.enabled) {
            send_ctl->diag.sample_ack_nothing++;
            xqc_send_ctl_diag_maybe_tick(send_ctl, ack_recv_time);
        }
        return XQC_OK;
    }

    if (damps_feedback) {
        xqc_damps_on_ack(conn->scheduler, send_ctl->ctl_path->path_id, &damps_ack);
    }

    if (update_largest_ack && has_ack_eliciting && ack_on_same_path) {
        if (!ignore_rtt) {
            /* 更新 ctl_latest_rtt */
            send_ctl->ctl_latest_rtt = ack_recv_time - send_ctl->ctl_largest_acked_sent_time[pns];
            /* 更新rtt */
            if (pns == XQC_PNS_APP_DATA && send_ctl->ctl_latest_rtt > 0) {
                conn->app_rtt_sum_us += send_ctl->ctl_latest_rtt;
                ++conn->app_rtt_samples;
            }
            xqc_send_ctl_update_rtt(send_ctl, &send_ctl->ctl_latest_rtt, ack_info->ack_delay);

        } else {
            xqc_log(conn->log, XQC_LOG_DEBUG, "|ignore_rtt:%ui|", ack_recv_time - send_ctl->ctl_largest_acked_sent_time[pns]);
        }

    }

    /* TODO: ECN */

    /* spurious loss */
    if (spurious_loss_detected) {
        xqc_send_ctl_on_spurious_loss_detected(send_ctl, pns, ack_recv_time, path_largest_pkt_num,
                                               spurious_loss_pktnum, spurious_loss_sent_time);
    }

    /* DetectAndRemoveLostPackets + OnPacketsLost */
    xqc_send_ctl_detect_lost(send_ctl, send_queue, pns, ack_recv_time);

    // 更新recv record
    if (need_del_record) {
        xqc_recv_record_del(&pn_ctl->ctl_recv_record[pns], pn_ctl->ctl_largest_acked_ack[pns] + 1);
        xqc_log(conn->log, XQC_LOG_DEBUG, "|xqc_recv_record_del from %ui|pns:%d|",
                pn_ctl->ctl_largest_acked_ack[pns] + 1, pns);
    }

    // xqc_recv_record_log(conn, &pn_ctl->ctl_recv_record[pns]);

    /*
     * reset pto_count unless the client is unsure if the server has
     * validated the client's address
     */
    if (xqc_conn_peer_complete_address_validation(conn)) {
        send_ctl->ctl_pto_count = 0;
    }

    xqc_log(conn->log, XQC_LOG_DEBUG, "|xqc_send_ctl_set_loss_detection_timer|acked|pto_count:%ud|", send_ctl->ctl_pto_count);
    xqc_send_ctl_set_loss_detection_timer(send_ctl);

    /* Clear app-limited field if the bubble is gone. */
    /* @NOTE: we need to clear it for Cubic/Reno as well. */
    if (send_ctl->ctl_app_limited 
        && send_ctl->ctl_delivered > send_ctl->ctl_app_limited)
    {
        send_ctl->ctl_app_limited = 0;
    }

    /* BBR */
    xqc_arrival_ack(send_ctl, ack_recv_time, arrival_ack_freed);
    if (send_ctl->ctl_cong_callback->xqc_cong_ctl_init_bbr /* && stream_frame_acked */) {

        uint64_t bw_before = 0, bw_after = 0;
        int bw_record_flag = 0;
        xqc_usec_t now = ack_recv_time;
        xqc_sample_type_t sample_type = xqc_generate_sample(&send_ctl->sampler, send_ctl, ack_recv_time);
        xqc_send_ctl_diag_record_sample(send_ctl, sample_type);
        if (sample_type == XQC_RATE_SAMPLE_VALID) {
            xqc_ca_rate_sample(send_ctl, ack_recv_time);
        }

        /* Make sure that we do not call BBR with a invalid sampler. */
        if (sample_type == XQC_RATE_SAMPLE_VALID) {
            if ((send_ctl->ctl_cong_callback->xqc_cong_ctl_get_bandwidth_estimate != NULL)
                && send_ctl->ctl_conn->log->log_level >= XQC_LOG_STATS
                && (send_ctl->ctl_info.last_bw_time + send_ctl->ctl_info.record_interval <= now))
            {
                bw_before = send_ctl->ctl_cong_callback->xqc_cong_ctl_get_bandwidth_estimate(send_ctl->ctl_cong);
                if (bw_before != 0) {
                    bw_record_flag = 1;
                }
            }

            send_ctl->ctl_cong_callback->xqc_cong_ctl_on_ack_multiple_pkts(send_ctl->ctl_cong, &send_ctl->sampler);
        }

        xqc_arrival_rate(send_ctl, ack_recv_time, sample_type == XQC_RATE_SAMPLE_VALID);
        if (send_ctl->ctl_conn->log->log_level >= XQC_LOG_DEBUG) {
            uint8_t mode, full_bw_reached;
            uint8_t recovery_mode, round_start;
            uint8_t packet_conservation, idle_restart;
            float pacing_gain, cwnd_gain;
            uint64_t min_rtt, recovery_start_time;
            xqc_bbr_info_interface_t *info = send_ctl->ctl_cong_callback->xqc_cong_ctl_info_cb;
            mode = info->mode(send_ctl->ctl_cong);
            full_bw_reached = info->full_bw_reached(send_ctl->ctl_cong);
            recovery_mode = info->recovery_mode(send_ctl->ctl_cong);
            round_start = info->round_start(send_ctl->ctl_cong);
            packet_conservation = info->packet_conservation(send_ctl->ctl_cong);
            idle_restart = info->idle_restart(send_ctl->ctl_cong);
            pacing_gain = info->pacing_gain(send_ctl->ctl_cong);
            cwnd_gain = info->cwnd_gain(send_ctl->ctl_cong);
            min_rtt = info->min_rtt(send_ctl->ctl_cong);
            recovery_start_time = info->recovery_start_time(send_ctl->ctl_cong);
            xqc_conn_log(conn, XQC_LOG_DEBUG,
                 "|bbr on ack|mode:%ud|pacing_rate:%ud|bw:%ud|"
                 "cwnd:%ui|full_bw_reached:%ud|inflight:%ud|"
                 "srtt:%ui|latest_rtt:%ui|min_rtt:%ui|applimit:%ud|"
                 "lost:%ud|recovery:%ud|recovery_start:%ui|"
                 "idle_restart:%ud|packet_conservation:%ud|round_start:%ud|",
                 (unsigned int) mode,
                 send_ctl->ctl_cong_callback->xqc_cong_ctl_get_pacing_rate(send_ctl->ctl_cong),
                 send_ctl->ctl_cong_callback->xqc_cong_ctl_get_bandwidth_estimate(send_ctl->ctl_cong),
                 send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(send_ctl->ctl_cong),
                 (unsigned int) full_bw_reached, send_ctl->ctl_bytes_in_flight,
                 send_ctl->ctl_srtt, send_ctl->ctl_latest_rtt, min_rtt,
                 send_ctl->sampler.is_app_limited, send_ctl->ctl_lost_count,
                 (unsigned int) recovery_mode, recovery_start_time, (unsigned int) idle_restart,
                 (unsigned int) packet_conservation, (unsigned int) round_start);
        }

        if (bw_record_flag) {
            bw_after = send_ctl->ctl_cong_callback->xqc_cong_ctl_get_bandwidth_estimate(send_ctl->ctl_cong);
            if (bw_after > 0) {
                if (xqc_sub_abs(bw_after, bw_before) * 100 > (bw_before * send_ctl->ctl_info.bw_change_threshold)) {

                    send_ctl->ctl_info.last_bw_time = now;
                    xqc_conn_log(conn, XQC_LOG_STATS,
                                 "|bandwidth change record|bw_before:%ui|bw_after:%ui|srtt:%ui|cwnd:%ui|",
                                 bw_before, bw_after, send_ctl->ctl_srtt, send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(send_ctl->ctl_cong));
                }
            }
        }

    } else if (send_ctl->ctl_cong_callback->xqc_cong_ctl_on_ack_multiple_pkts) {
        xqc_sample_type_t sample_type = xqc_generate_sample(&send_ctl->sampler, send_ctl, ack_recv_time);
        xqc_send_ctl_diag_record_sample(send_ctl, sample_type);
        if (sample_type == XQC_RATE_SAMPLE_VALID) {
            xqc_ca_rate_sample(send_ctl, ack_recv_time);
        }
        /* Currently, this is only the case for Copa. */
        if (sample_type != XQC_RATE_SAMPLE_ACK_NOTHING) {
            send_ctl->ctl_cong_callback->xqc_cong_ctl_on_ack_multiple_pkts(send_ctl->ctl_cong, &send_ctl->sampler);
        }
    }

    xqc_send_ctl_info_circle_record(send_ctl);
    xqc_send_ctl_diag_maybe_tick(send_ctl, ack_recv_time);
    xqc_log_event(conn->log, REC_METRICS_UPDATED, send_ctl);
    return XQC_OK;
}

/**
 * OnDatagramReceived
 */
void
xqc_send_ctl_on_dgram_received(xqc_send_ctl_t *send_ctl, size_t dgram_size)
{
    xqc_bool_t aal = xqc_send_ctl_check_anti_amplification(send_ctl, 0);

    send_ctl->ctl_bytes_recv += dgram_size;
    send_ctl->ctl_recv_count++;

    /*
     * If this datagram unblocks the server's anti-amplification limit,
     * arm the PTO timer to avoid deadlock.
     */

    if (aal && !xqc_send_ctl_check_anti_amplification(send_ctl, 0)) {
        xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG, "|anti-amplification state unlock|");
        xqc_send_ctl_set_loss_detection_timer(send_ctl);
    }
}

void
xqc_send_ctl_latest_rtt_tracking(xqc_send_ctl_t *send_ctl, xqc_usec_t *latest_rtt)
{
    /* if sum is closed to range */
    if (send_ctl->ctl_latest_rtt_square_sum > ((uint64_t)1 << 62)) {
        xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG, "|out of range|");
        return;
    }

    ++send_ctl->ctl_update_latest_rtt_count;

    xqc_msec_t sample = (*latest_rtt)/1000;
    send_ctl->ctl_latest_rtt_sum += sample;
    send_ctl->ctl_latest_rtt_square_sum += sample * sample;
}


/**
 * UpdateRtt
 */
void
xqc_send_ctl_update_rtt(xqc_send_ctl_t *send_ctl, xqc_usec_t *latest_rtt, xqc_usec_t ack_delay)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;
    if (conn->observer && *latest_rtt > 0) {
        send_ctl->observer_feedback.rtt_samples++;
        send_ctl->observer_feedback.last_rtt_us = xqc_observer_clock_us();
        if (!send_ctl->observer_feedback.last_rtt_us) { conn->observer->invalid = 1; }
    }

    xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG,
            "|before update rtt|conn:%p|srtt:%ui|rttvar:%ui|minrtt:%ui|latest_rtt:%ui|ack_delay:%ui|",
            send_ctl->ctl_conn, send_ctl->ctl_srtt, send_ctl->ctl_rttvar, send_ctl->ctl_minrtt, *latest_rtt, ack_delay);

    xqc_send_ctl_latest_rtt_tracking(send_ctl, latest_rtt);

    /* Based on {{RFC6298}}. */
    if (send_ctl->ctl_first_rtt_sample_time == 0) {
        send_ctl->ctl_minrtt = *latest_rtt;
        send_ctl->ctl_srtt = *latest_rtt;
        send_ctl->ctl_rttvar = *latest_rtt >> 1;
        send_ctl->ctl_first_rtt_sample_time = xqc_monotonic_timestamp();

    } else {
        send_ctl->ctl_minrtt = xqc_min(*latest_rtt, send_ctl->ctl_minrtt);

        if (xqc_conn_is_handshake_confirmed(send_ctl->ctl_conn)) {
            ack_delay = xqc_min(ack_delay, send_ctl->ctl_conn->remote_settings.max_ack_delay * 1000);
        }

        /* Adjust for ack delay if it's plausible. */
        xqc_usec_t adjusted_rtt = *latest_rtt;
        if (adjusted_rtt > ack_delay
            && (adjusted_rtt + 1000) >= (send_ctl->ctl_minrtt + ack_delay)) 
        {
            adjusted_rtt -= ack_delay;
        }

        uint64_t srtt = send_ctl->ctl_srtt;
        uint64_t rttvar = send_ctl->ctl_rttvar;

        /* rttvar = 3/4 * rttvar + 1/4 * abs(smoothed_rtt - adjusted_rtt)  */
        send_ctl->ctl_rttvar -= send_ctl->ctl_rttvar >> 2;
        send_ctl->ctl_rttvar += (send_ctl->ctl_srtt > adjusted_rtt
                            ? send_ctl->ctl_srtt - adjusted_rtt : adjusted_rtt - send_ctl->ctl_srtt) >> 2;

        /* smoothed_rtt = 7/8 * smoothed_rtt + 1/8 * adjusted_rtt */
        send_ctl->ctl_srtt -= send_ctl->ctl_srtt >> 3;
        send_ctl->ctl_srtt += adjusted_rtt >> 3;

        if (xqc_sub_abs(send_ctl->ctl_srtt, srtt)  > send_ctl->ctl_info.rtt_change_threshold) {
            xqc_usec_t now = xqc_monotonic_timestamp();
            if (send_ctl->ctl_info.last_rtt_time + send_ctl->ctl_info.record_interval <= now) {
                send_ctl->ctl_info.last_rtt_time = now;
                xqc_conn_log(send_ctl->ctl_conn, XQC_LOG_STATS, "|before update rtt|srtt:%ui|rttvar:%ui|"
                            "after update rtt|srtt:%ui|rttvar:%ui|minrtt:%ui|latest_rtt:%ui|ack_delay:%ui|",
                             srtt, rttvar, send_ctl->ctl_srtt, send_ctl->ctl_rttvar, send_ctl->ctl_minrtt, *latest_rtt, ack_delay);
            }
        }
    }

    xqc_conn_log(send_ctl->ctl_conn, XQC_LOG_DEBUG,
                 "|after update rtt|conn:%p|srtt:%ui|rttvar:%ui|minrtt:%ui|latest_rtt:%ui|ack_delay:%ui|",
                 send_ctl->ctl_conn, send_ctl->ctl_srtt, send_ctl->ctl_rttvar, send_ctl->ctl_minrtt, *latest_rtt, ack_delay);
}

void
xqc_send_ctl_on_spurious_loss_detected(xqc_send_ctl_t *send_ctl,
    xqc_pkt_num_space_t pns, xqc_usec_t ack_recv_time,
    xqc_packet_number_t largest_ack,
    xqc_packet_number_t spurious_loss_pktnum,
    xqc_usec_t spurious_loss_sent_time)
{
    if (!send_ctl->ctl_conn->conn_settings.spurious_loss_detect_on) {
        return;
    }

    /* Adjust Packet Threshold */
    if (largest_ack < spurious_loss_pktnum) {
        return;
    }
    send_ctl->ctl_reordering_packet_threshold = xqc_max(send_ctl->ctl_reordering_packet_threshold,
                                                        xqc_send_ctl_get_pkt_num_gap(send_ctl, pns, spurious_loss_pktnum, largest_ack) + 1);


    /* Adjust Time Threshold */
    if (ack_recv_time < spurious_loss_sent_time) {
        return;
    }
    xqc_usec_t reorder_time_interval = ack_recv_time - spurious_loss_sent_time;
    xqc_usec_t max_rtt = xqc_max(send_ctl->ctl_latest_rtt, send_ctl->ctl_srtt);
    while (max_rtt + (max_rtt >> send_ctl->ctl_reordering_time_threshold_shift) < reorder_time_interval
           && send_ctl->ctl_reordering_time_threshold_shift > 0)
    {
        --send_ctl->ctl_reordering_time_threshold_shift;
    }

    xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG, "|ctl_reordering_packet_threshold:%ui|ctl_reordering_time_threshold_shift:%d|",
            send_ctl->ctl_reordering_packet_threshold, send_ctl->ctl_reordering_time_threshold_shift);
}

/**
 * DetectAndRemoveLostPackets + OnPacketsLost
 */
void
xqc_send_ctl_detect_lost(xqc_send_ctl_t *send_ctl, xqc_send_queue_t *send_queue, xqc_pkt_num_space_t pns, xqc_usec_t now)
{
    xqc_list_head_t *pos, *next;
    xqc_packet_out_t *po, *largest_lost = NULL;
    uint64_t lost_n = 0;

    send_ctl->ctl_loss_time[pns] = 0;
    send_ctl->sampler.loss = 0;

    xqc_connection_t *conn = send_ctl->ctl_conn;

    if (send_ctl->ctl_largest_acked[pns] == XQC_MAX_UINT64_VALUE) {
        xqc_log(conn->log, XQC_LOG_WARN, "|exception|largest acked is not recorded|");
        return;
    }

    /* loss_delay = 9/8 * max(latest_rtt, smoothed_rtt) */
    xqc_usec_t loss_delay = xqc_max(send_ctl->ctl_latest_rtt, send_ctl->ctl_srtt);
    loss_delay += loss_delay >> send_ctl->ctl_reordering_time_threshold_shift;

    /* Minimum time of kGranularity before packets are deemed lost. */
    loss_delay = xqc_max(loss_delay, XQC_kGranularity * 1000);

    /* Packets sent before this time are deemed lost. */
    xqc_usec_t lost_send_time = now - loss_delay;

    /* Packets with packet numbers before this are deemed lost. */
    /* 若 lost_pn == XQC_MAX_UINT64_VALUE, 无丢包 */
    xqc_packet_number_t lost_pn = xqc_send_ctl_get_lost_sent_pn(send_ctl, pns);

    xqc_int_t repair_dgram = 0;
    xqc_reinjection_mode_t mode = conn->conn_settings.mp_enable_reinjection & XQC_REINJ_UNACK_BEFORE_SCHED;
    int has_reinjection = 0;

    xqc_list_for_each_safe(pos, next, &send_queue->sndq_unacked_packets[pns]) {
        po = xqc_list_entry(pos, xqc_packet_out_t, po_list);

        repair_dgram = 0;

        if (xqc_send_ctl_indirectly_ack_or_drop_po(conn, po)) {
            continue;
        }

        if (po->po_path_id != send_ctl->ctl_path->path_id) {
            continue;
        }

        /* If this packet is not lost, so is the next packet */
        if (po->po_pkt.pkt_num > send_ctl->ctl_largest_acked[pns]) {
            break;
        }

        /* Mark packet as lost, or set time when it should be marked. */
        if (po->po_sent_time <= lost_send_time
			|| (lost_pn != XQC_MAX_UINT64_VALUE && po->po_pkt.pkt_num <= lost_pn))
		{
            if (po->po_flag & XQC_POF_IN_FLIGHT) {

                /* reinjection */
                if (conn->enable_multipath
                    && conn->reinj_callback
                    && conn->reinj_callback->xqc_reinj_ctl_can_reinject
                    && conn->reinj_callback->xqc_reinj_ctl_can_reinject(conn->reinj_ctl, po, mode))
                {
                    if (xqc_conn_try_reinject_packet(conn, po) == XQC_OK) {
                        xqc_log(conn->log, XQC_LOG_DEBUG, "|MP|REINJ|reinject lost packets|"
                                "pkt_num:%ui|size:%ud|pkt_type:%s|frame:%s|",
                                po->po_pkt.pkt_num, po->po_used_size,
                                xqc_pkt_type_2_str(po->po_pkt.pkt_type),
                                xqc_frame_type_2_str(conn->engine, po->po_frame_types));
                        has_reinjection = 1;
                    }   
                }
                
                xqc_send_ctl_decrease_inflight(conn, po);

                if (po->po_frame_types & XQC_FRAME_BIT_DATAGRAM) {
                    send_ctl->ctl_lost_dgram_cnt++;
                    repair_dgram = xqc_datagram_notify_loss(conn, po);
                    if (conn->conn_settings.datagram_force_retrans_on) {
                        repair_dgram = XQC_DGRAM_RETX_ASKED_BY_APP;
                    }
                }

                if (XQC_NEED_REPAIR(po->po_frame_types) 
                    || (po->po_flag & XQC_POF_NOTIFY)
                    || repair_dgram == XQC_DGRAM_RETX_ASKED_BY_APP) 
                {
                    xqc_send_queue_copy_to_lost(po, send_queue, XQC_TRUE);

                } else {
                    if (po->po_frame_types & XQC_FRAME_BIT_DATAGRAM) {
                        xqc_send_ctl_on_dgram_dropped(conn, po);
                        xqc_send_queue_maybe_remove_unacked(po, conn->conn_send_queue, NULL);

                    } else {
                        /* remove the packet that does not need retransmission */
                        xqc_send_queue_remove_unacked(po, send_queue);
                        xqc_send_queue_insert_free(po, &send_queue->sndq_free_packets, send_queue);
                    }
                }

                conn->detected_loss_cnt++;
                lost_n++;

                xqc_log(conn->log, XQC_LOG_DEBUG, "|mark lost|pns:%d|pkt_num:%ui|"
                        "lost_pn:%ui|po_sent_time:%ui|lost_send_time:%ui|loss_delay:%ui|frame:%s|repair:%d|",
                        pns, po->po_pkt.pkt_num, lost_pn, po->po_sent_time, lost_send_time, loss_delay,
                        xqc_frame_type_2_str(conn->engine, po->po_frame_types), XQC_NEED_REPAIR(po->po_frame_types));
                xqc_log_event(conn->log, REC_PACKET_LOST, po, lost_pn, lost_send_time, loss_delay);

            } else {
                xqc_log(conn->log, XQC_LOG_DEBUG, "|it's a copy of origin pkt|acked:%d|origin_acked:%d|origin_ref_cnt:%d|",
                        po->po_acked, po->po_origin ? po->po_origin->po_acked : -1,
                        po->po_origin ? po->po_origin->po_origin_ref_cnt : -1);
                continue;
            }

            /* remember largest_loss for OnPacketsLost */
            if (largest_lost == NULL
                || (po->po_pkt.pkt_num > largest_lost->po_pkt.pkt_num))
            {
                largest_lost = po;
            }

        } else {
            if (send_ctl->ctl_loss_time[pns] == 0) {
                send_ctl->ctl_loss_time[pns] = po->po_sent_time + loss_delay;

            } else {
                send_ctl->ctl_loss_time[pns] = xqc_min(send_ctl->ctl_loss_time[pns], po->po_sent_time + loss_delay);
            }
        }
    }

    if (has_reinjection) {
        xqc_path_ctx_t *path;
        xqc_list_for_each_safe(pos, next, &conn->conn_paths_list) {
            path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
            xqc_list_splice_tail_init(&path->path_reinj_tmp_buf,
                                      &path->path_schedule_buf[XQC_SEND_TYPE_NORMAL]);
        }
    }

    /* update statistic */
    send_ctl->ctl_lost_pkts_number += lost_n;
    send_ctl->sampler.loss = lost_n;

    /**
     * OnPacketsLost
     */
    if (largest_lost) {
        /*
         * Start a new congestion epoch if the last lost packet
         * has passed the end of the previous recovery epoch.
         * enter loss recovery here
         */
        xqc_log(conn->log, XQC_LOG_DEBUG, "|OnLostDetection|largest_lost sent time: %lu|", largest_lost->po_sent_time);
        xqc_send_ctl_congestion_event(send_ctl, largest_lost->po_sent_time);

        if (send_ctl->ctl_first_rtt_sample_time == 0) {
            return;
        }

        /* Collapse congestion window if persistent congestion */
        if (send_ctl->ctl_cong_callback->xqc_cong_ctl_reset_cwnd
            && xqc_send_ctl_in_persistent_congestion(send_ctl, largest_lost, now))
        {
            /* For loss-based CCs, it means we are gonna slow start again. */
            send_ctl->ctl_max_bytes_in_flight = 0;
            /* we reset BBR's cwnd here */
            xqc_log(conn->log, XQC_LOG_DEBUG, "|OnLostDetection|%s|", "Persistent congestion occurs");
            send_ctl->ctl_cong_callback->xqc_cong_ctl_reset_cwnd(send_ctl->ctl_cong);
        }

        if (send_ctl->ctl_info.last_lost_time + send_ctl->ctl_info.record_interval <= now) {
            xqc_usec_t lost_interval = now - send_ctl->ctl_info.last_lost_time;
            send_ctl->ctl_info.last_lost_time = now;
            uint64_t lost_count = send_ctl->ctl_lost_count + lost_n - send_ctl->ctl_info.last_lost_count;
            uint64_t send_count = send_ctl->ctl_send_count - send_ctl->ctl_info.last_send_count;
            send_ctl->ctl_info.last_lost_count = send_ctl->ctl_lost_count + lost_n;
            send_ctl->ctl_info.last_send_count = send_ctl->ctl_send_count;
            uint64_t bw = 0;
            if (send_ctl->ctl_cong_callback->xqc_cong_ctl_get_bandwidth_estimate) {
                bw = send_ctl->ctl_cong_callback->xqc_cong_ctl_get_bandwidth_estimate(send_ctl->ctl_cong);
            }
            xqc_conn_log(conn, XQC_LOG_STATS, "|lost interval:%ui|lost_count:%ui|send_count:%ui|pkt_num:%ui"
                        "|po_send_time:%ui|srtt:%ui|cwnd:%ud|bw:%ui|conn_life:%ui|now:%ui|last_lost_time:%ui|",
                        lost_interval, lost_count, send_count, largest_lost->po_pkt.pkt_num, largest_lost->po_sent_time, send_ctl->ctl_srtt,
                        send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(send_ctl->ctl_cong), bw, now - conn->conn_create_time);
        }
    }
}

/**
 * InPersistentCongestion
 */
xqc_bool_t
xqc_send_ctl_in_persistent_congestion(xqc_send_ctl_t *send_ctl, xqc_packet_out_t *largest_lost, xqc_usec_t now)
{
    if (send_ctl->ctl_pto_count >= XQC_CONSECUTIVE_PTO_THRESH) {
        xqc_usec_t duration = (send_ctl->ctl_srtt + xqc_max(send_ctl->ctl_rttvar << 2, XQC_kGranularity * 1000)
            + send_ctl->ctl_conn->remote_settings.max_ack_delay * 1000) * XQC_kPersistentCongestionThreshold;
        if (now - largest_lost->po_sent_time > duration) {
            return XQC_TRUE;
        }
    }

    return XQC_FALSE;
}

/**
 * CongestionEvent
 */
void
xqc_send_ctl_congestion_event(xqc_send_ctl_t *send_ctl, xqc_usec_t sent_time)
{
    if (send_ctl->ctl_cong_callback->xqc_cong_ctl_on_lost) {
        send_ctl->ctl_cong_callback->xqc_cong_ctl_on_lost(send_ctl->ctl_cong, sent_time);
    }
}


/**
 * IsAppLimited
 */
int
xqc_send_ctl_is_app_limited(xqc_send_ctl_t *send_ctl)
{
    return send_ctl->ctl_app_limited > 0;
}

/* This function is called inside cc's on_ack callbacks if needed */
int
xqc_send_ctl_is_cwnd_limited(xqc_send_ctl_t *send_ctl)
{
    if (send_ctl->ctl_cong_callback->xqc_cong_ctl_in_slow_start(send_ctl->ctl_cong)) {
        uint32_t double_cwnd = send_ctl->ctl_max_bytes_in_flight << 1;
        uint32_t cwnd = send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(send_ctl->ctl_cong);
        xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG,
                "|cwnd: %ud, 2*max_inflight: %ud|", cwnd, double_cwnd);
        return cwnd < double_cwnd;
    }
    return (send_ctl->ctl_is_cwnd_limited);
}

void
xqc_send_ctl_cc_on_ack(xqc_send_ctl_t *send_ctl, xqc_packet_out_t *acked_packet,
                       xqc_usec_t now)
{
    if (send_ctl->ctl_cong_callback->xqc_cong_ctl_on_ack) {
        send_ctl->ctl_cong_callback->xqc_cong_ctl_on_ack(send_ctl->ctl_cong, acked_packet, now);
    }
    /* For CUBIC debug */
#if 0
    // xqc_cubic_t *c = (xqc_cubic_t*)(send_ctl->ctl_cong);
    // xqc_log(send_ctl->ctl_conn->log, XQC_LOG_WARN, "|cubic|time: %ui, sent_time: %ui, rtt: %ui|acked: %ud|"
    //         "cwnd: %ud, ssthresh: %ud, recovery: 0, cwnd_limited: 0, in_lss: 0|",
    //         now, acked_packet->po_sent_time, now - acked_packet->po_sent_time,
    //         acked_packet->po_used_size,
    //         c->cwnd/1200, c->ssthresh/1200);
    xqc_cubic_kernel_t *c = (xqc_cubic_kernel_t*)(send_ctl->ctl_cong);
    xqc_log(send_ctl->ctl_conn->log, XQC_LOG_ERROR, "|pathid:%ui|cubic|time: %ui, sent_time: %ui, rtt: %ui|acked: %ud|"
            "cwnd: %ud, ssthresh: %ud, delay_min: %ui, "
            "tcp_cwnd: %ud, cnt: %ud, last_max_cwnd: %ud,"
            "last_cwnd: %ud, last_time: %ui, orig_point: %ud,"
            "K: %ud, epoch_start: %ui, ack_cnt: %ud, "
            "cwnd_cnt: %ud, init_cwnd: %ud, recovery: %ui|cwnd_limited: %ud|"
            "hystart++|"
            "prev_delivered: %ui, next_deliverd: %ui, po_delivered: %ui, "
            "curr_mrtt: %ui, last_mrtt: %ui, rtt_cnt: %ud, "
            "in_lss: %ud, lss_bytes: %ud, total_delivered: %ui|pktnum: %ui, PNS: %ud|",
            send_ctl->ctl_path->path_id,
            now, acked_packet->po_sent_time, now - acked_packet->po_sent_time,
            acked_packet->po_used_size,
            c->cwnd, c->ssthresh, c->delay_min,
            c->tcp_cwnd, c->cnt, c->last_max_cwnd,
            c->last_cwnd, c->last_time, c->bic_origin_point, c->bic_K,
            c->epoch_start, c->ack_cnt, c->cwnd_cnt, c->init_cwnd,
            c->recovery_start_time,
            send_ctl->ctl_is_cwnd_limited,
            c->prev_round_delivered, c->next_round_delivered, acked_packet->po_delivered,
            c->current_round_mrtt, c->last_round_mrtt, c->rtt_sample_cnt,
            c->in_lss, c->lss_accumulated_bytes, c->ctl_ctx->ctl_delivered,
            acked_packet->po_pkt.pkt_num, acked_packet->po_pkt.pkt_pns);
#endif
}

void
xqc_send_ctl_on_pmtud_ping_acked(xqc_send_ctl_t *send_ctl, 
    xqc_packet_out_t *po)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;
    xqc_path_ctx_t *path = xqc_conn_find_path_by_path_id(conn, po->po_path_id);

    if (path == NULL || path->path_state >= XQC_PATH_STATE_CLOSING) {
        xqc_log(conn->log, XQC_LOG_WARN, 
                "|PMTUD probe acked on invalid path|path:%ui|", 
                po->po_path_id);
    }
    
    if (po->po_buf_size > path->curr_pkt_out_size) {
        /* update path MTU */
        path->curr_pkt_out_size = po->po_buf_size;
        path->path_max_pkt_out_size = po->po_max_pkt_out_size;
        xqc_conn_try_to_update_mss(conn);
    }
}

/**
 * OnPacketAcked
 */
void
xqc_send_ctl_on_packet_acked(xqc_send_ctl_t *send_ctl,
    xqc_packet_out_t *acked_packet, xqc_usec_t now, int do_cc)
{
    xqc_stream_t *stream;
    xqc_packet_out_t *packet_out = acked_packet;
    xqc_connection_t *conn = send_ctl->ctl_conn;
    xqc_bool_t notify_ping;

    if ((conn->conn_type == XQC_CONN_TYPE_SERVER) && (acked_packet->po_frame_types & XQC_FRAME_BIT_HANDSHAKE_DONE)) {
        conn->conn_flag |= XQC_CONN_FLAG_HANDSHAKE_DONE_ACKED;
    }

    xqc_conn_decrease_unacked_stream_ref(send_ctl->ctl_conn, packet_out);

    /* If a packet marked as STREAM_CLOSED, when it is acked, it comes here */
    if (packet_out->po_flag & XQC_POF_IN_FLIGHT) {
        xqc_send_ctl_decrease_inflight(send_ctl->ctl_conn, packet_out);

        if (packet_out->po_frame_types & XQC_FRAME_BIT_RESET_STREAM) {
            xqc_send_ctl_on_reset_stream_acked(send_ctl, packet_out);
        }

        if (packet_out->po_frame_types & XQC_FRAME_BIT_CRYPTO && packet_out->po_pkt.pkt_pns == XQC_PNS_HSK) {
            conn->conn_flag |= XQC_CONN_FLAG_HSK_ACKED;
        }

        if (packet_out->po_frame_types & XQC_FRAME_BIT_PING) {
            if (conn->app_proto_cbs.conn_cbs.conn_ping_acked
                && (packet_out->po_flag & XQC_POF_NOTIFY))
            {
                notify_ping = XQC_TRUE;
                if (packet_out->po_pr && packet_out->po_pr->notified) {
                    notify_ping = XQC_FALSE;
                }

                if (notify_ping) {
                    conn->app_proto_cbs.conn_cbs.conn_ping_acked(conn, &conn->scid_set.user_scid,
                                                        packet_out->po_user_data, conn->user_data, conn->proto_data);
                    if (packet_out->po_pr) {
                        packet_out->po_pr->notified = XQC_TRUE;
                    }
                }

            }
            /* PTMUD probing success */
            if (packet_out->po_flag & XQC_POF_PMTUD_PROBING) {
                xqc_send_ctl_on_pmtud_ping_acked(send_ctl, packet_out);
            }
        }

        
        if (packet_out->po_frame_types & (XQC_FRAME_BIT_NEW_CONNECTION_ID | XQC_FRAME_BIT_MP_NEW_CONNECTION_ID)) {
            xqc_cid_set_on_cid_acked(&conn->scid_set, packet_out->po_new_cid_path, packet_out->po_new_cid_seq);
        }
        

        if (do_cc) {
            xqc_send_ctl_cc_on_ack(send_ctl, packet_out, now);
        }
    }

    packet_out->po_acked = 1;
    if (packet_out->po_origin) {
        packet_out->po_origin->po_acked = 1;
    }
}


xqc_usec_t
xqc_send_ctl_get_pto_time_and_space(xqc_send_ctl_t *send_ctl, xqc_usec_t now, xqc_pkt_num_space_t *pns_ret)
{
    xqc_usec_t t, duration;
    xqc_usec_t pto_timeout = XQC_MAX_UINT64_VALUE;
    xqc_connection_t *c = send_ctl->ctl_conn;
    xqc_int_t pto_cnt = send_ctl->ctl_pto_count;
    double  backoff = xqc_send_ctl_pow_x(c->conn_settings.pto_backoff_factor, send_ctl->ctl_pto_count);

    /* set a cap to avoid PTO timeout overflow */
    backoff = xqc_min(backoff, 1 << 16);

    /* get pto duration */
    if (c->conn_settings.control_pto_value) {
        duration = send_ctl->ctl_srtt + send_ctl->ctl_srtt / 4;

    } else {
        duration = (send_ctl->ctl_srtt
                   + xqc_max(4 * send_ctl->ctl_rttvar, XQC_kGranularity * 1000));
    }

    /* RTT has not been measured yet*/
    if (send_ctl->ctl_first_rtt_sample_time == 0
        && c->conn_settings.initial_pto_duration != 0) 
    {
        duration = c->conn_settings.initial_pto_duration;
    }

    duration *= backoff;
    
    xqc_log(c->log, XQC_LOG_DEBUG, 
            "|srtt:%ud|rtt_var:%ud|pto_duration:%ud|backoff_factor:%.2f|backoff:%.2f|pto_cnt:%d|max_ack_delay:%d|",
            send_ctl->ctl_srtt, send_ctl->ctl_rttvar, duration, 
            c->conn_settings.pto_backoff_factor, backoff, pto_cnt, c->remote_settings.max_ack_delay);

    /* Arm PTO from now when there are no inflight packets */
    if (send_ctl->ctl_bytes_in_flight == 0) {
        /* assert(!PeerCompletedAddressValidation()) */
        if (xqc_conn_peer_complete_address_validation(c)) {
            xqc_log(c->log, XQC_LOG_WARN, "|exception|handshake not confirmed");
            /* return pto_timeout; */
        }

        pto_timeout = xqc_monotonic_timestamp() + duration;
        if (xqc_conn_has_hsk_keys(c)) {
            *pns_ret = XQC_PNS_HSK;

        } else {
            *pns_ret = XQC_PNS_INIT;
        }

    } else {
        *pns_ret = XQC_PNS_INIT;

        for (xqc_pkt_num_space_t pns = XQC_PNS_INIT; pns <= XQC_PNS_APP_DATA; ++pns) {
            xqc_log(c->log, XQC_LOG_DEBUG, "|conn:%p|path:%ui|PNS: %ud, unacked: %ud|",
                    c, send_ctl->ctl_path->path_id, pns, send_ctl->ctl_bytes_ack_eliciting_inflight[pns]);

            /* skip if no bytes inflight in pns */
            if (send_ctl->ctl_bytes_ack_eliciting_inflight[pns] > 0) {
                /* Skip Application Data until handshake confirmed. */
                if (pns == XQC_PNS_APP_DATA) {
                    if (!xqc_conn_is_handshake_confirmed(send_ctl->ctl_conn)) {
                        xqc_log(c->log, XQC_LOG_DEBUG, "|handshake not confirmed|");
                        break;
                    }

                    duration += c->remote_settings.max_ack_delay * 1000 * backoff;
                }

                t = send_ctl->ctl_time_of_last_sent_ack_eliciting_packet[pns] + duration;
                if (t < pto_timeout) {
                    pto_timeout = t;
                    *pns_ret = pns;
                }
            }
        }
    }

    return pto_timeout;
}


/**
 * SetLossDetectionTimer
 */
void
xqc_send_ctl_set_loss_detection_timer(xqc_send_ctl_t *send_ctl)
{
    xqc_pkt_num_space_t pns;

    xqc_connection_t *conn = send_ctl->ctl_conn;
    xqc_path_ctx_t *path = send_ctl->ctl_path;
    xqc_usec_t now = xqc_monotonic_timestamp();
    xqc_usec_t interval = 0;

    xqc_usec_t loss_time = xqc_send_ctl_get_earliest_loss_time(send_ctl, &pns);
    interval = (loss_time > now) ? (loss_time - now) : 0;
    if (loss_time != 0) {
        xqc_log(conn->log, XQC_LOG_DEBUG, "|xqc_timer_set|earliest loss time|XQC_TIMER_LOSS_DETECTION|"
                "conn:%p|path:%ui|pns:%d|expire:%ui|now:%ui|interval:%ui|", conn, path->path_id, pns, loss_time, now, interval);

        /* Time threshold loss detection. */
        xqc_timer_set(&send_ctl->path_timer_manager, XQC_TIMER_LOSS_DETECTION, now, interval);
        return;
    }

    /* if at anti-amplification limit, nothing would be sent, unset the loss detection timer */
    if (xqc_send_ctl_check_anti_amplification(send_ctl, 0)) {
        xqc_log(conn->log, XQC_LOG_DEBUG, "|amplification limit|stop timer|conn:%p|path:%ui|", conn, path->path_id);
        xqc_timer_unset(&send_ctl->path_timer_manager, XQC_TIMER_LOSS_DETECTION);
        return;
    }

    /* Don't arm timer if there are no ack-eliciting packets in flight. */
    if (0 == send_ctl->ctl_bytes_ack_eliciting_inflight[XQC_PNS_INIT]
        && 0 == send_ctl->ctl_bytes_ack_eliciting_inflight[XQC_PNS_HSK]
        && 0 == send_ctl->ctl_bytes_ack_eliciting_inflight[XQC_PNS_APP_DATA]
        && xqc_conn_peer_complete_address_validation(conn))
    {
        xqc_log(conn->log, XQC_LOG_DEBUG, "|unset|no ack-eliciting pkts in flight|conn:%p|path:%ui|", conn, path->path_id);
        xqc_timer_unset(&send_ctl->path_timer_manager, XQC_TIMER_LOSS_DETECTION);
        return;
    }

    /* get PTO timeout and update loss detection timer */
    xqc_usec_t timeout = xqc_send_ctl_get_pto_time_and_space(send_ctl, now, &pns);
    interval = (timeout > now) ? (timeout - now) : 0;
    xqc_timer_set(&send_ctl->path_timer_manager, XQC_TIMER_LOSS_DETECTION, now, interval);

    xqc_log(conn->log, XQC_LOG_DEBUG, "|xqc_timer_set|update|PTO|XQC_TIMER_LOSS_DETECTION"
            "|conn:%p|path:%ui|pns:%d|expire:%ui|now:%ui|interval:%ui|pto_count:%ud|srtt:%ui",
            conn, path->path_id, pns, timeout, now, interval, send_ctl->ctl_pto_count, send_ctl->ctl_srtt);

}


/**
 * GetLossTimeAndSpace
 */
xqc_usec_t
xqc_send_ctl_get_earliest_loss_time(xqc_send_ctl_t *send_ctl, xqc_pkt_num_space_t *pns_ret)
{
    xqc_usec_t time = send_ctl->ctl_loss_time[XQC_PNS_INIT];
    *pns_ret = XQC_PNS_INIT;
    for (xqc_pkt_num_space_t pns = XQC_PNS_HSK; pns <= XQC_PNS_APP_DATA; ++pns) {
        if (send_ctl->ctl_loss_time[pns] != 0
            && (time == 0 || send_ctl->ctl_loss_time[pns] < time))
        {
            time = send_ctl->ctl_loss_time[pns];
            *pns_ret = pns;
        }
    }
    return time;
}


xqc_usec_t
xqc_send_ctl_get_srtt(xqc_send_ctl_t *send_ctl)
{
    return send_ctl->ctl_srtt;
}

float
xqc_send_ctl_get_retrans_rate(xqc_send_ctl_t *send_ctl)
{
    if (send_ctl->ctl_send_count <= 0) {
        return 0.0f;

    } else {
        return (float)(send_ctl->ctl_lost_count + send_ctl->ctl_tlp_count) / send_ctl->ctl_send_count;
    }
}

float
xqc_send_ctl_get_spurious_loss_rate(xqc_send_ctl_t *send_ctl)
{
    if (send_ctl->ctl_send_count <= 0) {
        return 0.0f;

    } else {
        return (float)(send_ctl->ctl_spurious_loss_count) / send_ctl->ctl_send_count;
    }
}


xqc_bool_t
xqc_send_ctl_check_anti_amplification(xqc_send_ctl_t *send_ctl, size_t send_bytes)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;
    xqc_path_ctx_t *path = send_ctl->ctl_path;

    xqc_bool_t limit = XQC_FALSE;
    xqc_bool_t check = XQC_FALSE;

    if (conn->conn_type == XQC_CONN_TYPE_SERVER && send_ctl->ctl_bytes_send > 0) {
        if (xqc_path_is_initial_path(path)) {
            /* initial path => Before Address Validation */
            if (!(conn->conn_flag & XQC_CONN_FLAG_ADDR_VALIDATED)) {
                check = XQC_TRUE;
            }

        } else {
            /* multipath => Before Path Active */
            if (path->path_state < XQC_PATH_STATE_ACTIVE) {
                check = XQC_TRUE;
            }
        }
    }

    /* anti-amplifier attack limit */
    if (check) {
        limit = (send_ctl->ctl_bytes_send + send_bytes
                >= conn->conn_settings.anti_amplification_limit * send_ctl->ctl_bytes_recv);
    }

    return limit;
}


void
xqc_send_ctl_rearm_ld_timer(xqc_send_ctl_t *send_ctl)
{
    /* make sure the loss detection timer is armed */
    if (!xqc_timer_is_set(&send_ctl->path_timer_manager, XQC_TIMER_LOSS_DETECTION)) {
        xqc_send_ctl_set_loss_detection_timer(send_ctl);
    }
}


xqc_bool_t
xqc_send_ctl_ack_received_in_pns(xqc_send_ctl_t *send_ctl, xqc_pkt_num_space_t pns)
{
    return send_ctl->ctl_largest_acked_sent_time[pns] > 0;
}

xqc_packet_number_t
xqc_send_ctl_get_lost_sent_pn(xqc_send_ctl_t *send_ctl, xqc_pkt_num_space_t pns)
{
    xqc_packet_number_t largest_acked = send_ctl->ctl_largest_acked[pns];
    xqc_packet_number_t threshold = send_ctl->ctl_reordering_packet_threshold;
    xqc_packet_number_t lost_pn = XQC_MAX_UINT64_VALUE;     /* pkt num从0开始 */

    /* Multiple pns & Single path */
    if (largest_acked >= threshold) {
        lost_pn = largest_acked - threshold;
    }

    xqc_log(send_ctl->ctl_conn->log, XQC_LOG_DEBUG, 
            "|largest_acked:%ui|lost_pn:%ui|thresh:%ui|",
            largest_acked, lost_pn, threshold);

    return lost_pn;
}

xqc_packet_number_t
xqc_send_ctl_get_pkt_num_gap(xqc_send_ctl_t *send_ctl, xqc_pkt_num_space_t pns, xqc_packet_number_t front, xqc_packet_number_t back)
{
    return back - front;
}

uint64_t 
xqc_send_ctl_get_est_bw(xqc_send_ctl_t *send_ctl)
{
    if (send_ctl->ctl_cong && send_ctl->ctl_cong_callback) {
        if (send_ctl->ctl_cong_callback->xqc_cong_ctl_get_bandwidth_estimate) {
            return send_ctl->ctl_cong_callback->xqc_cong_ctl_get_bandwidth_estimate(send_ctl->ctl_cong);

        } else if (send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd) {
            uint64_t cwnd = send_ctl->ctl_cong_callback->xqc_cong_ctl_get_cwnd(send_ctl->ctl_cong);
            xqc_usec_t srtt = send_ctl->ctl_srtt ? send_ctl->ctl_srtt : send_ctl->ctl_conn->conn_settings.initial_rtt;
            return (cwnd * 1000000) / srtt;
        }
    }
    
    return 0;
}

uint64_t
xqc_send_ctl_get_pacing_rate(xqc_send_ctl_t *send_ctl) {
    return xqc_pacing_rate_calc(&send_ctl->ctl_pacing);
}


void 
xqc_send_ctl_set_next_pn_for_packet(xqc_connection_t *conn, xqc_pn_ctl_t *pn_ctl,  
    xqc_packet_out_t *packet_out, xqc_usec_t current_time)
{
    if (conn->conn_settings.disable_pn_skipping) {
        packet_out->po_pkt.pkt_num = pn_ctl->ctl_packet_number[packet_out->po_pkt.pkt_pns]++;

    } else {
        packet_out->po_pkt.pkt_num = pn_ctl->ctl_packet_number[packet_out->po_pkt.pkt_pns];
        if (packet_out->po_pkt.pkt_num > 0 
            && packet_out->po_pkt.pkt_pns == XQC_PNS_APP_DATA) 
        {
            /* randomly skip some packet numbers to avoid optimistic ack attacks */
            if (current_time > pn_ctl->ctl_next_skip_chance) {
                /* we have 20% chance to skip some packet numbers */
                /* we must skip some packet numbers if pn has been increased up to 2^10 since the last skip */
                if (current_time % 10 < 2
                    || packet_out->po_pkt.pkt_num > (pn_ctl->ctl_skipped_pn_high + 1024)) 
                {
                    /* the number of skipped packet numbers is also random */
                    pn_ctl->ctl_skipped_pn_low = packet_out->po_pkt.pkt_num;
                    pn_ctl->ctl_skipped_pn_high = pn_ctl->ctl_skipped_pn_low + current_time % 7;
                    packet_out->po_pkt.pkt_num = pn_ctl->ctl_skipped_pn_high + 1;
                    /* we should keep this range for 3xPTO to detect malicious ACKs */
                    pn_ctl->ctl_next_skip_chance = current_time + 3 * xqc_conn_get_max_pto(conn);
                    xqc_log(conn->log, XQC_LOG_DEBUG, "|optimistic ack detection|skipped_range:%ui-%ui|next_skip_chance:%ui|current_time:%ui|", pn_ctl->ctl_skipped_pn_low, pn_ctl->ctl_skipped_pn_high, pn_ctl->ctl_next_skip_chance, current_time);
                }
            }
        }
        pn_ctl->ctl_packet_number[packet_out->po_pkt.pkt_pns] = packet_out->po_pkt.pkt_num + 1;
    }
}
