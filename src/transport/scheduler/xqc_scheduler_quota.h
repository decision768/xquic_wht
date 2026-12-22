#ifndef XQC_SCHEDULER_QUOTA_H
#define XQC_SCHEDULER_QUOTA_H

#include <xquic/xqc_adaptive_arrival.h>
#include "src/common/xqc_list.h"

XQC_EXPORT_PUBLIC_API uint32_t xqc_quota_configured_us(void);
XQC_EXPORT_PUBLIC_API int xqc_quota_attach_sink(xqc_engine_t *, const xqc_cid_t *,
    xqc_arrival_sink_pt, void *);
XQC_EXPORT_PUBLIC_API int xqc_quota_register_get(xqc_engine_t *, const xqc_cid_t *, uint64_t,
    const char *, uint32_t, uint64_t, uint64_t);

int xqc_quota_active(const xqc_connection_t *);
void xqc_quota_conn_close(xqc_connection_t *);
void xqc_quota_frame_written(xqc_stream_t *, xqc_packet_out_t *, size_t);
void xqc_quota_packet_done(xqc_connection_t *, const xqc_packet_out_t *, xqc_usec_t);
void xqc_quota_path_reset(xqc_connection_t *, uint64_t);
void xqc_quota_scan(xqc_connection_t *, xqc_list_head_t *, xqc_usec_t);
xqc_usec_t xqc_quota_wakeup(xqc_connection_t *, xqc_usec_t);
void xqc_quota_socket_result(xqc_connection_t *, xqc_path_ctx_t *, int64_t, uint64_t);

void xqc_quota_observer_task_end(xqc_connection_t *);
int xqc_quota_observer_json(xqc_connection_t *, char *, size_t);
int xqc_quota_observer_path_json(xqc_connection_t *, uint64_t, char *, size_t);

#endif
