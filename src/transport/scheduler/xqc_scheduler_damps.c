/* DaMPS adaptation for reliable XQUIC STREAM data. See xqc_damps_model.h. */
#include "src/transport/scheduler/xqc_scheduler_damps.h"
#include "src/transport/scheduler/xqc_scheduler_common.h"
#include "src/transport/xqc_conn.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/common/xqc_time.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t id, last_seen;
    damps_model_t model;
} damps_link_t;

typedef struct {
    uint64_t uid, path_id;
    unsigned arm;
    int feasible;
    uint64_t delay;
} damps_choice_t;

typedef struct {
    uint64_t id;
    double price;
    int bound;
} cadamps_slot_t;

typedef struct {
    cadamps_slot_t slot[2];
    double budget, batch_spent, total_cost, excess;
    uint64_t deferred, retry_uid, next_defer, unmapped, over_budget;
} cadamps_cost_t;

typedef struct {
    cadamps_cost_t cost;
    damps_link_t links[XQC_MAX_PATHS_COUNT];
    damps_choice_t plan[DAMPS_BATCH];
    unsigned next, count;
    uint64_t batches, scheduled, fallback, acked, met;
} damps_scheduler_t;

int
xqc_cadamps_bind(xqc_connection_t *conn, unsigned slot, uint64_t path_id,
    const double price[2], double budget)
{
    if (!conn || !conn->scheduler || !conn->scheduler_callback
        || conn->scheduler_callback->xqc_scheduler_get_path != xqc_cadamps_scheduler_cb.xqc_scheduler_get_path
        || slot >= 2 || !price || !(price[0] >= 0 && price[0] <= 1000000
            && price[1] >= 0 && price[1] <= 1000000 && budget > 0 && budget <= 6000000)) {
        return -1;
    }
    damps_scheduler_t *s = conn->scheduler;
    cadamps_cost_t *c = &s->cost;
    if ((c->budget && c->budget != budget)
        || (c->slot[1 - slot].bound && c->slot[1 - slot].id == path_id)) {
        return -1;
    }
    c->slot[0].price = price[0];
    c->slot[1].price = price[1];
    c->slot[slot].id = path_id;
    c->slot[slot].bound = 1;
    c->budget = budget;
    s->count = 0;
    return 0;
}

static double
cadamps_price(const cadamps_cost_t *c, uint64_t id)
{
    for (unsigned i = 0; i < 2; ++i) {
        if (c->slot[i].bound && c->slot[i].id == id) {
            return c->slot[i].price;
        }
    }
    return -1;
}

static size_t
damps_size(void)
{
    return sizeof(damps_scheduler_t);
}

static void
damps_init(void *scheduler, xqc_log_t *log, xqc_scheduler_params_t *params)
{
    (void) log;
    /* The initializer receives the connection's own settings. */
    if (params && !params->damps_deadline_ms) {
        params->damps_deadline_ms = 50;
    }
    memset(scheduler, 0, sizeof(damps_scheduler_t));
}

/* Path IDs can grow beyond the maximum number of simultaneously live paths. */
static damps_link_t *
damps_link(damps_scheduler_t *s, uint64_t id, int create)
{
    damps_link_t *oldest = s->links;
    for (unsigned i = 0; i < XQC_MAX_PATHS_COUNT; ++i) {
        damps_link_t *link = &s->links[i];
        if (link->last_seen && link->id == id) {
            return link;
        }
        if (link->last_seen < oldest->last_seen) {
            oldest = link;
        }
    }
    if (!create) {
        return NULL;
    }
    memset(oldest, 0, sizeof(*oldest));
    oldest->id = id;
    return oldest;
}

void
xqc_damps_on_ack(void *scheduler, uint64_t path_id, const xqc_damps_ack_t *ack)
{
    damps_scheduler_t *s = scheduler;
    damps_link_t *link = damps_link(s, path_id, 0);
    if (link) {
        for (unsigned i = 0; i < DAMPS_ARMS; ++i) {
            damps_observe(&link->model.arm[i], ack->arm[i]);
            s->acked += ack->arm[i].total;
            s->met += ack->arm[i].met;
        }
    }
}

