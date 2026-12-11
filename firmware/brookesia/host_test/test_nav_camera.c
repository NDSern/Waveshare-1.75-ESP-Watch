/*
 * Host test for the NavWatch camera (nav_camera.c).
 *
 * Build (from firmware/brookesia):
 *   python -m ziglang cc -std=c11 -Wall -Wextra -Werror -I components/NavWatch/include
 *       host_test/test_nav_camera.c components/NavWatch/nav_camera.c -o test_nav_camera.exe -lm
 */
#include "nav_camera.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static const float DEG = CAMERA_PI / 180.0f;

static void close_to(float got, float want, float tol, const char *what)
{
    if (fabsf(got - want) > tol) {
        printf("FAIL %s: got %f want %f (tol %f)\n", what, got, want, tol);
        assert(0);
    }
}

/* 150 m floor: a stationary or slow user still sees a useful stretch. */
static void testLookaheadFloor(void)
{
    close_to(camera_lookahead_m(0.0f, false, 0.0f), 150.0f, 0.01f, "stationary");
    close_to(camera_lookahead_m(1.0f, false, 0.0f), 150.0f, 0.01f, "walking");
}

/* 12 s horizon, capped at 600 m. */
static void testLookaheadSpeed(void)
{
    /* 50 km/h = 13.89 m/s -> 166.7 m */
    close_to(camera_lookahead_m(50000.0f / 3600.0f, false, 0.0f), 166.67f, 0.5f, "50 km/h");
    /* 120 km/h = 33.3 m/s -> 400 m */
    close_to(camera_lookahead_m(120000.0f / 3600.0f, false, 0.0f), 400.0f, 0.5f, "120 km/h");
    /* 300 km/h would exceed the cap */
    close_to(camera_lookahead_m(300000.0f / 3600.0f, false, 0.0f), 600.0f, 0.5f, "capped");
}

/* A distant turn must NOT zoom the map out (the bug this replaced). */
static void testDistantTurnDoesNotZoomOut(void)
{
    const float far = camera_lookahead_m(50000.0f / 3600.0f, true, 900.0f);
    const float none = camera_lookahead_m(50000.0f / 3600.0f, false, 0.0f);
    close_to(far, none, 0.01f, "900 m turn leaves 50 km/h lookahead alone");
}

/* An approaching turn closes the view in, monotonically. */
static void testNearTurnZoomsIn(void)
{
    float last = 0.0f;
    const float dists[] = {300.0f, 200.0f, 100.0f, 50.0f, 20.0f};
    for (int i = 0; i < 5; i++) {
        const float z = camera_target_px_per_m(50000.0f / 3600.0f, true, dists[i]);
        if (i > 0) {
            assert(z >= last);
        }
        last = z;
    }
    /* 20 m turn -> 80 m lookahead -> 174/80 = 2.175 px/m */
    close_to(last, 174.0f / 80.0f, 0.01f, "20 m turn zoom");
}

static void testZoomRateLimit(void)
{
    camera_t cam;
    camera_reset(&cam);
    camera_update(&cam, 0.5f, 0.0f, 20.0f, 0.033f); /* prime */
    const float start_oct = log2f(cam.px_per_m);

    /* Ask for the far end of the range and run 3 s of frames. */
    const float target = 3.0f;
    for (int i = 0; i < 90; i++) {
        camera_update(&cam, target, 0.0f, 20.0f, 1.0f / 30.0f);
    }
    const float moved_oct = log2f(cam.px_per_m) - start_oct;
    /* 3 s at 0.5 octaves/s <= 1.5 octaves, plus one frame of slack. */
    assert(moved_oct <= 1.5f + CAMERA_ZOOM_RATE_OCTAVES_S * (1.0f / 30.0f) + 0.001f);
    assert(moved_oct > 0.0f);
}

static void testZoomDeadband(void)
{
    camera_t cam;
    camera_reset(&cam);
    camera_update(&cam, 1.0f, 0.0f, 20.0f, 0.033f);
    const float before = cam.px_per_m;

    /* 0.1 octaves is inside the 0.15 deadband: no movement at all. */
    const float nudged = before * exp2f(0.10f);
    for (int i = 0; i < 30; i++) {
        camera_update(&cam, nudged, 0.0f, 20.0f, 1.0f / 30.0f);
    }
    close_to(cam.px_per_m, before, 1e-5f, "deadband holds zoom");

    /* 0.30 octaves is outside it: it moves, but not all the way in one frame. */
    camera_update(&cam, before * exp2f(0.30f), 0.0f, 20.0f, 1.0f / 30.0f);
    assert(cam.px_per_m > before);
}

static void testHeadingSlewCap(void)
{
    camera_t cam;
    camera_reset(&cam);
    camera_update(&cam, 1.0f, 0.0f, 20.0f, 0.033f); /* prime at 0 rad */

    /* A 180 degree GPS flip at speed: one 33 ms frame moves <= 45 deg/s. */
    for (int i = 0; i < 30; i++) {
        camera_update(&cam, 1.0f, 180.0f * DEG, 20.0f, 1.0f / 30.0f);
        assert(fabsf(cam.heading_rad) <= 45.0f * DEG * (i + 1) / 30.0f + 1e-3f);
    }
    /* It does get there eventually. */
    for (int i = 0; i < 150; i++) {
        camera_update(&cam, 1.0f, 180.0f * DEG, 20.0f, 1.0f / 30.0f);
    }
    close_to(fabsf(cam.heading_rad), CAMERA_PI, 0.02f, "settles on 180");
}

static void testHeadingWrapsAcrossNorth(void)
{
    camera_t cam;
    camera_reset(&cam);
    /* Start just below north, target just above: the short way is ~2 degrees,
     * not 358. */
    camera_update(&cam, 1.0f, -2.0f * DEG, 20.0f, 0.033f);
    camera_update(&cam, 1.0f, 2.0f * DEG, 20.0f, 1.0f / 30.0f);
    const float moved = fabsf(cam.heading_rad - (-2.0f * DEG));
    assert(moved < 10.0f * DEG);
}

static void testSlowSpeedSlew(void)
{
    camera_t cam;
    camera_reset(&cam);
    camera_update(&cam, 1.0f, 0.0f, 0.5f, 0.033f);

    /* Below 7 km/h the cap is 15 deg/s, so one frame moves <= 0.5 deg. */
    camera_update(&cam, 1.0f, 90.0f * DEG, 0.5f, 1.0f / 30.0f);
    assert(cam.heading_rad <= 15.0f * DEG / 30.0f + 1e-4f);
    assert(cam.heading_rad > 0.0f);
}

static void testResetSnaps(void)
{
    camera_t cam;
    camera_reset(&cam);
    /* First update after reset takes the target directly (no ramp-in). */
    camera_update(&cam, 2.0f, 1.0f, 20.0f, 0.033f);
    close_to(cam.px_per_m, 2.0f, 1e-5f, "reset snaps zoom");
    close_to(cam.heading_rad, 1.0f, 1e-5f, "reset snaps heading");
}

int main(void)
{
    testLookaheadFloor();
    testLookaheadSpeed();
    testDistantTurnDoesNotZoomOut();
    testNearTurnZoomsIn();
    testZoomRateLimit();
    testZoomDeadband();
    testHeadingSlewCap();
    testHeadingWrapsAcrossNorth();
    testSlowSpeedSlew();
    testResetSnaps();
    printf("test_nav_camera: all tests passed\n");
    return 0;
}
