/* WatchNav route progress — see route_progress.h. */
#include "route_progress.h"

#include <math.h>
#include <stddef.h>

typedef struct {
    float d2;
    float t;
    uint32_t seg;
} best_t;

/* Squared distance from (px,py) to segment (ax,ay)-(bx,by), plus the
 * projection parameter. */
static void project_segment(float px, float py, float ax, float ay, float bx, float by,
                            best_t *out)
{
    const float dx = bx - ax;
    const float dy = by - ay;
    const float len2 = dx * dx + dy * dy;
    float t = 0.0f;
    if (len2 > 0.0f) {
        t = ((px - ax) * dx + (py - ay) * dy) / len2;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
    }
    const float cx = ax + t * dx;
    const float cy = ay + t * dy;
    const float ex = px - cx;
    const float ey = py - cy;
    const float d2 = ex * ex + ey * ey;
    if (d2 < out->d2) {
        out->d2 = d2;
        out->t = t;
    }
}

static void search_range(const float *rx, const float *ry, uint32_t lo, uint32_t hi,
                         uint32_t n, float x_m, float y_m, best_t *best)
{
    if (hi > n - 1) {
        hi = n - 1;
    }
    for (uint32_t i = lo; i < hi; i++) {
        best_t probe = *best;
        project_segment(x_m, y_m, rx[i], ry[i], rx[i + 1], ry[i + 1], &probe);
        if (probe.d2 < best->d2) {
            best->d2 = probe.d2;
            best->t = probe.t;
            best->seg = i;
        }
    }
}

void route_progress_reset(route_progress_t *p)
{
    if (p == NULL) {
        return;
    }
    p->seg = 0;
    p->t = 0.0f;
    p->cross_m = 0.0f;
    p->idx = 0;
    p->valid = false;
}

bool route_progress_update(route_progress_t *p, const float *rx, const float *ry,
                           uint32_t n, float x_m, float y_m)
{
    if (p == NULL || rx == NULL || ry == NULL || n < 2) {
        if (p != NULL) {
            p->valid = false;
        }
        return false;
    }

    best_t best = {INFINITY, 0.0f, 0};
    if (p->valid) {
        const uint32_t lo = (p->seg > ROUTE_PROGRESS_BACK) ? p->seg - ROUTE_PROGRESS_BACK : 0;
        search_range(rx, ry, lo, p->seg + ROUTE_PROGRESS_AHEAD, n, x_m, y_m, &best);
        /* Losing the route (GPS jump, or a leg far from the window) needs the
         * full search, otherwise progress would stick where it left off. */
        if (sqrtf(best.d2) > ROUTE_PROGRESS_JUMP_M) {
            best_t full = {INFINITY, 0.0f, 0};
            search_range(rx, ry, 0, n - 1, n, x_m, y_m, &full);
            if (full.d2 < best.d2) {
                best = full;
            }
        }
    } else {
        search_range(rx, ry, 0, n - 1, n, x_m, y_m, &best);
    }

    if (!isfinite(best.d2)) {
        p->valid = false;
        return false;
    }

    /* Monotonic: never move backwards on screen while on-route. A hairpin's
     * parallel leg would otherwise pull progress back. A genuine backward
     * move (accepted by the full search) is allowed only past a few metres of
     * hysteresis, so normal position noise cannot regress it. */
    if (p->valid && best.seg < p->idx && (p->idx - best.seg) <= ROUTE_PROGRESS_BACK) {
        best.seg = p->idx;
        best.t = p->t;
    }

    p->seg = best.seg;
    p->t = best.t;
    p->cross_m = sqrtf(best.d2);
    if (best.seg > p->idx) {
        p->idx = best.seg;
    }
    p->valid = true;
    return true;
}

float route_progress_remaining_m(const route_progress_t *p, const float *rx,
                                 const float *ry, uint32_t n)
{
    if (p == NULL || !p->valid || n < 2 || p->seg >= n - 1) {
        return 0.0f;
    }
    float total = 0.0f;
    /* Rest of the current segment. */
    total += hypotf(rx[p->seg + 1] - rx[p->seg], ry[p->seg + 1] - ry[p->seg]) * (1.0f - p->t);
    for (uint32_t i = p->seg + 1; i + 1 < n; i++) {
        total += hypotf(rx[i + 1] - rx[i], ry[i + 1] - ry[i]);
    }
    return total;
}
