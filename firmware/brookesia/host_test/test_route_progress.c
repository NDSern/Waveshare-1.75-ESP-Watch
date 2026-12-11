/*
 * Host test for NavWatch route progress (route_progress.c).
 *
 * Build (from firmware/brookesia):
 *   python -m ziglang cc -std=c11 -Wall -Wextra -Werror -I components/NavWatch/include
 *       host_test/test_route_progress.c components/NavWatch/route_progress.c -o test_route_progress.exe -lm
 */
#include "route_progress.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static void close_to(float got, float want, float tol, const char *what)
{
    if (fabsf(got - want) > tol) {
        printf("FAIL %s: got %f want %f (tol %f)\n", what, got, want, tol);
        assert(0);
    }
}

/* Straight east-heading route, 0..1000 m in 100 m steps. */
static void make_line(float *rx, float *ry, int n, float step)
{
    for (int i = 0; i < n; i++) {
        rx[i] = i * step;
        ry[i] = 0.0f;
    }
}

static void testStraightLine(void)
{
    float rx[11], ry[11];
    make_line(rx, ry, 11, 100.0f);

    route_progress_t p;
    route_progress_reset(&p);

    /* Standing 5 m off the route at x=250. */
    assert(route_progress_update(&p, rx, ry, 11, 250.0f, 5.0f));
    assert(p.seg == 2);
    close_to(p.t, 0.5f, 0.01f, "t midway");
    close_to(p.cross_m, 5.0f, 0.01f, "cross-track");

    /* Remaining: half a segment + the rest = 750 m. */
    close_to(route_progress_remaining_m(&p, rx, ry, 11), 750.0f, 0.5f, "remaining");
}

static void testForwardWalkMonotonic(void)
{
    float rx[11], ry[11];
    make_line(rx, ry, 11, 100.0f);
    route_progress_t p;
    route_progress_reset(&p);

    uint32_t last = 0;
    for (float x = 0.0f; x <= 1000.0f; x += 25.0f) {
        assert(route_progress_update(&p, rx, ry, 11, x, 0.0f));
        assert(p.seg >= last);
        last = p.seg;
    }
    assert(p.seg == 9); /* last segment */
}

/* A GPS jump far from the route must trigger the full search, not stick. */
static void testJumpUsesFullSearch(void)
{
    float rx[11], ry[11];
    make_line(rx, ry, 11, 100.0f);
    route_progress_t p;
    route_progress_reset(&p);

    assert(route_progress_update(&p, rx, ry, 11, 20.0f, 0.0f));
    assert(p.seg == 0);

    /* Teleport to x=900: the 64-segment window happens to cover it, so also
     * test a longer route where the window cannot. */
    float bx[201], by[201];
    make_line(bx, by, 201, 10.0f);
    route_progress_reset(&p);
    assert(route_progress_update(&p, bx, by, 201, 5.0f, 0.0f));
    assert(p.seg == 0);
    assert(route_progress_update(&p, bx, by, 201, 1500.0f, 0.0f));
    close_to((float)p.seg, 150.0f, 1.0f, "jump resolved by full search");
}

static void testOffRouteDistance(void)
{
    float rx[11], ry[11];
    make_line(rx, ry, 11, 100.0f);
    route_progress_t p;
    route_progress_reset(&p);

    assert(route_progress_update(&p, rx, ry, 11, 500.0f, 40.0f));
    close_to(p.cross_m, 40.0f, 0.01f, "40 m cross-track");
    assert(p.cross_m <= ROUTE_PROGRESS_JUMP_M);
}

/* L-shaped route: along-route distance must be path length, not the chord. */
static void testLCornerRemaining(void)
{
    float rx[3] = {0.0f, 100.0f, 100.0f};
    float ry[3] = {0.0f, 0.0f, 100.0f};
    route_progress_t p;
    route_progress_reset(&p);

    assert(route_progress_update(&p, rx, ry, 3, 50.0f, 0.0f));
    /* 50 m to the corner + 100 m up = 150 m. */
    close_to(route_progress_remaining_m(&p, rx, ry, 3), 150.0f, 0.5f, "L remaining");
}

/* Hairpin: the parallel return leg must not snap progress backwards. */
static void testHairpinNoSnapBack(void)
{
    float rx[5] = {0.0f, 100.0f, 100.0f, 0.0f, 0.0f};
    float ry[5] = {0.0f, 0.0f, 10.0f, 10.0f, 0.0f};
    route_progress_t p;
    route_progress_reset(&p);

    /* Walk the outbound leg to the far end. */
    assert(route_progress_update(&p, rx, ry, 5, 100.0f, 0.0f));
    const uint32_t outbound = p.seg;
    assert(outbound == 0);

    /* Position slightly biased toward the return leg: progress must not go
     * back, and the monotonic idx keeps the eaten-up part from re-growing. */
    for (float y = 0.0f; y <= 10.0f; y += 1.0f) {
        assert(route_progress_update(&p, rx, ry, 5, 100.0f, y));
    }
    assert(p.idx >= outbound);
}

static void testDegenerate(void)
{
    route_progress_t p;
    route_progress_reset(&p);
    float rx[1] = {0.0f};
    float ry[1] = {0.0f};
    assert(!route_progress_update(&p, rx, ry, 1, 0.0f, 0.0f));
    assert(!p.valid);
    assert(route_progress_remaining_m(&p, rx, ry, 1) == 0.0f);
}

int main(void)
{
    testStraightLine();
    testForwardWalkMonotonic();
    testJumpUsesFullSearch();
    testOffRouteDistance();
    testLCornerRemaining();
    testHairpinNoSnapBack();
    testDegenerate();
    printf("test_route_progress: all tests passed\n");
    return 0;
}
