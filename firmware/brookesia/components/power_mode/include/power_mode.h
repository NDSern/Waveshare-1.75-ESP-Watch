/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

/* Demand-driven power policy.
 *
 * The watch idles in automatic light sleep at 80 MHz. An app that needs real
 * throughput (map rendering, video, audio DSP) calls power_mode_demanding(true)
 * while it is in the foreground and false when it leaves, which takes PM locks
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

#ifdef __cplusplus
}
#endif