static int
damps_data(const xqc_packet_out_t *po)
{
    return po->po_damps_deadline && (po->po_frame_types & XQC_FRAME_BIT_STREAM)
        && !po->po_origin && !(po->po_flag & (XQC_POF_LOST | XQC_POF_TLP));
}

static void
damps_batch(damps_scheduler_t *s, xqc_connection_t *conn, xqc_packet_out_t *first,
    xqc_path_ctx_t **paths, const uint64_t *headroom, unsigned npaths, uint64_t now)
{
    uint64_t remaining[DAMPS_BATCH];
    damps_path_t candidates[XQC_MAX_PATHS_COUNT];
    damps_link_t *links[XQC_MAX_PATHS_COUNT];
    unsigned arms[XQC_MAX_PATHS_COUNT];
    int assignments[DAMPS_BATCH];
    double prices[XQC_MAX_PATHS_COUNT];
    xqc_list_head_t *head = &conn->conn_send_queue->sndq_send_packets;
    xqc_packet_out_t *po = first;
    unsigned count = 0;
    uint64_t slot = 1;
    /* Only look ahead from the normal queue head. Never walk a different
     * list, cross a control packet or hold packet pointers across callbacks. */
    do {
        s->plan[count].uid = po->po_arrival_uid;
        remaining[count++] = po->po_damps_deadline > now ? po->po_damps_deadline - now : 0;
        slot = xqc_max(slot, po->po_used_size);
        if (count == DAMPS_BATCH || head->next != &first->po_list || po->po_list.next == head) {
            break;
        }
        po = xqc_list_entry(po->po_list.next, xqc_packet_out_t, po_list);
    } while (!po->po_path_flag && damps_data(po));

    ++s->batches;
    unsigned fastest = 0;
    for (unsigned i = 0; i < npaths; ++i) {
        xqc_send_ctl_t *ctl = paths[i]->path_send_ctl;
        prices[i] = cadamps_price(&s->cost, paths[i]->path_id);
        links[i] = damps_link(s, paths[i]->path_id, 1);
        links[i]->last_seen = s->batches;
        arms[i] = damps_ucb(&links[i]->model);
        candidates[i].delay = damps_delay(xqc_send_ctl_get_srtt(ctl), ctl->ctl_minrtt, arms[i]);
        candidates[i].slots = (unsigned) xqc_min(headroom[i] / slot, UINT32_MAX);
        if (candidates[i].delay < candidates[fastest].delay) {
            fastest = i;
        }
    }
    s->cost.batch_spent = 0;
    unsigned misses = s->cost.budget
        ? cadamps_solve(remaining, count, candidates, npaths, prices, s->cost.budget, assignments)
        : damps_solve(remaining, count, candidates, npaths, assignments);
    for (unsigned i = 0; i < npaths; ++i) {
        damps_update(&links[i]->model, arms[i], (double) misses / count);
    }
    for (unsigned i = 0; i < count; ++i) {
        unsigned j = assignments[i] < 0 ? fastest : (unsigned) assignments[i];
        if (s->cost.budget && assignments[i] < 0) {
            /* Reliable bytes must eventually go out. Prefer the cheapest
             * on-time alternative before using the fastest late path. */
            for (unsigned k = 0; k < npaths; ++k) {
                if (candidates[k].delay <= remaining[i] && prices[k] < prices[j]) {
                    j = k;
                }
            }
        }
        s->plan[i].path_id = paths[j]->path_id;
        s->plan[i].arm = arms[j] + 1;
        s->plan[i].feasible = assignments[i] >= 0;
        s->plan[i].delay = candidates[j].delay;
    }
    s->next = 0;
    s->count = count;
}

