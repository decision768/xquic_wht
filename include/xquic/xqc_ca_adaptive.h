#ifndef XQC_CA_ADAPTIVE_API_H
#define XQC_CA_ADAPTIVE_API_H

#include <xquic/xquic.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One fixed reference per logical GET. Prices are relative units per MiB. */
typedef struct {
    uint64_t baseline_us;
    uint32_t slack_pct, alpha_pct;
    uint32_t cheap_price, expensive_price;
} xqc_ca_config_t;

#define XQC_CA_DEFAULT_CONFIG {17516950, 5, 50, 1, 3}
#define XQC_CA_REPORT_US 100000u

static inline int
xqc_ca_config_valid(const xqc_ca_config_t *c)
{
    return c && c->baseline_us && c->baseline_us <= UINT64_MAX / 200
        && c->slack_pct <= 100 && c->alpha_pct <= 100
        && c->cheap_price && c->expensive_price > c->cheap_price;
}

/* Only the first response of a GET advertises this private mini protocol. */
XQC_EXPORT_PUBLIC_API int xqc_ca_begin_get(xqc_connection_t *conn,
    uint64_t first_stream, uint64_t size, const xqc_ca_config_t *config);
XQC_EXPORT_PUBLIC_API int xqc_ca_report_get(xqc_connection_t *conn,
    uint64_t first_stream, uint64_t elapsed_us, uint64_t received,
    uint64_t cheap_id, uint64_t expensive_id);

#ifdef __cplusplus
}
#endif
#endif
