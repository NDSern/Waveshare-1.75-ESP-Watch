/* WatchNav camera â€” see nav_camera.h. */
#include "nav_camera.h"

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

float camera_lookahead_m(float speed_mps, bool turn_pending, float turn_dist_m)
{
    float horizon = speed_mps * CAMERA_LOOKAHEAD_SPEED_S;
    if (horizon < CAMERA_LOOKAHEAD_MIN_M) {
        horizon = CAMERA_LOOKAHEAD_MIN_M;
    }
    if (horizon > CAMERA_LOOKAHEAD_MAX_M) {
        horizon = CAMERA_LOOKAHEAD_MAX_M;
    }
    if (turn_pending) {
        const float by_turn = turn_dist_m + CAMERA_TURN_MARGIN_M;
        if (by_turn < horizon) {
            horizon = by_turn;
        }
    }
    return horizon;
}

float camera_target_px_per_m(float speed_mps, bool turn_pending, float turn_dist_m)
{
    const float ahead_px = (float)CAMERA_AHEAD_PX;
    const float look = camera_lookahead_m(speed_mps, turn_pending, turn_dist_m);
    if (look <= 0.0f) {
        return CAMERA_ZOOM_MAX_PX_PER_M;
    }
    return clampf(ahead_px / look, CAMERA_ZOOM_MIN_PX_PER_M, CAMERA_ZOOM_MAX_PX_PER_M);
}

void camera_reset(camera_t *cam)
{
    if (cam == NULL) {
        return;
    }
    cam->px_per_m = 0.0f;
    cam->heading_rad = 0.0f;
    cam->valid = false;
}

/* Shortest signed difference from a to b, in radians, within (-pi, pi]. */
static float angle_delta(float from, float to)
{
    float d = fmodf(to - from + 3.0f * CAMERA_PI, 2.0f * CAMERA_PI);
    if (d < 0.0f) {
        d += 2.0f * CAMERA_PI;
    }
    return d - CAMERA_PI;
}

void camera_update(camera_t *cam, float target_px_per_m, float target_heading_rad,
                   float speed_mps, float dt_s)
{
    if (cam == NULL) {
        return;
    }
    if (!(dt_s > 0.0f)) {
        dt_s = 0.033f;
    }
    /* A tab switch or a stalled frame must not teleport the camera. */
    if (dt_s > 0.25f) {
        dt_s = 0.25f;
    }

    const float target_px = clampf(target_px_per_m, CAMERA_ZOOM_MIN_PX_PER_M,
                                   CAMERA_ZOOM_MAX_PX_PER_M);
    if (!cam->valid) {
        cam->px_per_m = target_px;
        cam->heading_rad = target_heading_rad;
        cam->valid = true;
        return;
    }

    /* Zoom: ease in log2 space, rate limited. */
    const float cur_oct = log2f(cam->px_per_m);
    const float tgt_oct = log2f(target_px);
    const float diff = tgt_oct - cur_oct;
    if (fabsf(diff) > CAMERA_ZOOM_DEADBAND_OCTAVES) {
        const float max_step = CAMERA_ZOOM_RATE_OCTAVES_S * dt_s;
        float step = diff;
        if (step > max_step) step = max_step;
        if (step < -max_step) step = -max_step;
        cam->px_per_m = exp2f(cur_oct + step);
        cam->px_per_m = clampf(cam->px_per_m, CAMERA_ZOOM_MIN_PX_PER_M,
                               CAMERA_ZOOM_MAX_PX_PER_M);
    }

    /* Bearing: slew at a capped rate. Slow below walking speed where the
     * heading is mostly noise, but never freeze it, or a walker's map would
     * lock up through a corner. */
    const float rate = (speed_mps < CAMERA_SLOW_SPEED_MPS) ? CAMERA_SLEW_SLOW_DEG_S
                                                           : CAMERA_SLEW_DEG_S;
    const float max_step = rate * CAMERA_PI / 180.0f * dt_s;
    float delta = angle_delta(cam->heading_rad, target_heading_rad);
    if (delta > max_step) delta = max_step;
    if (delta < -max_step) delta = -max_step;
    cam->heading_rad += delta;

    /* Keep the accumulated heading bounded (not required for correctness, but
     * avoids precision loss over a long session). */
    if (cam->heading_rad > CAMERA_PI) {
        cam->heading_rad -= 2.0f * CAMERA_PI;
    } else if (cam->heading_rad < -CAMERA_PI) {
        cam->heading_rad += 2.0f * CAMERA_PI;
    }
}
