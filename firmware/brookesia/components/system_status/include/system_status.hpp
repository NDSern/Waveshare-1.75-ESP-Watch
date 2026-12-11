/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>

#include "esp_err.h"
#include "esp_wifi_types_generic.h"

#include "battery_estimate.h"

namespace esp_brookesia::systems::phone {
class StatusBar;
}

namespace brookesia::system_status {

enum class BatteryPowerState : uint8_t {
    UNKNOWN = 0,
    STANDBY,
    CHARGING,
    DISCHARGING,
};

struct Snapshot {
    bool battery_valid = false;
    bool battery_present = false;
    int battery_percent = -1;
    /* Battery voltage and discharge current, for power logging. current is
     * 0.5 mA/LSB in the PMU, but the scaling is validated against the percent
     * slope by the logger, so treat it as a hint rather than a precision
     * instrument. */
    uint16_t battery_mv = 0;
    int battery_current_ma = 0;
    bool battery_current_valid = false;
    /* Raw ADC words for calibration: the AXP2101 datasheet wording differs
     * between revisions, so the charge current (known to be 400 mA here) is
     * used to identify which register is which and at what scale. */
    uint16_t current_raw_36 = 0;
    uint16_t current_raw_38 = 0;
    bool charging = false;
    BatteryPowerState battery_power_state = BatteryPowerState::UNKNOWN;
    uint8_t charger_status = 0;
    /* True while a USB source is attached and good: AXP2101 STATUS1 bit 5
     * (vbus_good). This is the only reliable cable-present signal —
     * charger_status is a charge *state* enum (5 = not charging, never 0 on
     * battery) and 0x38 is the VBUS voltage ADC, which reads garbage when no
     * cable is attached. */
    bool vbus_present = false;
    /* Projected minutes until the battery needs recharging. -1 whenever there is
     * no honest number: warming up, charging, absent, or no usable trend. */
    int battery_minutes_left = -1;
    /* Why the projection is unavailable, so the UI can say which case it is. */
    battery_estimate_status_t battery_runtime_status = BATTERY_ESTIMATE_WARMING;
    bool wifi_enabled = false;
    bool wifi_connected = false;
    int wifi_rssi = -127;
    /* SSID the station is associated with, empty when not connected. */
    char wifi_ssid[33] = {};
};

/**
 * Start real board-status monitoring.
 *
 * The caller retains ownership of status_bar, which must remain alive until
 * stop() is called. The AXP2101 is read through the BSP I2C bus and Wi-Fi
 * state is sourced from native ESP-IDF Wi-Fi/IP events plus AP RSSI polling.
 */
esp_err_t start(
    esp_brookesia::systems::phone::StatusBar *status_bar,
    uint32_t refresh_period_ms = 1000
);

esp_err_t stop();

/** Return the most recent hardware snapshot. */
bool get_snapshot(Snapshot &snapshot);

/**
 * Flash the battery ring to signal something the user cannot hear.
 *
 * This board has no vibration motor, so the outermost ring is the only thing
 * that can move. `pulses` bright flashes, ~140 ms per half period. Used when a
 * phone notification arrives while another app is in the foreground, where the
 * notification card has nowhere to go.
 *
 * Must be called on the LVGL task; it touches widgets without taking the lock.
 * Ignored while the panel is dark or before the monitor is running.
 */
void flash_battery_ring(uint8_t pulses = 3);

/**
 * Set one step of the timer alert's ring pulse.
 *
 * The timer owns the pulse: it toggles the arc around its digits and this
 * stroke in the same callback, so all three dim on the same frame. Driving the
 * ring from a second timer here put it on its own phase, and the pulse read as
 * a sweep from the middle of the screen outwards. The first call takes the ring
 * over from the notification flash; a notification arriving meanwhile is
 * ignored until clear_battery_ring_pulse().
 *
 * Must be called on the LVGL task. Ignored while the panel is dark or before
 * the monitor is running.
 */
void set_battery_ring_pulse(bool dim);

/**
 * Hand the ring back: restore its normal brightness and let the notification
 * flash use it again. Idempotent.
 */
void clear_battery_ring_pulse();

/**
 * Log the whole AXP2101 register map once.
 *
 * Diagnostic only: rails, gauge configuration and the current-sense words are
 * readable but never written, so this cannot change behaviour. Used to find out
 * which LDOs are left on while the watch is dark before blaming the sleep floor.
 */
void dump_pmu_registers();

/**
 * Apply and persist the system-wide Wi-Fi switch state.
 *
 * The resident monitor owns STA start/stop and reconnection. UI applications
 * should use this entry point rather than starting or stopping the driver
 * directly.
 */
esp_err_t set_wifi_enabled(bool enabled);

/* On-demand Wi-Fi. Nothing at boot starts the radio; a feature that needs the
 * network holds it, and the last release powers it down. Reasons are short
 * strings ("aichats", "settings") so the logger can name the holder. */
esp_err_t wifi_hold(const char *reason);

esp_err_t wifi_release(const char *reason);

/** Connect using a new STA configuration under the resident reconnect policy. */
esp_err_t connect_wifi(const wifi_config_t &config);

/** Request a connection attempt using the currently stored STA configuration. */
esp_err_t request_wifi_connect();

} // namespace brookesia::system_status
