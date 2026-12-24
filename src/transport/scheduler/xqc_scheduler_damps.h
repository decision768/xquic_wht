#ifndef XQC_SCHEDULER_DAMPS_H
#define XQC_SCHEDULER_DAMPS_H

#include <xquic/xquic.h>
#include "src/transport/xqc_packet_out.h"
#include "src/transport/scheduler/xqc_damps_model.h"

extern const xqc_scheduler_callback_t xqc_damps_scheduler_cb;
extern const xqc_scheduler_callback_t xqc_cadamps_scheduler_cb;
int xqc_cadamps_bind(xqc_connection_t *conn, unsigned slot, uint64_t path_id,
    const double price[2], double budget);

typedef struct {
    damps_sample_t arm[DAMPS_ARMS];
} xqc_damps_ack_t;

void xqc_damps_tag(xqc_packet_out_t *po, uint64_t deadline, unsigned flags, uint32_t fallback_ms);
unsigned xqc_damps_edf_prepare(xqc_connection_t *conn, xqc_list_head_t **cursor);
void xqc_damps_on_ack(void *scheduler, uint64_t path_id, const xqc_damps_ack_t *ack);

#endif