/* Algorithm 4, adapted to the reliable FIFO. Consider cheaper active paths
 * even when their current congestion window is full. Bound head blocking to
 * one 1 ms retry per six decisions. ACKs may trigger an earlier retry. */
static int
cadamps_defer(damps_scheduler_t *s, xqc_connection_t *conn, xqc_packet_out_t *po,
    const damps_choice_t *choice, double price, uint64_t now)
{
    cadamps_cost_t *c = &s->cost;
    if (!po->po_arrival_uid || c->retry_uid == po->po_arrival_uid
        || s->scheduled < c->next_defer || po->po_damps_deadline <= now + 1000) {
        return 0;
    }
    uint64_t slack = po->po_damps_deadline - now - 1000;
    int wait = !choice->feasible && choice->delay <= slack / 3
        && c->batch_spent + price > c->budget * (1.0 + 1e-12);
    xqc_list_head_t *pos;
    xqc_list_for_each(pos, &conn->conn_paths_list) {
        xqc_path_ctx_t *p = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        double other = cadamps_price(c, p->path_id);
        if (other < 0 || other >= price || !xqc_scheduler_path_eligible(p, po, 0)) {
            continue;
        }
        damps_link_t *link = damps_link(s, p->path_id, 0);
        xqc_send_ctl_t *ctl = p->path_send_ctl;
        unsigned arm = link ? damps_ucb(&link->model) : 1;
        if (damps_delay(xqc_send_ctl_get_srtt(ctl), ctl->ctl_minrtt, arm) <= slack / 3) {
            wait = 1;
            break;
        }
    }
    if (wait) {
        c->retry_uid = po->po_arrival_uid;
        c->next_defer = s->scheduled + DAMPS_BATCH;
        ++c->deferred;
        conn->cadamps_wakeup = now + 1000;
        s->count = 0;
    }
    return wait;
}

static xqc_path_ctx_t *
damps_get_path(void *scheduler, xqc_connection_t *conn, xqc_packet_out_t *po,
    int check_cwnd, int reinject, xqc_bool_t *cc_blocked)
{
    damps_scheduler_t *s = scheduler;
    xqc_path_ctx_t *paths[XQC_MAX_PATHS_COUNT], *fast = NULL;
    uint64_t headroom[XQC_MAX_PATHS_COUNT];
    unsigned npaths = 0;
    xqc_list_head_t *pos;
    int eligible = 0;
    if (cc_blocked) {
        *cc_blocked = XQC_FALSE;
    }
    xqc_list_for_each(pos, &conn->conn_paths_list) {
        xqc_path_ctx_t *path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        xqc_sched_path_eval_t eval;
        if (!xqc_scheduler_path_eligible(path, po, reinject)) {
            continue;
        }
        eligible = 1;
        if (!xqc_scheduler_evaluate_path(path, po, check_cwnd, &eval)) {
            continue;
        }
        if (!fast || xqc_send_ctl_get_srtt(path->path_send_ctl)
            < xqc_send_ctl_get_srtt(fast->path_send_ctl))
        {
            fast = path;
        }
        if (s->cost.budget && cadamps_price(&s->cost, path->path_id) < 0) {
            continue;
        }
        if (npaths < XQC_MAX_PATHS_COUNT) {
            headroom[npaths] = eval.headroom;
            paths[npaths++] = path;
        }
    }
    /* Reinjection queries inspect an in-flight original. Leave its arm intact. */
    if (!fast) {
        if (cc_blocked && check_cwnd && eligible) {
            *cc_blocked = XQC_TRUE;
        }
        s->count = 0;
        return NULL;
    }
    if (reinject || !check_cwnd || !damps_data(po)) {
        return fast;
    }

    if (!npaths) {
        ++s->cost.unmapped;
        return fast;
    }
    uint64_t now = xqc_monotonic_timestamp();
    damps_choice_t *choice = NULL;
    xqc_path_ctx_t *selected = NULL;
    if (s->next < s->count && po->po_arrival_uid
        && s->plan[s->next].uid == po->po_arrival_uid)
    {
        /* Recheck the window, liveness and time budget for every packet. */
        choice = &s->plan[s->next];
        if (!choice->feasible || (po->po_damps_deadline > now
            && po->po_damps_deadline - now >= choice->delay))
        {
            for (unsigned i = 0; i < npaths; ++i) {
                if (paths[i]->path_id == choice->path_id) {
                    selected = paths[i];
                    break;
                }
            }
        }
    }
    if (!selected) {
        damps_batch(s, conn, po, paths, headroom, npaths, now);
        choice = &s->plan[0];
        for (unsigned i = 0; i < npaths; ++i) {
            if (paths[i]->path_id == choice->path_id) {
                selected = paths[i];
                break;
            }
        }
    }
    if (s->cost.budget) {
        cadamps_cost_t *c = &s->cost;
        double price = cadamps_price(c, selected->path_id);
        if (cadamps_defer(s, conn, po, choice, price, now)) {
            return NULL;
        }
        double available = c->batch_spent < c->budget ? c->budget - c->batch_spent : 0;
        if (price > available + c->budget * 1e-12) {
            ++c->over_budget;
            c->excess += price - available;
        }
        c->batch_spent += price;
        c->total_cost += price;
    }
    ++s->next;
    ++s->scheduled;
    s->fallback += !choice->feasible;
    po->po_damps_arm = choice->arm;
    return selected;
}

