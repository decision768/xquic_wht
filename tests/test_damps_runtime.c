/* Link with xqc_scheduler_damps.c. Clock and path availability are controlled. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include "src/transport/scheduler/xqc_scheduler_damps.h"
#include "src/transport/scheduler/xqc_scheduler_common.h"
#include "src/transport/xqc_conn.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/common/xqc_time.h"

static uint64_t now = 1000000;
static uint64_t mock_clock(void) { return now; }
xqc_timestamp_pt xqc_monotonic_timestamp = mock_clock;

xqc_usec_t
xqc_send_ctl_get_srtt(xqc_send_ctl_t *ctl)
{
    return ctl->ctl_srtt;
}

xqc_bool_t
xqc_scheduler_path_eligible(const xqc_path_ctx_t *path, const xqc_packet_out_t *po,
    int reinject)
{
    return path->path_state == XQC_PATH_STATE_ACTIVE
        && !(reinject && path->path_id == po->po_path_id);
}

xqc_bool_t
xqc_scheduler_evaluate_path(xqc_path_ctx_t *path, xqc_packet_out_t *po,
    int check, xqc_sched_path_eval_t *eval)
{
    eval->headroom = path->path_id == 42 ? 6000 : 1000;
    if (path->path_schedule_bytes >= eval->headroom) {
        eval->headroom = 0;
    } else {
        eval->headroom -= path->path_schedule_bytes;
    }
    return !check || po->po_used_size <= eval->headroom;
}

int
main(void)
{
    static xqc_connection_t conn;
    static xqc_send_queue_t queue;
    static xqc_path_ctx_t paths[2];
    static xqc_send_ctl_t ctl[2];
    static xqc_packet_out_t po[3];
    const xqc_scheduler_callback_t *cb = &xqc_damps_scheduler_cb;
    void *s = calloc(1, cb->xqc_scheduler_size());
    assert(s);
    xqc_scheduler_params_t *params = &conn.conn_settings.scheduler_params;
    cb->xqc_scheduler_init(s, NULL, params);
    assert(params->damps_deadline_ms == 50);
    conn.conn_send_queue = &queue;
    xqc_init_list_head(&queue.sndq_send_packets);
    xqc_init_list_head(&conn.conn_paths_list);
    for (unsigned i = 0; i < 2; ++i) {
        paths[i].path_id = i ? 42 : 0;
        paths[i].path_state = XQC_PATH_STATE_ACTIVE;
        paths[i].path_send_ctl = &ctl[i];
        ctl[i].ctl_minrtt = ctl[i].ctl_srtt = i ? 60000 : 20000;
        xqc_list_add_tail(&paths[i].path_list, &conn.conn_paths_list);
    }
    for (unsigned i = 0; i < 3; ++i) {
        po[i].po_arrival_uid = i + 1;
        po[i].po_damps_deadline = now + (i ? 50000 : 12000);
        po[i].po_frame_types = XQC_FRAME_BIT_STREAM;
        po[i].po_used_size = 1000;
        xqc_list_add_tail(&po[i].po_list, &queue.sndq_send_packets);
    }
    xqc_bool_t blocked = XQC_TRUE;
    assert(cb->xqc_scheduler_get_path(s, &conn, po, 1, 0, &blocked) == paths);
    assert(!blocked && po[0].po_damps_arm == 1);
    assert(cb->xqc_scheduler_get_path(s, &conn, po+1, 1, 0, &blocked) == paths+1);
    assert(po[1].po_damps_arm == 1);
    xqc_damps_ack_t ack = {0};
    ack.arm[0] = (damps_sample_t){3, 2};
    xqc_damps_on_ack(s, 42, &ack);
    /* A cached decision becomes stale when the slower link fills up. */
    paths[1].path_schedule_bytes = 6000;
    assert(cb->xqc_scheduler_get_path(s, &conn, po+2, 1, 0, &blocked) == paths);
    paths[0].path_schedule_bytes = 1000;
    assert(!cb->xqc_scheduler_get_path(s, &conn, po, 1, 0, &blocked) && blocked);
    paths[0].path_schedule_bytes = paths[1].path_schedule_bytes = 0;
    now += 100000;
    assert(cb->xqc_scheduler_get_path(s, &conn, po, 1, 0, &blocked) == paths);
    unsigned tag = po[0].po_damps_arm;
    assert(cb->xqc_scheduler_get_path(s, &conn, po, 1, 1, NULL) == paths+1);
    assert(po[0].po_damps_arm == tag);
    paths[1].path_state = XQC_PATH_STATE_CLOSED;
    assert(!cb->xqc_scheduler_get_path(s, &conn, po, 1, 1, &blocked) && !blocked);
    cb->xqc_scheduler_conn_close_diag(s, &conn);
    free(s);
    puts("DaMPS scheduler OK");
    cb = &xqc_cadamps_scheduler_cb;
    conn.scheduler_callback = cb;
    conn.scheduler = s = calloc(1, cb->xqc_scheduler_size());
    assert(s);
    cb->xqc_scheduler_init(s, NULL, params);
    const double prices[] = {3, 1};
    assert(!xqc_cadamps_bind(&conn, 0, 0, prices, 4));
    assert(xqc_cadamps_bind(&conn, 1, 0, prices, 4) != 0);
    assert(!xqc_cadamps_bind(&conn, 1, 42, prices, 4));
    paths[1].path_state = XQC_PATH_STATE_ACTIVE;
    for (unsigned i = 0; i < 3; ++i) {
        po[i].po_damps_deadline = now + 150000;
        po[i].po_damps_arm = 0;
    }
    /* The lower price wins despite the slower RTT. A blocked cheap path
     * gets one retry, then the previously deferred packet can make progress. */
    assert(cb->xqc_scheduler_get_path(s, &conn, po, 1, 0, &blocked) == paths+1);
    paths[1].path_schedule_bytes = 6000;
    assert(!cb->xqc_scheduler_get_path(s, &conn, po+1, 1, 0, &blocked));
    assert(!blocked && conn.cadamps_wakeup == now + 1000 && !po[1].po_damps_arm);
    now = conn.cadamps_wakeup;
    conn.cadamps_wakeup = 0;
    assert(cb->xqc_scheduler_get_path(s, &conn, po+1, 1, 0, &blocked) == paths);
    paths[1].path_schedule_bytes = 0;
    paths[1].path_id = 100;
    assert(!xqc_cadamps_bind(&conn, 1, 100, prices, 4));
    assert(cb->xqc_scheduler_get_path(s, &conn, po+2, 1, 0, &blocked) == paths+1);
    po[0].po_damps_deadline = now + 16000;
    assert(cb->xqc_scheduler_get_path(s, &conn, po, 1, 0, &blocked) == paths);
    assert(!conn.cadamps_wakeup);
    cb->xqc_scheduler_conn_close_diag(s, &conn);
    /* The inexpensive path can re-open on the retry. */
    cb->xqc_scheduler_init(s, NULL, params);
    assert(!xqc_cadamps_bind(&conn, 0, 0, prices, 4));
    assert(!xqc_cadamps_bind(&conn, 1, 100, prices, 4));
    paths[1].path_schedule_bytes = 6000;
    po[0].po_damps_deadline = now + 150000;
    assert(!cb->xqc_scheduler_get_path(s, &conn, po, 1, 0, &blocked));
    assert(conn.cadamps_wakeup == now + 1000);
    paths[1].path_schedule_bytes = 0;
    now += 500;
    conn.cadamps_wakeup = 0;
    assert(cb->xqc_scheduler_get_path(s, &conn, po, 1, 0, &blocked) == paths+1);
    po[0].po_damps_deadline = now + 16000;
    /* Urgent data cannot be discarded even when the price exceeds budget. */
    cb->xqc_scheduler_init(s, NULL, params);
    assert(!xqc_cadamps_bind(&conn, 0, 0, prices, 1));
    assert(!xqc_cadamps_bind(&conn, 1, 100, prices, 1));
    assert(cb->xqc_scheduler_get_path(s, &conn, po, 1, 0, &blocked) == paths);
    assert(!conn.cadamps_wakeup);
    cb->xqc_scheduler_conn_close_diag(s, &conn);
    free(s);
    puts("CaDaMPS scheduler OK");
    return 0;
}
