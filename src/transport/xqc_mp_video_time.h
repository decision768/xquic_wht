#ifndef XQC_MP_VIDEO_TIME_H
#define XQC_MP_VIDEO_TIME_H

#include <stdint.h>
#include <stddef.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/timex.h>
#endif

/* Experimental v1, scoped by the authenticated MP_ACK path and PN space.
 * No record is carried over to a new path context. */
#define XQC_MP_TIME_MAX 8
typedef struct {
    uint64_t pn[XQC_MP_TIME_MAX], us[XQC_MP_TIME_MAX];
    uint32_t error;
    unsigned count;
} xqc_mp_times_t;

typedef struct {
    uint64_t checked;
    uint32_t bound;
} xqc_mp_clock_t;

static inline uint32_t
xqc_mp_clock_error(xqc_mp_clock_t *clock, uint64_t now)
{
    if (clock->checked && now >= clock->checked && now - clock->checked < 250000)
        return clock->bound;
    clock->checked = now;
    clock->bound = UINT32_MAX;
#if defined(__linux__) && !defined(__ANDROID__)
    struct timex tx = {0};
    int state = adjtimex(&tx);
    if (state >= 0 && state != TIME_ERROR && !(tx.status & STA_UNSYNC)
        && tx.maxerror >= 0 && tx.maxerror < 1000000) {
        clock->bound = (uint32_t)tx.maxerror + 250;
    }
#endif
    return clock->bound;
}

static inline void
xqc_mp_note(xqc_mp_times_t *t, uint64_t pn, uint64_t us)
{
    unsigned i = t->count < XQC_MP_TIME_MAX ? t->count++ : XQC_MP_TIME_MAX - 1;
    for (; i; --i) {
        t->pn[i] = t->pn[i-1];
        t->us[i] = t->us[i-1];
    }
    t->pn[0] = pn;
    t->us[0] = us;
}

/* Network byte order. Encode deltas relative to largest ACK and newest
 * receive time. If space runs out the normal ACK always takes priority. */
static inline size_t
xqc_mp_encode(uint8_t *out, size_t space, const xqc_mp_times_t *t,
    uint64_t largest, uint32_t error)
{
    if (!t->count || space < 16) return 0;
    unsigned n = 0;
    for (unsigned i = 0; i < t->count && 16 + n * 3 <= space; ++i) {
        if (t->pn[i] > largest || largest - t->pn[i] > 255 ||
            t->us[i] > t->us[0] || t->us[0] - t->us[i] > 65535) continue;
        uint64_t d = t->us[0] - t->us[i];
        out[13 + n*3] = (uint8_t)(largest - t->pn[i]);
        out[14 + n*3] = (uint8_t)(d >> 8);
        out[15 + n*3] = (uint8_t)d;
        ++n;
    }
    if (!n) return 0;
    out[0] = (uint8_t)n;
    for (unsigned i = 0; i < 8; ++i) out[8-i] = (uint8_t)(t->us[0] >> (8*i));
    for (unsigned i = 0; i < 4; ++i) out[12-i] = (uint8_t)(error >> (8*i));
    return 13 + 3*n;
}

static inline size_t
xqc_mp_decode(const uint8_t *in, size_t len, uint64_t largest, xqc_mp_times_t *t)
{
    t->count = 0;
    if (!len || !in[0] || in[0] > XQC_MP_TIME_MAX || len < 13u + in[0]*3u) return 0;
    uint64_t base = 0;
    for (unsigned i = 1; i <= 8; ++i) base = (base << 8) | in[i];
    t->error = 0;
    for (unsigned i = 9; i <= 12; ++i) t->error = (t->error << 8) | in[i];
    for (unsigned i = 0; i < in[0]; ++i) {
        const uint8_t *p = in + 13 + 3*i;
        unsigned delta = (unsigned)p[1]*256 + p[2];
        if (largest < p[0] || base < delta) return 0;
        t->pn[i] = largest - p[0];
        t->us[i] = base - delta;
        for (unsigned j = 0; j < i; ++j) if (t->pn[i] == t->pn[j]) return 0;
    }
    t->count = in[0];
    return 13 + 3*t->count;
}

/* 1 usable, -1 ambiguous, 0 absent or clock/causality check failed. */
static inline int
xqc_mp_classify(const xqc_mp_times_t *t, uint64_t pn, uint64_t sent,
    uint64_t ack, uint64_t deadline, uint32_t local, uint32_t limit, int *met)
{
    uint64_t e = (uint64_t)local + t->error;
    if (!limit || e > limit) return 0;
    for (unsigned i = 0; i < t->count; ++i) {
        if (t->pn[i] != pn) continue;
        uint64_t rx = t->us[i];
        if ((rx < sent && sent-rx > e) || (rx > ack && rx-ack > e)) return 0;
        if ((rx < deadline ? deadline-rx : rx-deadline) <= e) return -1;
        *met = rx <= deadline;
        return 1;
    }
    return 0;
}
#endif
