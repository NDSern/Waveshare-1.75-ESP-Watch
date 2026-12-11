/* WatchNav nav model â€” see nav_model.h.
 * Motion: lerp between last two states, extrapolate up to 1.5 intervals
 * past the newest so 1 Hz BLE updates render as continuous 30 fps motion.
 * Stale (>3 s without update): freeze + flag for UI pulse.
 * Camera: lookahead + zoom/bearing smoothing live in nav_camera.c. */
#include "nav_model.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "map_store.h"
#include "nav_camera.h"
#include "nav_layout.h"
#include "route_progress.h"

static const char *TAG = "nav_model";

#define M_PER_DEG_LAT 110540.0
#define M_PER_DEG_LON 111320.0
#define STALE_US (3 * 1000000)

/* Camera. The lookahead and rate limits live in nav_camera.c so they are
 * host-testable; the pixels available ahead of the puck come from
 * nav_layout.h so the cap strip is not counted as visible road. */
#define ZOOM_NOMINAL_PX_PER_M 1.5f /* no-state preview */

static float s_px_per_m = ZOOM_NOMINAL_PX_PER_M;
static camera_t s_camera;
static int64_t s_tick_us;
static route_progress_t s_progress;
/* Where the no-state preview looks, in tile metres. Set by the app so opening
 * the map outside a trip shows the intended area rather than the tile centre. */
static float s_preview_x;
static float s_preview_y;

static float *s_rx, *s_ry;
static uint32_t s_rn;

static nav_state_t s_s0, s_s1;
static int64_t s_t0, s_t1;
static bool s_has0, s_has1;
static float s_mx0, s_my0, s_mx1, s_my1; /* state positions, meters */
static float s_h0, s_h1;                /* state headings, radians */
static bool s_stale, s_offroute;

static void to_meters(int32_t lat, int32_t lon, float *x, float *y)
{
    double lat0 = map_store_origin_lat(), lon0 = map_store_origin_lon();
    *x = (float)((lon / 1e6 - lon0) * M_PER_DEG_LON * cos(lat0 * M_PI / 180.0));
    *y = (float)((lat / 1e6 - lat0) * M_PER_DEG_LAT);
}

void nav_model_init(void)
{
    free(s_rx);
    free(s_ry);
    s_rx = s_ry = NULL;
    s_rn = 0;
    s_has0 = s_has1 = false;
    s_stale = s_offroute = false;
    s_px_per_m = ZOOM_NOMINAL_PX_PER_M;
    camera_reset(&s_camera);
    route_progress_reset(&s_progress);
    s_tick_us = 0;
}

void nav_model_set_preview(float cx_m, float cy_m)
{
    s_preview_x = cx_m;
    s_preview_y = cy_m;
}

void nav_model_set_route(const int32_t *pts, uint32_t n)
{
    free(s_rx);
    free(s_ry);
    s_rx = s_ry = NULL;
    s_rn = 0;
    if (n < 2 || n > 8192) {
        ESP_LOGW(TAG, "route rejected: n=%lu", (unsigned long)n);
        return;
    }
    s_rx = heap_caps_malloc(n * sizeof(float), MALLOC_CAP_SPIRAM);
    s_ry = heap_caps_malloc(n * sizeof(float), MALLOC_CAP_SPIRAM);
    if (!s_rx || !s_ry) {
        ESP_LOGE(TAG, "route PSRAM alloc failed");
        free(s_rx);
        free(s_ry);
        s_rx = s_ry = NULL;
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        to_meters(pts[2 * i], pts[2 * i + 1], &s_rx[i], &s_ry[i]);
    }
    s_rn = n;
    route_progress_reset(&s_progress);
    ESP_LOGI(TAG, "route set: %lu points", (unsigned long)n);
}

bool nav_model_has_route(void) { return s_rn >= 2; }
uint32_t nav_model_route_n(void) { return s_rn; }
const float *nav_model_route_x(void) { return s_rx; }
const float *nav_model_route_y(void) { return s_ry; }

void nav_model_push_state(const nav_state_t *s, int64_t now_us)
{
    if (s_has1) {
        s_s0 = s_s1;
        s_t0 = s_t1;
        s_mx0 = s_mx1;
        s_my0 = s_my1;
        s_h0 = s_h1;
        s_has0 = true;
    }
    s_s1 = *s;
    s_t1 = now_us;
    s_has1 = true;
    to_meters(s->lat, s->lon, &s_mx1, &s_my1);
    s_h1 = (s->heading_cdeg / 100.0f) * (float)(M_PI / 180.0);
    s_offroute = (s->flags & NAV_FLAG_OFFROUTE) != 0;
    s_stale = false;
}

