#ifndef XQC_SCHEDULER_CA_ADAPTIVE_H
#define XQC_SCHEDULER_CA_ADAPTIVE_H

#include <xquic/xqc_ca_adaptive.h>
#include "src/transport/xqc_timer.h"

typedef enum { CA_PERFORMANCE, CA_COST, CA_RECOVERY } xqc_ca_mode_t;
typedef enum { CA_PASS, CA_CHEAP, CA_EXPENSIVE, CA_WAIT } xqc_ca_action_t;

#define CA_HISTORY 10u

typedef struct {
    uint64_t id, samples, last_sample_us, delivered, wire, fresh, share_base;
    double rates[CA_HISTORY];
} xqc_ca_path_t;

/* Only a negotiated GET attaches these operations. Adaptive and adaptive-v2
 * can still run independently of the mini progress protocol. */
typedef struct xqc_ca_state_s xqc_ca_state_t;
struct xqc_ca_state_s {
    void (*unavailable)(xqc_ca_state_t *);
    xqc_ca_action_t (*pick)(xqc_ca_state_t *, xqc_connection_t *,
        xqc_path_ctx_t *, int, xqc_path_ctx_t *, int, xqc_packet_out_t *, uint64_t);
    int (*json)(xqc_connection_t *, xqc_ca_state_t *, char *, size_t);
    xqc_ca_config_t config;
    uint64_t stream, size, deadline, start_us, feedback_us, elapsed, received;
    uint64_t tick_us, report_used, refill_us, cost_since, wake_us;
    uint64_t entries, waits, cheap_picks, expensive_picks;
    xqc_ca_path_t path[2];
    xqc_gp_timer_id_t timer;
    xqc_ca_mode_t mode;
    const char *reason;
    unsigned history, next, streak, low_opportunity;
    double required, cheap_safe, expensive_capacity, cheap_share;
    double efficiency, target_wire, tokens;
};

xqc_ca_state_t *xqc_ca_state(xqc_connection_t *conn);
void xqc_ca_sent(xqc_ca_state_t *s, uint64_t id, uint64_t bytes, uint64_t now);
void xqc_ca_rate_sample(xqc_send_ctl_t *ctl, uint64_t now);
void xqc_ca_unavailable(xqc_ca_state_t *ca);
xqc_ca_action_t xqc_ca_pick(xqc_ca_state_t *ca, xqc_connection_t *conn,
    xqc_path_ctx_t *a, int can_a, xqc_path_ctx_t *b, int can_b,
    xqc_packet_out_t *packet, uint64_t now);
int xqc_ca_json(xqc_connection_t *conn, xqc_ca_state_t *ca, char *out, size_t cap);
#endif
