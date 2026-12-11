/* WatchNav camera: zoom and heading smoothing, plus the lookahead rule.
 *
 * Pure C with no ESP-IDF or LVGL includes, so it is host-testable while the
 * watch cannot be flashed (host_test/test_nav_camera.c).
 *
 * Zoom eases in log space: equal *ratios* feel equal to the eye, and a linear
 * ease would crawl when zoomed in and lurch when zoomed out. Bearing slews at a
 * capped rate so a GPS heading flip cannot swing the whole map.
 */
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* C11 does not require M_PI (it is a POSIX/XSI extension), and the host test
 * builds with -std=c11 -Werror. */
#define CAMERA_PI 3.14159265358979323846f

/* Pixels of clear road ahead of the puck (from nav_layout.h). */
#ifndef CAMERA_AHEAD_PX
#define CAMERA_AHEAD_PX 174.0f
#endif

#define CAMERA_ZOOM_MIN_PX_PER_M 0.30f
#define CAMERA_ZOOM_MAX_PX_PER_M 3.0f
#define CAMERA_LOOKAHEAD_MIN_M 150.0f
#define CAMERA_LOOKAHEAD_MAX_M 600.0f
#define CAMERA_LOOKAHEAD_SPEED_S 12.0f
#define CAMERA_TURN_MARGIN_M 60.0f

/* Zoom moves at most this many doublings per second (0.5 => 2 s to double). */
#define CAMERA_ZOOM_RATE_OCTAVES_S 0.5f
/* Ignore target changes smaller than this many doublings (~11%). Stops turn
 * distance noise from nudging the zoom, and every zoom change costs a full
 * canvas redraw. */
#define CAMERA_ZOOM_DEADBAND_OCTAVES 0.15f

#define CAMERA_SLEW_DEG_S 45.0f
#define CAMERA_SLEW_SLOW_DEG_S 15.0f
/* Below this speed the heading is mostly GPS noise, so it slews slower. */
#define CAMERA_SLOW_SPEED_MPS 1.9444f /* 7 km/h */

typedef struct {
    float px_per_m;
    float heading_rad;
    bool valid;
} camera_t;

/* Distance the view should cover: enough for the speed, capped, and closed in
 * to frame the next manoeuvre as it approaches (min, not max - Mapbox frames
 * "lookAheadMeters or until the next maneuver, whichever comes first"). */
float camera_lookahead_m(float speed_mps, bool turn_pending, float turn_dist_m);

/* Unsulled target zoom for the given position. */
float camera_target_px_per_m(float speed_mps, bool turn_pending, float turn_dist_m);

void camera_reset(camera_t *cam);

/* Advances the smoothed camera. dt_s is the frame delta in seconds. On the
 * first call after camera_reset() the targets are taken directly. */
void camera_update(camera_t *cam, float target_px_per_m, float target_heading_rad,
                   float speed_mps, float dt_s);

#ifdef __cplusplus
}
#endif
