/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Battery runtime estimate from observed discharge.
 *
 * The AXP2101 reports a coarse state-of-charge percentage, not a coulomb count,
 * so "time until recharge" cannot be read from a register. It has to be
 * measured: remember how the percentage fell over the last few minutes and
 * extrapolate to zero.
 *
 * This is deliberately conservative. A five-minute window with at least 1 %
 * of drop is required before any number is shown, because a shorter window is
 * dominated by percentage quantisation and device load swings. Until then the
 * estimate is unavailable, and the UI says so instead of inventing a value.
 *
 * No ESP-IDF or LVGL dependency so it can be unit-tested on the host.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Ring depth. Samples are throttled to BATTERY_ESTIMATE_INTERVAL_S, so 64 slots
 * span ~32 minutes — well past the 5 minute minimum window, and cheap in RAM
 * (64 x 8 bytes). */
#define BATTERY_ESTIMATE_SLOTS 64

/* How often a reading is recorded. The percentage register moves in 1 % steps,
 * so sampling faster than this only fills the ring with duplicates. */
#define BATTERY_ESTIMATE_INTERVAL_S 30

/* Minimum window before a rate is trusted. */
#define BATTERY_ESTIMATE_MIN_SPAN_S 300

typedef struct {
    uint32_t tick_s;   /* monotonic seconds */
    int percent;
} battery_estimate_sample_t;

typedef struct {
    battery_estimate_sample_t samples[BATTERY_ESTIMATE_SLOTS];
    int count;
    int head;          /* next write slot */

    /* Last observed charge state, so a query can answer "charging" or
     * "no battery" without the caller repeating it. */
    bool charging;
    bool present;
    bool have_state;
} battery_estimate_t;

typedef enum {
    /* A usable projection is available. */
    BATTERY_ESTIMATE_OK = 0,
    /* Not enough of a drop over a long enough window yet. */
    BATTERY_ESTIMATE_WARMING,
    /* Charging: the projection would be meaningless. */
    BATTERY_ESTIMATE_CHARGING,
    /* No battery, or no valid reading. */
    BATTERY_ESTIMATE_NO_BATTERY,
    /* Percentage is flat or rising while discharging; rate not usable. */
    BATTERY_ESTIMATE_NO_TREND,
} battery_estimate_status_t;

/* Clears the window. Call when charging starts/stops or the battery changes. */
void battery_estimate_reset(battery_estimate_t *estimate);

/* Feeds one reading. `charging` and `present` come from the charge controller.
 * Readings are throttled internally to BATTERY_ESTIMATE_INTERVAL_S, so the
 * caller can pass every monitor cycle. Safe to call with an uninitialised
 * struct only after battery_estimate_reset. */
void battery_estimate_update(
    battery_estimate_t *estimate,
    uint32_t tick_s,
    int percent,
    bool charging,
    bool present
);

/* True when the given tick is far enough past the last stored sample to be
 * recorded. Lets a caller skip building a reading it would not keep. */
bool battery_estimate_should_sample(const battery_estimate_t *estimate, uint32_t tick_s);

/* Projects minutes to empty. Returns the status and writes the minute count
 * (or -1) to *minutes. Never returns a negative time as "OK". */
battery_estimate_status_t battery_estimate_minutes(
    const battery_estimate_t *estimate,
    int *minutes
);

#ifdef __cplusplus
}
#endif