static float shortest_arc(float from, float to)
{
    float d = fmodf(to - from + 3.0f * (float)M_PI, 2.0f * (float)M_PI) - (float)M_PI;
    return d;
}

void nav_model_tick(int64_t now_us, view_t *out)
{
    out->anchor_y = (float)NAV_ANCHOR_Y;

    /* Frame delta for the camera's rate limits. */
    float dt_s = 1.0f / 30.0f;
    if (s_tick_us != 0 && now_us > s_tick_us) {
        dt_s = (float)(now_us - s_tick_us) / 1e6f;
    }
    s_tick_us = now_us;

    if (!s_has1) {
        /* Route preview: a fixed sane framing, no smoothing games. */
        s_px_per_m = ZOOM_NOMINAL_PX_PER_M;
        out->px_per_m = s_px_per_m;
        if (s_rn >= 2) {
            out->cx_m = s_rx[0];
            out->cy_m = s_ry[0];
            out->heading_rad = atan2f(s_rx[1] - s_rx[0], s_ry[1] - s_ry[0]);
        } else {
            out->cx_m = s_preview_x;
            out->cy_m = s_preview_y;
            out->heading_rad = 0.0f;
        }
        return;
    }
    int64_t ahead = now_us - s_t1;
    s_stale = ahead > STALE_US;

    const float speed_mps = s_s1.speed_kmh_x10 / 36.0f;   /* km/h*10 -> m/s */
    const bool turn_pending = s_s1.turn_dist_m != 0xFFFF &&
                              s_s1.turn_type >= 1 && s_s1.turn_type <= 8;
    const float target = camera_target_px_per_m(speed_mps, turn_pending,
                                                (float)s_s1.turn_dist_m);

    float dt = 1.0f; /* seconds */
    if (s_has0 && s_t1 > s_t0) {
        dt = (float)(s_t1 - s_t0) / 1e6f;
        if (dt < 0.2f) dt = 0.2f;
        if (dt > 5.0f) dt = 5.0f;
    }
    float extrap_s = (float)(ahead < 0 ? 0 : ahead) / 1e6f;
    float cap = 1.5f * dt;
    if (extrap_s > cap) extrap_s = cap;
    float alpha = 1.0f + extrap_s / dt;

    out->cx_m = s_mx0 + (s_mx1 - s_mx0) * alpha;
    out->cy_m = s_my0 + (s_my1 - s_my0) * alpha;
    float interpolated_heading;
    if (s_has0) {
        interpolated_heading = s_h0 + shortest_arc(s_h0, s_h1) * alpha;
    } else {
        interpolated_heading = s_h1;
    }

    /* Smooth zoom and bearing last, so the state interpolation above cannot
     * overshoot what is drawn. */
    camera_update(&s_camera, target, interpolated_heading, speed_mps, dt_s);
    s_px_per_m = s_camera.px_per_m;
    out->px_per_m = s_camera.px_per_m;
    out->heading_rad = s_camera.heading_rad;

    /* Route progress (eat-up). While off-route the index is held, so the
     * eaten-up part does not jump around during a re-route. */
    if (s_rn >= 2 && !s_offroute) {
        (void)route_progress_update(&s_progress, s_rx, s_ry, s_rn,
                                    (float)out->cx_m, (float)out->cy_m);
    }
}

void nav_model_progress(uint32_t *seg, float *t)
{
    if (seg == NULL || t == NULL) {
        return;
    }
    if (!s_progress.valid) {
        *seg = 0xFFFFFFFFu;  /* "no progress": draw the whole route bright */
        *t = 0.0f;
        return;
    }
    *seg = s_progress.seg;
    *t = s_progress.t;
}

uint8_t nav_model_turn_type(void) { return s_has1 ? s_s1.turn_type : 0; }
uint16_t nav_model_turn_dist(void) { return s_has1 ? s_s1.turn_dist_m : 0xFFFF; }
float nav_model_speed_mps(void) { return s_has1 ? s_s1.speed_kmh_x10 / 36.0f : 0.0f; }
bool nav_model_stale(void) { return s_stale; }
bool nav_model_offroute(void) { return s_offroute; }
bool nav_model_has_state(void) { return s_has1; }
