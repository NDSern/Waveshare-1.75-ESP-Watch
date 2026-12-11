/* WatchNav route progress: where the user is along the route.
 *
 * Pure C, no ESP-IDF or LVGL, so it is host-testable
 * (host_test/test_route_progress.c). Used to dim the driven part of the route
 * ("eat-up") and, later, to measure distance along the route rather than in a
 * straight line.
 *
 * Coordinates are the map meter plane (see map_store.h), not lat/lon.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t seg;   /* index of the segment start point (0 .. n-2) */
    float t;        /* 0..1 along that segment */
    float cross_m;  /* perpendicular distance from the route, metres */
    uint32_t idx;   /* monotonic progress marker, prevents snapping backwards */
    bool valid;
} route_progress_t;

/* Searches this many segments behind and ahead of the previous match. */
#define ROUTE_PROGRESS_BACK 2
#define ROUTE_PROGRESS_AHEAD 64

/* A nearest point further than this from the route means a GPS jump or a new
 * route, so the windowed search falls back to scanning the whole route. */
#define ROUTE_PROGRESS_JUMP_M 50.0f

void route_progress_reset(route_progress_t *p);

/* Projects (x_m, y_m) onto the route and updates progress. Returns false when
 * the route is shorter than 2 points. Call as often as needed; the windowed
 * search keeps a frame at O(66) rather than O(8192). */
bool route_progress_update(route_progress_t *p, const float *rx, const float *ry,
                           uint32_t n, float x_m, float y_m);

/* Metres remaining from the current progress point to the route end. */
float route_progress_remaining_m(const route_progress_t *p, const float *rx,
                                 const float *ry, uint32_t n);

#ifdef __cplusplus
}
#endif
