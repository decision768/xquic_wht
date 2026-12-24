/* cc -std=c11 -I. tests/test_damps.c -lm -o test_damps */
#include "src/transport/scheduler/xqc_damps_model.h"
#include "src/transport/scheduler/xqc_cadamps_lp.h"
#include "src/transport/xqc_mp_video_time.h"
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
                        damps_path_t fresh[] = {{10, f}, {30, s}};
                        double x[12], load[] = {0, 0};
                        assert(!cad_relax(deadlines, 6, fresh, 2, p, budget, x));
                        for (unsigned i = 0; i < 6; ++i) {
                            assert(x[2*i] + x[2*i+1] <= 1.000001);
                            for (unsigned j = 0; j < 2; ++j) {
                                if (deadlines[i] < fresh[j].delay) assert(!x[2*i+j]);
                                load[j] += x[2*i+j];
                            }
                        }
                        assert(load[0] <= f + 1e-6 && load[1] <= s + 1e-6);
                        assert(load[0]*p[0]+load[1]*p[1] <= budget + 1e-6);
                        assert(load[0]+load[1] >= best - 1e-6 && load[0]+load[1] < best + 1);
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
    double x[2], price[] = {3, 1};
    damps_path_t paths[] = {{10, 1}, {40, 1}};
    uint64_t d = 30, draws = 0;
    assert(!cad_relax(&d, 1, paths, 2, price, 2, x));
    assert(fabs(x[0] - 2.0/3) < 1e-9 && !x[1]);
    unsigned hits = 0;
    uint32_t seed = 42;
    for (unsigned i = 0; i < 30000; ++i) {
        int assignment;
        paths[0].slots = 1;
        hits += !cad_round(x, 1, paths, 2, &seed, &assignment, &draws);
        assert(assignment == 0 || assignment == -1);
    }
    assert(draws == 30000 && hits > 19600 && hits < 20400);
    printf("LP fractional rounding: %u/30000\n", hits);
    xqc_mp_times_t t = {0}, received = {0};
    uint8_t buf[40];
    for (unsigned i = 1; i <= 10; ++i) xqc_mp_note(&t, i, 1000000 + i*10);
    assert(t.count == 8 && !xqc_mp_encode(buf, 15, &t, 10, 25));
    size_t size = xqc_mp_encode(buf, sizeof(buf), &t, 10, 25);
    assert(size == 37);
    for (size_t i = 0; i < size; ++i) assert(!xqc_mp_decode(buf, i, 10, &received));
    assert(xqc_mp_decode(buf, size, 10, &received) == size);
    int met;
    assert(xqc_mp_classify(&received, 7, 999000, 1001000, 1000900, 10, 100, &met) == 1 && met);
    assert(xqc_mp_classify(&received, 7, 999000, 1001000, 1000000, 10, 100, &met) == 1 && !met);
    assert(xqc_mp_classify(&received, 7, 999000, 1001000, 1000080, 10, 100, &met) == -1);
    assert(!xqc_mp_classify(&received, 7, 999000, 1001000, 1000900, 80, 100, &met));
    assert(!xqc_mp_classify(&received, 7, 1000900, 1001000, 1000900, 10, 100, &met));
    assert(!xqc_mp_classify(&received, 2, 999000, 1001000, 1000900, 10, 100, &met));
    buf[16] = buf[13];
    assert(!xqc_mp_decode(buf, size, 10, &received));
    puts("MP timestamp codec and uncertainty OK");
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
