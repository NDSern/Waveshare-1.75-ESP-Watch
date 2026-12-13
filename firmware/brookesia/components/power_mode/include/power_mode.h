/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

/* Demand-driven power policy.
 *
 * The watch idles in automatic light sleep at 80 MHz. An app that needs real
 * throughput (map rendering, video, audio DSP) calls power_mode_demanding(true)
 * while it needs it and false when it is done, which takes PM locks
 * for the duration: CPU back to 240 MHz and light sleep suppressed. Everything
 * else keeps running on the sleeping default.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Reference counted: two apps claiming demand at once is harmless, and the
 * locks are only released when the last claim goes away. */
void power_mode_demanding(bool demanding);

/* Background work: audio playing or a recording running.
 *
 * Holds the same demand as power_mode_demanding(true) while active, and also
 * marks the work as something a screen wake must not interrupt: the watch
 * normally returns to the clock face on a double tap or shake, which closes
 * every other app, and that would stop the music or end the recording.
 *
 * Reference counted like the demand. Safe to call from any task. */
void power_mode_background(bool active);

/* True while at least one power_mode_background(true) claim is held. */
bool power_mode_background_active(void);

#ifdef __cplusplus
}
#endif