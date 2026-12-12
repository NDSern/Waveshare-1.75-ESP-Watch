/* Host test for the battery runtime projection. */
#include <stdio.h>

#include "battery_estimate.h"

static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            failures++;                                                 \
        }                                                               \
    } while (0)

static void feed_span(battery_estimate_t *est, uint32_t *tick,
                      int from_percent, int to_percent, uint32_t span_s)
{
    /* Linear decline across the span, one sample per interval. */
    const int steps = (int)(span_s / BATTERY_ESTIMATE_INTERVAL_S);
    for (int i = 0; i <= steps; i++) {
        const int pct = from_percent -
                        (int)((long)(from_percent - to_percent) * i / (steps > 0 ? steps : 1));
        battery_estimate_update(est, *tick, pct, false, true);
        *tick += BATTERY_ESTIMATE_INTERVAL_S;
    }
}

int main(void)
{
    battery_estimate_t est;
    int minutes = 0;
    uint32_t tick = 1000;

    /* Fresh struct with no state: nothing to project yet. */
    battery_estimate_reset(&est);
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_WARMING);
    CHECK(minutes == -1);

    /* No battery is reported as such, never as a runtime. */
    battery_estimate_update(&est, tick, 80, false, false);
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_NO_BATTERY);
    CHECK(minutes == -1);

    /* Charging never produces a discharge projection. */
    battery_estimate_reset(&est);
    tick = 1000;
    battery_estimate_update(&est, tick, 50, true, true);
    tick += 60;
    battery_estimate_update(&est, tick, 51, true, true);
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_CHARGING);
    CHECK(minutes == -1);

    /* A short window must stay warming even with a real drop: 1 % in 2 min is
     * quantisation noise, not a trend. */
    battery_estimate_reset(&est);
    tick = 1000;
    feed_span(&est, &tick, 80, 79, 120);
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_WARMING);

    /* Flat percentage over a long window: no honest rate. */
    battery_estimate_reset(&est);
    tick = 1000;
    for (int i = 0; i < 20; i++) {
        battery_estimate_update(&est, tick, 90, false, true);
        tick += BATTERY_ESTIMATE_INTERVAL_S;
    }
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_NO_TREND);
    CHECK(minutes == -1);

    /* Real discharge: 10 % over 10 min, ending at 50 %.
     * rate = 10 % / 600 s; 50 % / rate / 60 = 50 min to empty. */
    battery_estimate_reset(&est);
    tick = 1000;
    feed_span(&est, &tick, 60, 50, 600);
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_OK);
    CHECK(minutes >= 48 && minutes <= 52);

    /* Charging then unplugging must not reuse the pre-charge window. */
    battery_estimate_reset(&est);
    tick = 1000;
    feed_span(&est, &tick, 80, 60, 1800);   /* solid trend established */
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_OK);
    battery_estimate_update(&est, tick, 60, true, true);   /* plugged in */
    tick += 60;
    battery_estimate_update(&est, tick, 61, true, true);
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_CHARGING);
    battery_estimate_update(&est, tick, 61, false, true);  /* unplugged */
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_WARMING);

    /* Monotonic timestamps are required: a stale tick must not enter the ring. */
    battery_estimate_reset(&est);
    tick = 5000;
    battery_estimate_update(&est, tick, 70, false, true);
    battery_estimate_update(&est, tick - 100, 10, false, true);
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_WARMING);

    /* The 5 % window minimum is enforced even across a big drop. */
    battery_estimate_reset(&est);
    tick = 1000;
    feed_span(&est, &tick, 90, 70, 240);
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_WARMING);

    /* A full ring that has wrapped still uses an in-window span, and the
     * projection stays bounded rather than overflowing. */
    battery_estimate_reset(&est);
    tick = 1000;
    feed_span(&est, &tick, 100, 90, 4000);
    const battery_estimate_status_t wrapped = battery_estimate_minutes(&est, &minutes);
    CHECK(wrapped == BATTERY_ESTIMATE_OK || wrapped == BATTERY_ESTIMATE_NO_TREND);
    if (wrapped == BATTERY_ESTIMATE_OK) {
        CHECK(minutes > 0);
        CHECK(minutes <= 10080);
    }

    /* Slow dark drain: 1 % every 2 h for 6 h, fed every 30 s like the monitor.
     * The 32 min short window sees at most one step, so only the long window
     * gives a rate: 77 % left at 3 % per 6 h is about 9240 min (capped at a
     * week, which it stays under). */
    battery_estimate_reset(&est);
    tick = 1000;
    for (uint32_t t = 0; t <= 21600; t += 30) {
        battery_estimate_update(&est, tick + t, 80 - (int)(t / 7200), false, true);
    }
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_OK);
    CHECK(minutes >= 9000 && minutes <= 9500);

    /* A lit burst at the end of a long, slow window must not swing the
     * estimate to the burst's rate: 2 % over 4 h, then 2 % in 10 min. The
     * long window (4 % over ~4.2 h, 76 % left) wins: about 4800 min, where the
     * short window alone would say about 400. */
    battery_estimate_reset(&est);
    tick = 1000;
    for (uint32_t t = 0; t <= 14400; t += 30) {
        battery_estimate_update(&est, tick + t, 80 - (int)(t / 7200), false, true);
    }
    for (uint32_t t = 14430; t <= 15000; t += 30) {
        const int pct = (t < 14700) ? 77 : 76;
        battery_estimate_update(&est, tick + t, pct, false, true);
    }
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_OK);
    CHECK(minutes >= 4000 && minutes <= 5500);

    /* The long window resets with the short one when charging starts. */
    battery_estimate_update(&est, tick + 15030, 76, true, true);
    battery_estimate_update(&est, tick + 15060, 76, false, true);
    CHECK(battery_estimate_minutes(&est, &minutes) == BATTERY_ESTIMATE_WARMING);

    if (failures == 0) {
        printf("test_battery_estimate: all tests passed\n");
        return 0;
    }
    printf("test_battery_estimate: %d failure(s)\n", failures);
    return 1;
}
