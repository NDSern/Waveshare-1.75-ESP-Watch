/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Wall-clock time for the watch.
 *
 * - PCF85063 RTC (I2C 0x51, battery-backed) keeps UTC across power loss, and is
 *   the accurate reference: it has a 32.768 kHz crystal, while this build runs
 *   the ESP32's RTC timer from the internal RC oscillator.
 * - Boot: apply the persisted timezone, then restore the system clock from
 *   the RTC when its oscillator has run continuously.
 * - Every minute the system clock is stepped back onto the RTC if it has
 *   drifted. The system clock is only a fast-hand copy: it loses time while
 *   asleep because sleep durations are measured by the RC oscillator.
 * - WiFi SNTP / BLE writers call on_time_synced(), which is the only thing that
 *   writes the RTC (an external authority is better than either local clock).
 * - Timezone is a fixed UTC offset (default UTC+7), changeable at runtime and
 *   persisted in NVS.
 */

#pragma once

#include <esp_err.h>

namespace brookesia::time_service {

// Default timezone: UTC+7 (Indochina Time), fixed offset, no DST.
constexpr int DEFAULT_TZ_OFFSET_HOURS = 7;
constexpr int MIN_TZ_OFFSET_HOURS = -12;
constexpr int MAX_TZ_OFFSET_HOURS = 14;

// Initializes the RTC driver, applies the persisted timezone, restores the
// system clock from the RTC when possible, and starts periodic writebacks.
// Must run after nvs_flash_init(). Never fatal: without a working RTC the
// system clock simply waits for SNTP/BLE sync.
esp_err_t start(void);

// Reads the RTC and updates the system clock. Returns true when the RTC
// reported a continuously running oscillator and a sane date.
bool restore_from_rtc(void);

// Steps the system clock back onto the RTC when it has drifted more than a
// couple of seconds. The RTC is the reference: this build's system clock runs
// on an internal RC oscillator whose error is multiplied by the time spent in
// light sleep. Called every minute; returns true when it corrected anything.
bool correct_from_rtc(void);

// Writes the current system UTC time into the RTC (clears the OS flag).
// Returns false when the system clock is not yet valid.
bool write_rtc_now(void);

// Called by time sources (SNTP, BLE). Marks the clock as externally set and
// refreshes the RTC.
void on_time_synced(const char *source);

// Applies a fixed UTC offset (hours) immediately and persists it.
esp_err_t set_timezone_offset_hours(int offset_hours);
int get_timezone_offset_hours(void);

// System year >= 2025.
bool is_time_valid(void);

// True when the RTC kept running through the last power cycle.
bool rtc_kept_time_at_boot(void);

// Last source that set the clock: "rtc", "sntp", "ble", or "" when unset.
const char *last_sync_source(void);

}  // namespace brookesia::time_service