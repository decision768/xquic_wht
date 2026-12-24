#ifndef XQC_CADAMPS_LP_H
#define XQC_CADAMPS_LP_H

#include "src/transport/scheduler/xqc_damps_model.h"

/* Sec IV-A, dual path LP. At most twelve assignment variables, six
 * packet rows, two window rows and one budget row. Slack variables give
 * a feasible initial basis. Bland's rule resolves degenerate pivots. */
#define CAD_COLS (3 * DAMPS_BATCH + 3)
typedef struct {
    double a[DAMPS_BATCH + 4][CAD_COLS + 1];
    unsigned basic[DAMPS_BATCH + 3];
} cad_tableau_t;

static inline int
cad_relax(const uint64_t *remaining, unsigned n, const damps_path_t *paths,
    unsigned m, const double *cost, double budget, double *x)
{
    if (!n || n > DAMPS_BATCH || !m || m > 2 || budget < 0) return -1;
    cad_tableau_t t = {0};
    unsigned rows = n + m + 1, vars = n * m, rhs = rows + vars;
    for (unsigned r = 0; r < rows; ++r) {
        t.basic[r] = vars + r;
        t.a[r][vars + r] = 1;
        t.a[r][rhs] = r < n ? 1 : r < n + m ? paths[r - n].slots : budget;
    }
    for (unsigned k = 0; k < vars; ++k) {
        unsigned i = k / m, j = k % m;
        x[k] = 0;
        if (!remaining[i] || paths[j].delay > remaining[i] || !paths[j].slots) continue;
        t.a[i][k] = t.a[n+j][k] = 1;
        t.a[rows-1][k] = cost[j];
        t.a[rows][k] = -1;
    }
    for (unsigned iter = 0; iter < 128; ++iter) {
        unsigned enter = 0, leave = rows;
        while (enter < rhs && t.a[rows][enter] >= -1e-10) ++enter;
        if (enter == rhs) {
            for (unsigned r = 0; r < rows; ++r) {
                if (t.basic[r] < vars) x[t.basic[r]] = fmin(1, fmax(0, t.a[r][rhs]));
            }
            return 0;
        }
        double best = 0;
        for (unsigned r = 0; r < rows; ++r) {
            if (t.a[r][enter] <= 1e-12) continue;
            double q = t.a[r][rhs] / t.a[r][enter];
            if (leave == rows || q < best - 1e-10 ||
                (fabs(q - best) <= 1e-10 && t.basic[r] < t.basic[leave])) {
                best = q;
                leave = r;
            }
        }
        if (leave == rows) return -1;
        t.basic[leave] = enter;
        double pivot = t.a[leave][enter];
        for (unsigned k = 0; k <= rhs; ++k) t.a[leave][k] /= pivot;
        for (unsigned r = 0; r <= rows; ++r) {
            if (r == leave) continue;
            double ratio = t.a[r][enter];
            if (ratio != 0) {
                for (unsigned k = 0; k <= rhs; ++k) t.a[r][k] -= ratio * t.a[leave][k];
            }
        }
    }
    return -1;
}

static inline double
cad_draw(uint32_t *seed)
{
    uint32_t x = *seed ? *seed : 1;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *seed = x;
    return x / 4294967296.0;
}

/* Algorithm 3. Try larger fractions first. Hard window limits always
 * apply, but the rounded cost can exceed the per-interval LP budget. */
static inline int
cad_round(const double *x, unsigned n, damps_path_t *paths, unsigned m,
    uint32_t *seed, int *plan, uint64_t *draws)
{
    unsigned misses = 0;
    for (unsigned i = 0; i < n; ++i, x += m) {
        plan[i] = -1;
        unsigned first = m == 2 && (x[1] > x[0] ||
            (x[1] == x[0] && x[0] > 0 && cad_draw(seed) < 0.5));
        for (unsigned k = 0; k < m; ++k) {
            unsigned j = first ^ k;
            if (!paths[j].slots || x[j] <= 0) continue;
            if (x[j] < 1 - 1e-10) {
                ++*draws;
                if (cad_draw(seed) >= x[j]) continue;
            }
            plan[i] = (int)j;
            --paths[j].slots;
            break;
        }
        misses += plan[i] < 0;
    }
    return (int)misses;
}
#endif
