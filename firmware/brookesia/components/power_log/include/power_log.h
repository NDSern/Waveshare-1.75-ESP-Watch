/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

/* Power / workload syslog.
 *
 * Logs, once per period, everything that can plausibly explain a high idle
 * current: battery percent and voltage, the PMU's discharge current, the
 * percent-derived average draw, which app is in the foreground, whether the
 * panel is lit, Wi-Fi state and RSSI, and how much CPU each task consumed.
 *
 * The percent-derived number is the trustworthy one: the PMU current register
 * is useful for spotting spikes but its scaling deserves suspicion, so both are
 * printed side by side and a CSV is written for the long view.
 *
 * Nothing here changes behaviour; it only measures.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the sampling task. period_ms is clamped to a sane 2-120 s. */
void power_log_start(uint32_t period_ms);

/* Holds light sleep off from the very start of app_main.
 *
 * The PM configuration is applied before the USB-powered decision can be made,
 * so the idle task can enter light sleep during boot. On this board that kills
 * USB-Serial-JTAG mid-startup, before the console or BLE ever come up.
 * power_log_start() releases the guard once it knows whether a cable is in. */
void power_log_boot_guard(void);

/* Latest foreground app name, for the log line. Called from the LVGL task
 * because the app manager is not thread safe. */
void power_log_note_active_app(const char *name);

#ifdef __cplusplus
}
#endif