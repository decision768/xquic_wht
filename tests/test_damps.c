/* cc -std=c11 -I. tests/test_damps.c -lm -o test_damps */
#include "src/transport/scheduler/xqc_damps_model.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>

static unsigned
optimal(const uint64_t *deadlines, unsigned count, unsigned fast, unsigned slow)
{
    if (!count) return 0;
    uint64_t d = deadlines[--count];
    unsigned best = optimal(deadlines, count, fast, slow);
    if (d >= 10 && fast) {
        unsigned n = 1 + optimal(deadlines, count, fast - 1, slow);
        if (n > best) best = n;
    }
    if (d >= 30 && slow) {
        unsigned n = 1 + optimal(deadlines, count, fast, slow - 1);
        if (n > best) best = n;
    }
    return best;
}

/* Reference search allows either path or no assignment for every packet. */
static unsigned
cost_optimal(const uint64_t *d, unsigned n, unsigned f, unsigned s,
    unsigned pf, unsigned ps, unsigned budget, unsigned *cost)
{
    if (!n) {
        *cost = 0;
        return 0;
    }
    uint64_t limit = d[--n];
    unsigned best = cost_optimal(d, n, f, s, pf, ps, budget, cost);
    for (unsigned j = 0; j < 2; ++j) {
        unsigned price = j ? ps : pf;
        if (limit < (j ? 30u : 10u) || !(j ? s : f) || price > budget) continue;
        unsigned other;
        unsigned sent = 1 + cost_optimal(d, n, f - !j, s - j, pf, ps, budget - price, &other);
        if (sent > best || (sent == best && other + price < *cost)) {
            best = sent;
            *cost = other + price;
        }
    }
    return best;
}

static void
test_cadamps(void)
{
    uint64_t deadlines[DAMPS_BATCH], values[] = {0, 10, 30};
    const double prices[][2] = {{1, 3}, {3, 1}, {2, 2}, {0, 2}};
    unsigned checked = 0;
    for (unsigned mask = 0; mask < 729; ++mask) {
        unsigned code = mask;
        for (unsigned i = 0; i < DAMPS_BATCH; ++i) {
            deadlines[i] = values[code % 3];
            code /= 3;
        }
        for (unsigned f = 0; f <= 3; ++f) {
            for (unsigned s = 0; s <= 3; ++s) {
                for (unsigned k = 0; k < 4; ++k) {
                    for (unsigned budget = 1; budget <= 10; budget += 3) {
                        const double *p = prices[k];
                        int plan[DAMPS_BATCH];
                        damps_path_t paths[] = {{10, f}, {30, s}};
                        unsigned misses = cadamps_solve(deadlines, DAMPS_BATCH, paths, 2, p, budget, plan);
                        unsigned best_cost;
                        unsigned best = cost_optimal(deadlines, DAMPS_BATCH, f, s,
                            (unsigned)p[0], (unsigned)p[1], budget, &best_cost);
                        unsigned used[] = {0, 0};
                        double total = 0;
                        for (unsigned i = 0; i < DAMPS_BATCH; ++i) {
                            if (plan[i] == -1) continue;
                            assert(plan[i] == 0 || plan[i] == 1);
                            assert(deadlines[i] >= paths[plan[i]].delay);
                            ++used[plan[i]];
                            total += p[plan[i]];
                        }
                        assert(best == DAMPS_BATCH - misses && used[0] + used[1] == best);
                        assert(used[0] <= f && used[1] <= s && total == best_cost && total <= budget);
                        ++checked;
                    }
                }
            }
        }
    }
    printf("CaDaMPS OK: %u exhaustive cost/budget cases\n", checked);
}

int
main(void)
{
    test_cadamps();
    uint64_t values[] = {0, 9, 10, 30}, deadlines[DAMPS_BATCH];
    int plan[DAMPS_BATCH];
    unsigned checked = 0;
    for (unsigned count = 1; count <= DAMPS_BATCH; ++count) {
        for (unsigned mask = 0; mask < (1u << (2 * count)); ++mask) {
            for (unsigned i = 0; i < count; ++i) {
                deadlines[i] = values[(mask >> (2*i)) & 3u];
            }
            for (unsigned f = 0; f <= 3; ++f) {
                for (unsigned s = 0; s <= 3; ++s) {
                    damps_path_t paths[] = {{10, f}, {30, s}};
                    unsigned misses = damps_solve(deadlines, count, paths, 2, plan);
                    assert(count - misses == optimal(deadlines, count, f, s));
                    unsigned used[] = {0, 0};
                    for (unsigned i = 0; i < count; ++i) {
                        if (plan[i] == -1) continue;
                        assert(plan[i] == 0 || plan[i] == 1);
                        assert(paths[plan[i]].delay <= deadlines[i]);
                        ++used[plan[i]];
                    }
                    assert(used[0] <= f && used[1] <= s);
                    assert(used[0] + used[1] + misses == count);
                    ++checked;
                }
            }
        }
    }
    assert(damps_delay(40000, 20000, 0) == 27000);
    assert(damps_delay(40000, UINT32_MAX, 1) == 20000);
    assert(damps_delay(40000, 20000, 3) == 36000);

    damps_model_t m = {0}, independent = {0};
    damps_arm_t *arm = &m.arm[2];
    damps_observe(arm, (damps_sample_t){100, 0});
    for (unsigned i = 0; i < DAMPS_HISTORY; ++i) {
        damps_observe(arm, (damps_sample_t){4, 3});
    }
    for (unsigned i = 0; i < DAMPS_ARMS; ++i) {
        assert(damps_ucb(&m) == i);
        damps_update(&m, i, 0.25);
    }
    assert(fabs(arm->reward - 0.5 * 0.998) < 1e-9);
    assert(damps_ucb(&m) == 2 && damps_ucb(&independent) == 0);
    damps_update(&m, 2, 1.0);
    assert(fabs(arm->reward - 0.5 * 0.998 * 0.998) < 1e-9);
    printf("DaMPS OK: %u exhaustive cases, UCB, delay and ACK history\n", checked);
    return 0;
}