static void
damps_summary(void *scheduler, xqc_connection_t *conn)
{
    damps_scheduler_t *s = scheduler;
    if (!s) {
        return;
    }
    if (s->cost.budget) {
        const cadamps_cost_t *c = &s->cost;
        fprintf(stderr, "[cadamps] deadline_ms=%u batches=%" PRIu64 " scheduled=%" PRIu64
            " fallback=%" PRIu64 " sampled=%" PRIu64 " estimated_on_time=%" PRIu64
            " price0=%.17g price1=%.17g budget=%.17g deferred=%" PRIu64
            " over_budget=%" PRIu64 " slot_cost=%.17g excess=%.17g unmapped=%" PRIu64 "\n",
            conn->conn_settings.scheduler_params.damps_deadline_ms,
            s->batches, s->scheduled, s->fallback, s->acked, s->met,
            c->slot[0].price, c->slot[1].price, c->budget, c->deferred,
            c->over_budget, c->total_cost, c->excess, c->unmapped);
        return;
    }
    fprintf(stderr, "[damps] deadline_ms=%u batches=%" PRIu64 " scheduled=%" PRIu64
            " fallback=%" PRIu64 " sampled=%" PRIu64 " estimated_on_time=%" PRIu64 "\n",
            conn->conn_settings.scheduler_params.damps_deadline_ms,
            s->batches, s->scheduled, s->fallback, s->acked, s->met);
}

static xqc_path_ctx_t *
cadamps_get_path(void *scheduler, xqc_connection_t *conn, xqc_packet_out_t *po,
    int check_cwnd, int reinject, xqc_bool_t *cc_blocked)
{
    damps_scheduler_t *s = scheduler;
    if (!s->cost.budget && damps_data(po)) {
        ++s->cost.unmapped;
    }
    return damps_get_path(scheduler, conn, po, check_cwnd, reinject, cc_blocked);
}

const xqc_scheduler_callback_t xqc_cadamps_scheduler_cb = {
    .xqc_scheduler_size = damps_size,
    .xqc_scheduler_init = damps_init,
    .xqc_scheduler_get_path = cadamps_get_path,
    .xqc_scheduler_conn_close_diag = damps_summary,
};

const xqc_scheduler_callback_t xqc_damps_scheduler_cb = {
    .xqc_scheduler_size = damps_size,
    .xqc_scheduler_init = damps_init,
    .xqc_scheduler_get_path = damps_get_path,
    .xqc_scheduler_conn_close_diag = damps_summary,
};
