/* WatchNav nav model — route + interpolated guidance state.
 * Pure logic: timestamps passed in (no esp_timer dependency) so the
 * host-test harness can exercise it. STATE layout mirrors tools/formats.py. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct __attribute__((packed)) {
    int32_t lat;           /* microdegrees */
    int32_t lon;           /* microdegrees */
    uint16_t heading_cdeg; /* 0..35999 */
    uint16_t speed_kmh_x10;
    uint8_t turn_type;
    uint16_t turn_dist_m;  /* 0xFFFF = none */
    uint8_t flags;         /* bit0 off-route, bit1 stale */
    uint8_t seq;
} nav_state_t;

_Static_assert(sizeof(nav_state_t) == 17, "STATE packet must be 17 bytes");

#define NAV_FLAG_OFFROUTE 0x01
#define NAV_FLAG_STALE    0x02

void nav_model_init(void);

/* interleaved int32 microdegrees [lat0, lon0, lat1, lon1, ...];
 * converted to map meter plane (map_store must be loaded first). */
void nav_model_set_route(const int32_t *pts, uint32_t n);
bool nav_model_has_route(void);
uint32_t nav_model_route_n(void);
const float *nav_model_route_x(void);
const float *nav_model_route_y(void);

void nav_model_push_state(const nav_state_t *s, int64_t now_us);

/* Where the no-state preview looks, in tile metres (origin = tile centre).
 * Ignored once a route or a state exists. */
void nav_model_set_preview(float cx_m, float cy_m);

/* Interpolated (smoothly extrapolated) heading-up view at now_us. */
void nav_model_tick(int64_t now_us, view_t *out);

uint8_t nav_model_turn_type(void);
uint16_t nav_model_turn_dist(void);
bool nav_model_stale(void);
bool nav_model_offroute(void);
bool nav_model_has_state(void);

/* How far along the route the user has got (route eat-up). *seg is 0xFFFFFFFF
 * when there is no progress yet, meaning "draw the whole route bright". */
void nav_model_progress(uint32_t *seg, float *t);

/* Best estimate of current speed, m/s, from the last state packet. */
float nav_model_speed_mps(void);

#ifdef __cplusplus
}
#endif
