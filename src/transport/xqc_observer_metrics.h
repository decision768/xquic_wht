#ifndef XQC_OBSERVER_METRICS_H
#define XQC_OBSERVER_METRICS_H
#include <stdint.h>
typedef struct {
    uint64_t rtt_samples, rate_samples, app_samples, non_app_samples;
    uint64_t last_rtt_us, last_rate_us;
} xqc_observer_feedback_t;
#endif
