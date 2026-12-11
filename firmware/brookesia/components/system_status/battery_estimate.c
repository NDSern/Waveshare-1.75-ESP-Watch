/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/* Battery runtime projection â€” see battery_estimate.h for the rationale. */
#include "battery_estimate.h"

#include <string.h>

/* A projection needs a real decline, not quantisation noise. The percentage
 * register moves in 1 % steps, so demand at least that much across the window. */
#define MIN_DROP_PERCENT 1

/* Guard against a divide blowing up if the window collapses to a handful of
 * seconds after a reset. */
#define MIN_USABLE_SPAN_S 60

/* Cap the projection at a week: beyond that the extrapolation is fantasy and a
 * stuck percentage would otherwise report a huge number. */
#define MAX_MINUTES 10080

static int slot_index(const battery_estimate_t *estimate, int from_oldest)
{
    /* Oldest-first iteration over the ring. */
    const int start = (estimate->head - estimate->count + BATTERY_ESTIMATE_SLOTS)
                      % BATTERY_ESTIMATE_SLOTS;
    return (start + from_oldest) % BATTERY_ESTIMATE_SLOTS;
}

void battery_estimate_reset(battery_estimate_t *estimate)
{
    if (estimate == NULL) {
        return;
    }
    memset(estimate, 0, sizeof(*estimate));
    /* have_state deliberately stays false: the next update re-establishes it. */
}

bool battery_estimate_should_sample(const battery_estimate_t *estimate, uint32_t tick_s)
{
    if (estimate == NULL || estimate->count == 0) {
        return true;   /* always take the first reading */
    }
    const int last = slot_index(estimate, estimate->count - 1);
    /* Ring depth must cover the window. Sampling every BATTERY_ESTIMATE_INTERVAL_S
     * makes 64 slots a ~32 minute window, comfortably past the 5 minute minimum. */
    return tick_s >= estimate->samples[last].tick_s + BATTERY_ESTIMATE_INTERVAL_S;
}

void battery_estimate_update(
    battery_estimate_t *estimate,
    uint32_t tick_s,
    int percent,
    bool charging,
    bool present
)
{
    if (estimate == NULL) {
        return;
    }

    /* A charge-state or presence change invalidates the window: the old samples
     * describe a different battery situation. */
    const bool state_changed = estimate->have_state &&
                               (estimate->charging != charging || estimate->present != present);
    if (!present || charging || state_changed) {
        memset(estimate->samples, 0, sizeof(estimate->samples));
        estimate->count = 0;
        estimate->head = 0;
    }
    estimate->charging = charging;
    estimate->present = present;
    estimate->have_state = true;

    if (!present || charging) {
        return;
    }
    if (percent < 0) {
        return;
    }

    /* Throttle to the sampling interval. The monitor calls this every second,
     * but the percentage register only moves in 1 % steps, so storing every
     * reading would flush the ring long before the window is long enough. */
    if (estimate->count > 0) {
        const int last = slot_index(estimate, estimate->count - 1);
        const uint32_t last_tick = estimate->samples[last].tick_s;
        /* Out-of-order timestamp: drop, keeping the ring monotonic. */
        if (tick_s <= last_tick) {
            return;
        }
        if (tick_s < last_tick + BATTERY_ESTIMATE_INTERVAL_S) {
            return;
        }
    }

    estimate->samples[estimate->head].tick_s = tick_s;
    estimate->samples[estimate->head].percent = percent;
    estimate->head = (estimate->head + 1) % BATTERY_ESTIMATE_SLOTS;
    if (estimate->count < BATTERY_ESTIMATE_SLOTS) {
        estimate->count++;
    }
}

battery_estimate_status_t battery_estimate_minutes(
    const battery_estimate_t *estimate,
    int *minutes
)
{
    if (minutes != NULL) {
        *minutes = -1;
    }
    if (estimate == NULL) {
        return BATTERY_ESTIMATE_NO_BATTERY;
    }
    if (estimate->have_state && !estimate->present) {
        return BATTERY_ESTIMATE_NO_BATTERY;
    }
    if (estimate->have_state && estimate->charging) {
        return BATTERY_ESTIMATE_CHARGING;
    }
    if (estimate->count < 2) {
        return BATTERY_ESTIMATE_WARMING;
    }

    /* Use the window endpoints that bracket the largest span still in the ring.
     * Staying inside the ring matters: after it wraps, the oldest entry is not
     * the true start of the observation. */
    const int oldest = slot_index(estimate, 0);
    const int newest = slot_index(estimate, estimate->count - 1);

    const uint32_t span = estimate->samples[newest].tick_s -
                          estimate->samples[oldest].tick_s;
    if (span < MIN_USABLE_SPAN_S || span < BATTERY_ESTIMATE_MIN_SPAN_S) {
        return BATTERY_ESTIMATE_WARMING;
    }

    const int drop = estimate->samples[oldest].percent -
                     estimate->samples[newest].percent;
    if (drop < MIN_DROP_PERCENT) {
        /* Flat or rising while plugged out: either a full battery or a stuck
         * gauge. Either way there is no honest rate to report. */
        return BATTERY_ESTIMATE_NO_TREND;
    }

    const int percent_left = estimate->samples[newest].percent;
    if (percent_left <= 0) {
        if (minutes != NULL) {
            *minutes = 0;
        }
        return BATTERY_ESTIMATE_OK;
    }

    /* minutes = percent_left / (drop per second) / 60 */
    const double drop_per_second = (double)drop / (double)span;
    double projected = (double)percent_left / drop_per_second / 60.0;
    if (projected > MAX_MINUTES) {
        projected = MAX_MINUTES;
    }
    if (projected < 1.0) {
        projected = 1.0;
    }

    if (minutes != NULL) {
        *minutes = (int)(projected + 0.5);
    }
    return BATTERY_ESTIMATE_OK;
}
