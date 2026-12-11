/* WatchNav renderer — heading-up vector map into an LVGL canvas.
 * Direct RGB565 buffer writes (no per-segment LVGL objects).
 * renderer_draw() must be called under bsp_display_lock(). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RENDER_W 466
#define RENDER_H 466

typedef struct {
    double cx_m, cy_m;   /* view center in map meter plane */
    float heading_rad;   /* travel heading, 0 = north-up; map rotates heading-up */
    float px_per_m;      /* zoom scale */
    float anchor_y;      /* screen y of the user's own position, px */
} view_t;

void renderer_init(lv_obj_t *parent);
void renderer_draw(const view_t *v);

/* Route glow + position arrow on top of renderer_draw() (same view).
 * route_x/y in map meter plane. Arrow: white normally, amber off-route,
 * red when stale (dim_phase toggles bright/dark red at ~1 Hz).
 * progress_seg/progress_t split the route: [0..seg] draws dim (driven) and
 * [seg..] bright. Pass progress_seg >= route_n to draw the whole route bright. */
void renderer_draw_overlay(const view_t *v, const float *route_x, const float *route_y,
                           uint32_t route_n, bool offroute, bool stale, bool dim_phase,
                           uint32_t progress_seg, float progress_t);

/* Solid filled turn arrowhead (turn_type 0..7) at top-center, drawn into the
 * canvas. Call under display lock after renderer_draw_overlay(). */
void renderer_draw_turn_arrow(int turn_type);

/* How many polylines the last renderer_draw() actually stroked after culling.
 * Diagnostics only: 0 with a loaded tile means the camera is looking at empty
 * space, not that the renderer is broken. */
uint32_t renderer_last_drawn(void);

/* Cap strip (dimmed rows above nav_layout.h's cap bottom) plus the turn arrow,
 * turn_type 0..7 or -1 for none. Call after renderer_draw_overlay(), on every
 * map redraw: the arrow has to be painted over the cap. */
void renderer_draw_hud(int turn_type);

/* Lane guidance strip, drawn into the cap in place of the street name.
 * lanes: count entries of {u16 indications, u16 highlight} little-endian.
 * Renders nothing for count 0 or > 6 (six cells is the most that fit the
 * round chord without cramping them). */
void renderer_draw_lanes(const uint8_t *lanes, uint8_t count);

#ifdef __cplusplus
}
#endif
