/* DaMPS for reliable streams. Independent implementation of Chen et al.,
 * On Deadline-Aware and Cost-Aware Multipath Packet Scheduling in Mobile
 * Applications, Sec. III, V. See also https://github.com/MLCL-SYSU/DaMPS-and-CaDaMPS
 */
#ifndef XQC_DAMPS_MODEL_H
#define XQC_DAMPS_MODEL_H

#include <stdint.h>
#include <math.h>

#define DAMPS_BATCH 6
#define DAMPS_CANDIDATES (2 * DAMPS_BATCH)
#define DAMPS_ARMS 4
#define DAMPS_HISTORY 5

typedef struct {
    uint32_t total, met;
} damps_sample_t;

typedef struct {
    damps_sample_t history[DAMPS_HISTORY];
    unsigned next;
    uint64_t pulls;
    double reward;
} damps_arm_t;

typedef struct {
    damps_arm_t arm[DAMPS_ARMS];
    uint64_t rounds;
} damps_model_t;

/* Deterministic packet trace, independent of scheduler calls and retries. */
static inline uint64_t
damps_random_delay_us(uint64_t uid)
{
    uint32_t x = (uint32_t)uid + 0x9e3779b9u;
    x = (x ^ (x >> 16)) * 0x7feb352du;
    x = (x ^ (x >> 15)) * 0x846ca68bu;
    return 20000u + (x ^ (x >> 16)) % 30001u;
}

static inline void
damps_observe(damps_arm_t *arm, damps_sample_t sample)
{
    if (sample.total) {
        arm->history[arm->next] = sample;
        arm->next = (arm->next + 1) % DAMPS_HISTORY;
    }
}

static inline unsigned
damps_ucb(const damps_model_t *model)
{
    if (model->rounds < DAMPS_ARMS) {
        return (unsigned) model->rounds;
    }
    double exploration = 2.0 * log((double) model->rounds);
    double best = -1;
    unsigned chosen = 0;
    for (unsigned i = 0; i < DAMPS_ARMS; ++i) {
        const damps_arm_t *arm = &model->arm[i];
        double score = arm->reward / arm->pulls + sqrt(exploration / arm->pulls);
        if (score > best) {
            best = score;
            chosen = i;
        }
    }
    return chosen;
}

/* Use the most recent ACK frames associated with this path and arm.
 * An arm with no feedback yet does not earn a synthetic success. */
static inline void
damps_update(damps_model_t *model, unsigned chosen, double unscheduled)
{
    damps_arm_t *arm = &model->arm[chosen];
    uint64_t total = 0, met = 0;
    for (unsigned i = 0; i < DAMPS_HISTORY; ++i) {
        total += arm->history[i].total;
        met += arm->history[i].met;
    }
    for (unsigned i = 0; i < DAMPS_ARMS; ++i) {
        model->arm[i].reward *= 0.998;
    }
    if (total) {
        double reward = (double) met / total - unscheduled;
        if (reward > 0) {
            arm->reward += reward;
        }
    }
    ++arm->pulls;
    ++model->rounds;
}

static inline uint64_t
damps_delay(uint64_t srtt, uint64_t min_rtt, unsigned arm)
{
    /* Unknown min RTT: start with half of the initial RTT. */
    uint64_t reverse = (min_rtt && min_rtt < srtt ? min_rtt : srtt) / 2;
    return (srtt - reverse) * (9 + arm) / 10;
}

typedef struct {
    uint64_t delay;
    unsigned slots;
} damps_path_t;

/* For equal-size slots, paths feasible for an earlier deadline are a
 * subset of those feasible for a later deadline. Earliest deadline first
 * with any feasible slot maximizes the number of on-time packets (swap
 * the chosen slot with a later assignment). Prefer the largest remaining
 * window on ties. Preserve original stream order in the returned plan. */
static inline unsigned
damps_solve(const uint64_t *remaining, unsigned count, damps_path_t *paths,
    unsigned npaths, int *plan)
{
    unsigned order[DAMPS_BATCH], unscheduled = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned j = i;
        while (j && remaining[order[j - 1]] > remaining[i]) {
            order[j] = order[j - 1];
            --j;
        }
        order[j] = i;
    }
    for (unsigned k = 0; k < count; ++k) {
        unsigned i = order[k];
        int best = -1;
        for (unsigned j = 0; j < npaths; ++j) {
            if (!paths[j].slots || !remaining[i] || paths[j].delay > remaining[i]) {
                continue;
            }
            if (best < 0 || paths[j].slots > paths[best].slots
                || (paths[j].slots == paths[best].slots && paths[j].delay < paths[best].delay))
            {
                best = (int) j;
            }
        }
        plan[i] = best;
        if (best < 0) {
            ++unscheduled;
        } else {
            --paths[best].slots;
        }
    }
    return unscheduled;
}

/* Unit-slot CaDaMPS. Every path accepts a suffix of the packets sorted by
 * deadline. Process slots in ascending price, assigning the earliest feasible
 * packet. Any later assignment can be exchanged with this one without losing
 * feasibility. This gives minimum cost for each attainable cardinality, so we
 * can enforce the budget on integer assignments directly, without fractional LP rounding. */
static inline unsigned
cadamps_solve(const uint64_t *remaining, unsigned count, damps_path_t *paths,
    unsigned npaths, const double *price, double budget, int *plan)
{
    for (unsigned i = 0; i < count; ++i) {
        plan[i] = -1;
    }
    unsigned misses = count;
    double spent = 0;
    while (misses) {
        int j = -1;
        for (unsigned k = 0; k < npaths; ++k) {
            if (paths[k].slots && (j < 0 || price[k] < price[j]
                || (price[k] == price[j] && paths[k].delay < paths[j].delay))) {
                j = (int) k;
            }
        }
        if (j < 0 || spent + price[j] > budget * (1.0 + 1e-12)) {
            break;
        }
        int best = -1;
        for (unsigned i = 0; i < count; ++i) {
            if (plan[i] < 0 && remaining[i] && remaining[i] >= paths[j].delay
                && (best < 0 || remaining[i] < remaining[best])) {
                best = (int) i;
            }
        }
        if (best < 0) {
            paths[j].slots = 0;
            continue;
        }
        plan[best] = j;
        spent += price[j];
        --paths[j].slots;
        --misses;
    }
    return misses;
}

#endif
