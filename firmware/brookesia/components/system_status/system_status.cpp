/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "system_status.hpp"

#include <algorithm>
#include <atomic>
#include <cinttypes>

#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_brookesia.hpp"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "nvs.h"
#include "screen_wake.hpp"
#include "sdkconfig.h"

#ifndef CONFIG_WATCH_PMU_POLL_DARK_S
#define CONFIG_WATCH_PMU_POLL_DARK_S 15
#endif
static constexpr uint32_t DARK_POLL_MS = CONFIG_WATCH_PMU_POLL_DARK_S * 1000U;

namespace brookesia::system_status {

namespace {

constexpr char TAG[] = "system_status";

/* Battery ring drawn on lv_layer_sys(): the outermost ring, present over the
 * face, the launcher and every app, so no screen has to carry its own copy and
 * the status bar no longer needs a battery icon.
 *
 * 464 px keeps the stroke's outer edge at 232 px, one pixel inside the 233 px
 * bezel of the 466 px panel. Three pixels wide and near-black on the empty
 * part is deliberately quiet: it reports state on a glance without competing
 * with the app's own content. */
constexpr int BATTERY_RING_SIZE = 464;
constexpr int BATTERY_RING_STROKE = 3;
/* Half period of one notification flash: long enough to read as a pulse, short
 * enough that three of them finish in under a second. */
constexpr uint32_t BATTERY_FLASH_HALF_PERIOD_MS = 140;
constexpr uint32_t BATTERY_RING_TRACK = 0x141416;
constexpr uint32_t BATTERY_RING_OK = 0x27C1A8;
constexpr uint32_t BATTERY_RING_LOW = 0xFF453A;
constexpr uint32_t BATTERY_RING_CHARGING = 0x30D158;
constexpr lv_opa_t BATTERY_RING_OPA = LV_OPA_60;
/* Dimmed state of the alert pulse. 50% keeps the 3 px stroke clearly visible
 * (about 2.9:1 over black) while unmistakably dimmer. The 20% this started as
 * blended to 1.31:1 - effectively off, which made the ring look like it was
 * flashing rather than pulsing. */
constexpr lv_opa_t BATTERY_RING_PULSE_DIM = LV_OPA_50;
/* Ring pulses ease between levels instead of switching. A change of the ring's
 * opacity repaints its whole 464 px box, so the eased value is snapped to steps
 * of this size and only written when it moves to a new step: a handful of
 * repaints per pulse rather than one per frame. */
constexpr int32_t BATTERY_RING_OPA_STEP = 16;
/* The timer alert's dim and undim, eased over most of its 500 ms half cycle. */
constexpr uint32_t BATTERY_ALERT_EASE_MS = 300;

void battery_ring_opa_anim_cb(void *obj, int32_t value)
{
    if (!brookesia::screen_wake::is_screen_on()) {
        return;
    }
    auto *ring = static_cast<lv_obj_t *>(obj);
    int32_t snapped = (value + BATTERY_RING_OPA_STEP / 2) / BATTERY_RING_OPA_STEP * BATTERY_RING_OPA_STEP;
    snapped = std::min<int32_t>(std::max<int32_t>(snapped, LV_OPA_TRANSP), LV_OPA_COVER);
    if (snapped == lv_obj_get_style_arc_opa(ring, LV_PART_INDICATOR)) {
        return;
    }
    lv_obj_set_style_arc_opa(ring, static_cast<lv_opa_t>(snapped), LV_PART_INDICATOR);
}

void battery_ring_flash_done(lv_anim_t *anim)
{
    /* Land exactly on the resting level, whatever step the last frame hit. */
    auto *ring = static_cast<lv_obj_t *>(anim->var);
    if (ring != nullptr) {
        lv_obj_set_style_arc_opa(ring, BATTERY_RING_OPA, LV_PART_INDICATOR);
    }
}

void animate_battery_ring_opa(lv_obj_t *ring, int32_t from, int32_t to, uint32_t duration,
                              uint32_t playback, uint32_t repeat, lv_anim_completed_cb_t done)
{
    lv_anim_delete(ring, battery_ring_opa_anim_cb);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, ring);
    lv_anim_set_exec_cb(&a, battery_ring_opa_anim_cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, duration);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    if (playback > 0) {
        lv_anim_set_reverse_duration(&a, playback);
    }
    lv_anim_set_repeat_count(&a, repeat);
    if (done != nullptr) {
        lv_anim_set_completed_cb(&a, done);
    }
    lv_anim_start(&a);
}

constexpr uint16_t AXP2101_I2C_ADDRESS = 0x34;
constexpr uint8_t AXP2101_STATUS1_REG = 0x00;
constexpr uint8_t AXP2101_IC_TYPE_REG = 0x03;
constexpr uint8_t AXP2101_ADC_CHANNEL_CTRL_REG = 0x30;
constexpr uint8_t AXP2101_PRECHARGE_CURRENT_REG = 0x61;
constexpr uint8_t AXP2101_CONSTANT_CURRENT_REG = 0x62;
constexpr uint8_t AXP2101_TERMINATION_CURRENT_REG = 0x63;
constexpr uint8_t AXP2101_TARGET_VOLTAGE_REG = 0x64;
constexpr uint8_t AXP2101_BATTERY_PERCENT_REG = 0xA4;
/* 14-bit battery voltage (1 mV/LSB) and 13-bit discharge current (0.5 mA/LSB). */
constexpr uint8_t AXP2101_BATTERY_VOLTAGE_REG = 0x34;
constexpr uint8_t AXP2101_BATTERY_CHARGE_CURRENT_REG = 0x36;
constexpr uint8_t AXP2101_BATTERY_CURRENT_REG = 0x38;
constexpr uint8_t AXP2101_CHIP_ID = 0x4A;

// These field values intentionally mirror the XPowers AXP2101 enums used by
// examples/esp-idf/01_AXP2101. The termination field belongs to register 0x63;
// some older XPowers copies accidentally wrote that value to the ICC register.
constexpr uint8_t AXP2101_TS_MEASURE_MASK = 1U << 1;
constexpr uint8_t AXP2101_TS_MEASURE_DISABLED = 0;
constexpr uint8_t AXP2101_PRECHARGE_CURRENT_MASK = 0x03;
constexpr uint8_t AXP2101_PRECHARGE_50MA = 2;
constexpr uint8_t AXP2101_CONSTANT_CURRENT_MASK = 0x1F;
constexpr uint8_t AXP2101_CONSTANT_CURRENT_400MA = 10;
constexpr uint8_t AXP2101_TERMINATION_CURRENT_MASK = 0x0F;
constexpr uint8_t AXP2101_TERMINATION_CURRENT_25MA = 1;
constexpr uint8_t AXP2101_TARGET_VOLTAGE_MASK = 0x03;
constexpr uint8_t AXP2101_TARGET_VOLTAGE_4V2 = 3;

constexpr uint32_t AXP2101_I2C_SPEED_HZ = 400000;
constexpr int I2C_TIMEOUT_MS = 100;
constexpr uint32_t MONITOR_STOP_TIMEOUT_MS = 4000;
constexpr unsigned BATTERY_TRANSIENT_ERROR_LIMIT = 3;
constexpr unsigned PMU_RETRY_INTERVAL_CYCLES = 5;

constexpr char WIFI_NVS_NAMESPACE[] = "storage";
constexpr char WIFI_NVS_ENABLED_KEY[] = "wifi_en";

using StatusBar = esp_brookesia::systems::phone::StatusBar;

class SemaphoreLock {
public:
    explicit SemaphoreLock(SemaphoreHandle_t semaphore)
        : _semaphore(semaphore),
          _locked(semaphore != nullptr && xSemaphoreTake(semaphore, portMAX_DELAY) == pdTRUE)
    {
    }

    ~SemaphoreLock()
    {
        if (_locked) {
            xSemaphoreGive(_semaphore);
        }
    }

    bool isLocked() const
    {
        return _locked;
    }

    SemaphoreLock(const SemaphoreLock &) = delete;
    SemaphoreLock &operator=(const SemaphoreLock &) = delete;

private:
    SemaphoreHandle_t _semaphore;
    bool _locked;
};

struct RegisterFieldUpdate {
    uint8_t reg;
    uint8_t mask;
    uint8_t value;
    const char *name;
};

constexpr RegisterFieldUpdate AXP2101_SAFE_CONFIGURATION[] = {
    {
        AXP2101_ADC_CHANNEL_CTRL_REG,
        AXP2101_TS_MEASURE_MASK,
        AXP2101_TS_MEASURE_DISABLED,
        "TS measurement disable",
    },
    {
        AXP2101_PRECHARGE_CURRENT_REG,
        AXP2101_PRECHARGE_CURRENT_MASK,
        AXP2101_PRECHARGE_50MA,
        "50 mA precharge current",
    },
    {
        AXP2101_CONSTANT_CURRENT_REG,
        AXP2101_CONSTANT_CURRENT_MASK,
        AXP2101_CONSTANT_CURRENT_400MA,
        "400 mA constant current",
    },
    {
        AXP2101_TERMINATION_CURRENT_REG,
        AXP2101_TERMINATION_CURRENT_MASK,
        AXP2101_TERMINATION_CURRENT_25MA,
        "25 mA termination current",
    },
    {
        AXP2101_TARGET_VOLTAGE_REG,
        AXP2101_TARGET_VOLTAGE_MASK,
        AXP2101_TARGET_VOLTAGE_4V2,
        "4.2 V target voltage",
    },
};

class Monitor {
public:
    Monitor()
        : _api_mutex(xSemaphoreCreateMutex()),
          _wifi_mutex(xSemaphoreCreateMutex())
    {
    }

    esp_err_t start(StatusBar *status_bar, uint32_t refresh_period_ms)
    {
        if (status_bar == nullptr || refresh_period_ms < 100) {
            return ESP_ERR_INVALID_ARG;
        }

        if (_api_mutex == nullptr || _wifi_mutex == nullptr) {
            return ESP_ERR_NO_MEM;
        }
        SemaphoreLock api_lock(_api_mutex);
        if (!api_lock.isLocked()) {
            return ESP_FAIL;
        }

        if (_running.load() || _task.load() != nullptr) {
            return ESP_ERR_INVALID_STATE;
        }

        esp_err_t result = ensureWifiStackInitialized();
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "Initialize Wi-Fi stack failed: %s", esp_err_to_name(result));
            return result;
        }

        bool wifi_enabled = false;
        result = loadWifiEnabled(wifi_enabled);
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "Read persisted Wi-Fi state failed: %s", esp_err_to_name(result));
            wifi_enabled = false;
        }

        const esp_err_t pmu_result = tryInitializePmu();
        if (pmu_result != ESP_OK) {
            _last_pmu_init_error = pmu_result;
            _pmu_retry_countdown = PMU_RETRY_INTERVAL_CYCLES;
            ESP_LOGW(
                TAG,
                "AXP2101 unavailable; battery will remain unknown while Wi-Fi monitoring continues: %s",
                esp_err_to_name(pmu_result)
            );
        }

        result = esp_event_handler_instance_register(
            WIFI_EVENT, ESP_EVENT_ANY_ID, eventHandler, this, &_wifi_event_instance
        );
        if (result != ESP_OK) {
            cleanupDevice();
            return result;
        }

        result = esp_event_handler_instance_register(
            IP_EVENT, ESP_EVENT_ANY_ID, eventHandler, this, &_ip_event_instance
        );
        if (result != ESP_OK) {
            esp_event_handler_instance_unregister(
                WIFI_EVENT, ESP_EVENT_ANY_ID, _wifi_event_instance
            );
            _wifi_event_instance = nullptr;
            cleanupDevice();
            return result;
        }

        _status_bar = status_bar;
        _refresh_period_ms = refresh_period_ms;
        /* The saved preference is deliberately not restored: the radio stays off
         * at boot and only a feature that needs the network turns it on (see
         * wifi_hold). That is the difference between ~40 mA idle and ~80 mA. */
        (void)wifi_enabled;
        _wifi_enabled.store(false);
        _wifi_started.store(false);
        _wifi_event_connected.store(false);
        _wifi_reconnect_requested.store(false);
        _manual_wifi_configuration.store(false);
        _battery_error_streak = 0;
        _last_battery_error = ESP_OK;

        portENTER_CRITICAL(&_snapshot_lock);
        _snapshot = {};
        _snapshot.wifi_enabled = false;
        portEXIT_CRITICAL(&_snapshot_lock);

        _running.store(true);

        TaskHandle_t task = nullptr;
        if (xTaskCreate(taskEntry, "system_status", 4096, this, 3, &task) != pdPASS) {
            _running.store(false);
            unregisterEventHandlers();
            cleanupDevice();
            _status_bar = nullptr;
            return ESP_ERR_NO_MEM;
        }
        _task.store(task);

        ESP_LOGI(TAG, "Monitoring AXP2101; Wi-Fi stays off until a feature requests it");
        return ESP_OK;
    }

    esp_err_t stop()
    {
        if (_api_mutex == nullptr) {
            return ESP_ERR_INVALID_STATE;
        }
        SemaphoreLock api_lock(_api_mutex);
        if (!api_lock.isLocked()) {
            return ESP_FAIL;
        }
        if (!_running.exchange(false)) {
            return ESP_ERR_INVALID_STATE;
        }

        // No new event callback can queue work after this point. The monitor
        // task is deliberately allowed to finish any bounded I2C transaction;
        // deleting it while the shared BSP bus is locked can corrupt the bus.
        unregisterEventHandlers();

        const TickType_t poll_delay = pdMS_TO_TICKS(10);
        const unsigned poll_count = MONITOR_STOP_TIMEOUT_MS / 10;
        for (unsigned i = 0; i < poll_count && _task.load() != nullptr; ++i) {
            vTaskDelay(poll_delay);
        }
        if (_task.load() != nullptr) {
            ESP_LOGE(TAG, "Monitor task did not stop safely within %" PRIu32 " ms", MONITOR_STOP_TIMEOUT_MS);
            return ESP_ERR_TIMEOUT;
        }

        cleanupDevice();
        /* The ring lives on the LVGL system layer, which outlives the monitor.
         * Remove it here so a stop/start cycle does not stack duplicates. */
        if (lv_is_initialized()) {
            auto &gui_lock = esp_brookesia::gui::LvLock::getInstance();
            if (gui_lock.lock(-1)) {
                delBatteryRing();
                gui_lock.unlock();
            }
        }
        _status_bar = nullptr;
        _wifi_event_connected.store(false);
        _wifi_reconnect_requested.store(false);
        return ESP_OK;
    }

    /* Pulses the battery ring. See flash_battery_ring() in the header: this is
     * the LVGL-task implementation, and it deliberately does not take the lock
     * because its only caller is an LVGL timer callback. */
    void flashBatteryRing(uint8_t pulses)
    {
        if (pulses == 0 || !_running.load()) {
            return;
        }
        /* The timer alert owns the ring while it pulses; a notification must not
         * start a second animation over it. */
        if (_battery_ring_pulse_owned) {
            return;
        }
        /* Nothing to signal: the ring is only ever seen when lit, and the flash
         * would burn a timer to animate something invisible. */
        if (!brookesia::screen_wake::is_screen_on() || !ensureBatteryRing()) {
            return;
        }
        /* Up to full and back, eased, once per pulse. */
        animate_battery_ring_opa(_battery_ring, BATTERY_RING_OPA, LV_OPA_COVER,
                                 BATTERY_FLASH_HALF_PERIOD_MS, BATTERY_FLASH_HALF_PERIOD_MS,
                                 pulses, battery_ring_flash_done);
    }

    bool getSnapshot(Snapshot &snapshot)
    {
        portENTER_CRITICAL(&_snapshot_lock);
        snapshot = _snapshot;
        portEXIT_CRITICAL(&_snapshot_lock);
        return _running.load();
    }

    esp_err_t setWifiEnabled(bool enabled)
    {
        SemaphoreLock api_lock(_api_mutex);
        if (!api_lock.isLocked()) {
            return ESP_ERR_INVALID_STATE;
        }
        if (!_running.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        return setWifiEnabledInternal(enabled, true);
    }

    /* Applies the state. persist=false for on-demand holds: holding the radio
     * must not rewrite the saved preference, or the next boot would come up
     * with Wi-Fi on again. */
    esp_err_t setWifiEnabledInternal(bool enabled, bool persist)
    {
        SemaphoreLock wifi_lock(_wifi_mutex);
        if (!wifi_lock.isLocked()) {
            return ESP_FAIL;
        }

        esp_err_t result = ESP_OK;
        if (persist) {
            result = persistWifiEnabled(enabled);
            if (result != ESP_OK) {
                return result;
            }
        }

        const bool was_enabled = _wifi_enabled.exchange(enabled);
        if (!enabled || !was_enabled) {
            _wifi_event_connected.store(false);
        }
        if (!enabled) {
            _wifi_reconnect_requested.store(false);
        }

        portENTER_CRITICAL(&_snapshot_lock);
        _snapshot.wifi_enabled = enabled;
        if (!enabled) {
            _snapshot.wifi_connected = false;
            _snapshot.wifi_rssi = -127;
        }
        portEXIT_CRITICAL(&_snapshot_lock);

        if (was_enabled == enabled && _wifi_started.load() == enabled) {
            return ESP_OK;
        }

        result = applyWifiEnabledState(enabled);
        return result;
    }

    esp_err_t connectWifi(const wifi_config_t &config)
    {
        SemaphoreLock api_lock(_api_mutex);
        if (!api_lock.isLocked()) {
            return ESP_ERR_INVALID_STATE;
        }
        if (!_running.load() || !_wifi_enabled.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        SemaphoreLock wifi_lock(_wifi_mutex);
        if (!wifi_lock.isLocked()) {
            return ESP_FAIL;
        }

        _manual_wifi_configuration.store(true);
        _wifi_reconnect_requested.store(false);

        const esp_err_t disconnect_result = esp_wifi_disconnect();
        if (disconnect_result != ESP_OK &&
                disconnect_result != ESP_ERR_WIFI_NOT_STARTED &&
                disconnect_result != ESP_ERR_WIFI_NOT_CONNECT) {
            ESP_LOGW(
                TAG, "Disconnect before applying STA configuration failed: %s",
                esp_err_to_name(disconnect_result)
            );
        }

        wifi_config_t mutable_config = config;
        const esp_err_t result = esp_wifi_set_config(WIFI_IF_STA, &mutable_config);
        _manual_wifi_configuration.store(false);
        if (result != ESP_OK) {
            return result;
        }

        _wifi_reconnect_requested.store(true);
        return ESP_OK;
    }

    esp_err_t requestWifiConnect()
    {
        SemaphoreLock api_lock(_api_mutex);
        if (!api_lock.isLocked()) {
            return ESP_ERR_INVALID_STATE;
        }
        if (!_running.load() || !_wifi_enabled.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        SemaphoreLock wifi_lock(_wifi_mutex);
        if (!wifi_lock.isLocked()) {
            return ESP_FAIL;
        }
        _wifi_reconnect_requested.store(true);
        return ESP_OK;
    }

    /* Takes a named hold on the radio. The first hold powers Wi-Fi up; the last
     * release powers it down again. Idempotent per reason. */
    esp_err_t wifiHold(const char *reason)
    {
        SemaphoreLock api_lock(_api_mutex);
        if (!api_lock.isLocked() || !_running.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        const char *name = (reason != nullptr && reason[0] != '\0') ? reason : "anonymous";
        for (int i = 0; i < _wifi_hold_count; ++i) {
            if (strncmp(_wifi_holds[i], name, sizeof(_wifi_holds[0])) == 0) {
                return ESP_OK;
            }
        }
        if (_wifi_hold_count >= static_cast<int>(sizeof(_wifi_holds) / sizeof(_wifi_holds[0]))) {
            ESP_LOGW(TAG, "Wi-Fi hold table full; %s ignored", name);
            return ESP_ERR_NO_MEM;
        }
        snprintf(_wifi_holds[_wifi_hold_count], sizeof(_wifi_holds[0]), "%s", name);
        ++_wifi_hold_count;
        ESP_LOGI(TAG, "Wi-Fi hold +%s (%d)", name, _wifi_hold_count);
        if (_wifi_hold_count == 1) {
            return setWifiEnabledInternal(true, false);
        }
        return ESP_OK;
    }

    esp_err_t wifiRelease(const char *reason)
    {
        SemaphoreLock api_lock(_api_mutex);
        if (!api_lock.isLocked() || !_running.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        const char *name = (reason != nullptr && reason[0] != '\0') ? reason : "anonymous";
        int found = -1;
        for (int i = 0; i < _wifi_hold_count; ++i) {
            if (strncmp(_wifi_holds[i], name, sizeof(_wifi_holds[0])) == 0) {
                found = i;
                break;
            }
        }
        if (found < 0) {
            return ESP_ERR_NOT_FOUND;
        }
        for (int i = found; i + 1 < _wifi_hold_count; ++i) {
            memcpy(_wifi_holds[i], _wifi_holds[i + 1], sizeof(_wifi_holds[0]));
        }
        --_wifi_hold_count;
        ESP_LOGI(TAG, "Wi-Fi hold -%s (%d)", name, _wifi_hold_count);
        if (_wifi_hold_count == 0) {
            return setWifiEnabledInternal(false, false);
        }
        return ESP_OK;
    }

private:
    static void taskEntry(void *arg)
    {
        static_cast<Monitor *>(arg)->taskLoop();
    }

    static void eventHandler(
        void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data
    )
    {
        (void)event_data;
        auto *monitor = static_cast<Monitor *>(arg);
        if (monitor == nullptr || !monitor->_running.load()) {
            return;
        }

        if (event_base == WIFI_EVENT) {
            switch (event_id) {
            case WIFI_EVENT_STA_START:
                monitor->_wifi_started.store(true);
                if (monitor->_wifi_enabled.load()) {
                    monitor->_wifi_reconnect_requested.store(true);
                }
                break;
            case WIFI_EVENT_STA_CONNECTED:
                monitor->_wifi_event_connected.store(true);
                monitor->_wifi_reconnect_requested.store(false);
                break;
            case WIFI_EVENT_STA_DISCONNECTED:
                monitor->_wifi_event_connected.store(false);
                if (monitor->_wifi_enabled.load() &&
                        !monitor->_manual_wifi_configuration.load()) {
                    monitor->_wifi_reconnect_requested.store(true);
                }
                break;
            case WIFI_EVENT_STA_STOP:
                monitor->_wifi_started.store(false);
                monitor->_wifi_event_connected.store(false);
                monitor->_wifi_reconnect_requested.store(false);
                break;
            default:
                break;
            }
        } else if (event_base == IP_EVENT) {
            if (event_id == IP_EVENT_STA_GOT_IP) {
                monitor->_wifi_event_connected.store(true);
                monitor->_wifi_reconnect_requested.store(false);
            } else if (event_id == IP_EVENT_STA_LOST_IP) {
                monitor->_wifi_event_connected.store(false);
            }
        }

    }

    void taskLoop()
    {
        while (_running.load()) {
            Snapshot next = {};
            next.battery_percent = -1;
            next.wifi_enabled = _wifi_enabled.load();
            next.wifi_rssi = -127;

            if (_pmu_device == nullptr) {
                if (_pmu_retry_countdown > 0) {
                    --_pmu_retry_countdown;
                } else {
                    const esp_err_t pmu_result = tryInitializePmu();
                    if (pmu_result != ESP_OK) {
                        _pmu_retry_countdown = PMU_RETRY_INTERVAL_CYCLES;
                        if (_last_pmu_init_error != pmu_result) {
                            ESP_LOGW(TAG, "AXP2101 retry failed: %s", esp_err_to_name(pmu_result));
                        }
                        _last_pmu_init_error = pmu_result;
                    } else {
                        _last_pmu_init_error = ESP_OK;
                        _battery_error_streak = 0;
                    }
                }
            }

            const esp_err_t battery_result = readBattery(next);
            if (battery_result != ESP_OK) {
                ++_battery_error_streak;
                if (_last_battery_error != battery_result) {
                    ESP_LOGW(TAG, "Read AXP2101 failed: %s", esp_err_to_name(battery_result));
                    _last_battery_error = battery_result;
                }

                // Preserve every validity field with the last real sample for a
                // short I2C disturbance. Persistent failure becomes UNKNOWN and
                // causes the status bar to hide the battery instead of lying.
                portENTER_CRITICAL(&_snapshot_lock);
                if (_snapshot.battery_valid &&
                        _battery_error_streak <= BATTERY_TRANSIENT_ERROR_LIMIT) {
                    next.battery_valid = _snapshot.battery_valid;
                    next.battery_present = _snapshot.battery_present;
                    next.battery_percent = _snapshot.battery_percent;
                    next.charging = _snapshot.charging;
                    next.battery_power_state = _snapshot.battery_power_state;
                    next.charger_status = _snapshot.charger_status;
                    // Must be carried too: a transient I2C failure that cleared
                    // this would look like an unplug and release the sleep lock
                    // while USB is still attached.
                    next.vbus_present = _snapshot.vbus_present;
                }
                portEXIT_CRITICAL(&_snapshot_lock);

                if (_pmu_device != nullptr &&
                        _battery_error_streak >= BATTERY_TRANSIENT_ERROR_LIMIT) {
                    cleanupDevice();
                    _pmu_retry_countdown = PMU_RETRY_INTERVAL_CYCLES;
                }
            } else {
                _battery_error_streak = 0;
                _last_battery_error = ESP_OK;
            }

            if (!_running.load()) {
                break;
            }

            {
                SemaphoreLock wifi_lock(_wifi_mutex);
                if (!wifi_lock.isLocked() || !_running.load()) {
                    break;
                }

                // Re-read the desired state while holding the same lock used
                // by the UI APIs. This prevents a stale monitor iteration from
                // overwriting a freshly toggled switch or new STA config.
                next.wifi_enabled = _wifi_enabled.load();
                if (next.wifi_enabled && !_wifi_started.load()) {
                    const esp_err_t wifi_start_result = applyWifiEnabledState(true);
                    if (wifi_start_result != ESP_OK && _last_wifi_start_error != wifi_start_result) {
                        ESP_LOGW(
                            TAG,
                            "Restore Wi-Fi enabled state failed: %s",
                            esp_err_to_name(wifi_start_result)
                        );
                    }
                    _last_wifi_start_error = wifi_start_result;
                } else if (!next.wifi_enabled && _wifi_started.load()) {
                    const esp_err_t wifi_stop_result = applyWifiEnabledState(false);
                    if (wifi_stop_result != ESP_OK && _last_wifi_start_error != wifi_stop_result) {
                        ESP_LOGW(
                            TAG,
                            "Retry Wi-Fi disabled state failed: %s",
                            esp_err_to_name(wifi_stop_result)
                        );
                    }
                    _last_wifi_start_error = wifi_stop_result;
                } else {
                    _last_wifi_start_error = ESP_OK;
                }

                serviceWifiReconnect();

                wifi_ap_record_t access_point = {};
                if (next.wifi_enabled && esp_wifi_sta_get_ap_info(&access_point) == ESP_OK) {
                    next.wifi_connected = true;
                    next.wifi_rssi = access_point.rssi;
                    /* Associated SSID, bounded to the snapshot field. */
                    const size_t ssid_len = strnlen(
                        reinterpret_cast<const char *>(access_point.ssid),
                        sizeof(access_point.ssid)
                    );
                    const size_t copy_len = ssid_len < sizeof(next.wifi_ssid) - 1
                                            ? ssid_len : sizeof(next.wifi_ssid) - 1;
                    memcpy(next.wifi_ssid, access_point.ssid, copy_len);
                    next.wifi_ssid[copy_len] = '\0';
                    _wifi_event_connected.store(true);
                } else if (next.wifi_enabled) {
                    next.wifi_connected = _wifi_event_connected.load();
                    next.wifi_ssid[0] = '\0';
                } else {
                    next.wifi_ssid[0] = '\0';
                }

                /* Project runtime from the observed discharge. Feeding happens on
                 * the monitor task only, so the window needs no lock; the result
                 * is published with the snapshot below. */
                if (!_battery_estimate_initialized) {
                    battery_estimate_reset(&_battery_estimate);
                    _battery_estimate_initialized = true;
                }
                if (next.battery_valid) {
                    battery_estimate_update(
                        &_battery_estimate,
                        static_cast<uint32_t>(esp_timer_get_time() / 1000000LL),
                        next.battery_percent,
                        next.charging,
                        next.battery_present
                    );
                }
                next.battery_minutes_left = -1;
                next.battery_runtime_status = battery_estimate_minutes(
                    &_battery_estimate, &next.battery_minutes_left
                );
                /* Only on transitions: the projection takes minutes to become
                 * available, and a silent "Estimating..." is hard to diagnose
                 * from a log otherwise. */
                if (next.battery_runtime_status != _last_runtime_status ||
                        next.battery_minutes_left != _last_runtime_minutes) {
                    _last_runtime_status = next.battery_runtime_status;
                    _last_runtime_minutes = next.battery_minutes_left;
                    ESP_LOGI(
                        TAG,
                        "Battery runtime: status=%d minutes=%d (pct=%d charging=%d)",
                        static_cast<int>(next.battery_runtime_status),
                        next.battery_minutes_left,
                        next.battery_percent,
                        next.charging ? 1 : 0
                    );
                }

                portENTER_CRITICAL(&_snapshot_lock);
                _snapshot = next;
                portEXIT_CRITICAL(&_snapshot_lock);
            }

            updateStatusBar(next);
            if (_running.load()) {
                waitForNextPoll();
            }
        }

        cleanupDevice();
        _status_bar = nullptr;
        _task.store(nullptr);
        vTaskDelete(nullptr);
    }

    /* Lit: the normal refresh period. Dark: nothing shows the battery, so the
     * PMU and radio reads drop to every CONFIG_WATCH_PMU_POLL_DARK_S seconds.
     * The wait is sliced so a wake gets fresh figures within a second. The
     * 30 s battery estimate sampler is unaffected at the default of 15 s. */
    void waitForNextPoll()
    {
        if (DARK_POLL_MS <= _refresh_period_ms || brookesia::screen_wake::is_screen_on()) {
            vTaskDelay(pdMS_TO_TICKS(_refresh_period_ms));
            return;
        }
        uint32_t waited = 0;
        while (waited < DARK_POLL_MS && _running.load() &&
                !brookesia::screen_wake::is_screen_on()) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            waited += 1000;
        }
    }

    esp_err_t ensureWifiStackInitialized() const
    {
        esp_err_t result = esp_netif_init();
        if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
            return result;
        }

        result = esp_event_loop_create_default();
        if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
            return result;
        }

        if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == nullptr &&
                esp_netif_create_default_wifi_sta() == nullptr) {
            return ESP_ERR_NO_MEM;
        }

        wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();
        result = esp_wifi_init(&wifi_config);
        // Settings may have initialised the driver first; IDF 6 reports that
        // as ESP_ERR_INVALID_STATE rather than ESP_ERR_WIFI_INIT_STATE.
        if (result != ESP_OK && result != ESP_ERR_WIFI_INIT_STATE &&
                result != ESP_ERR_INVALID_STATE) {
            return result;
        }
        return ESP_OK;
    }

    esp_err_t readRegisters(uint8_t first_register, uint8_t *data, size_t size) const
    {
        if (_pmu_device == nullptr || data == nullptr || size == 0) {
            return ESP_ERR_INVALID_STATE;
        }
        return i2c_master_transmit_receive(
            _pmu_device, &first_register, sizeof(first_register), data, size, I2C_TIMEOUT_MS
        );
    }

    esp_err_t writeRegister(uint8_t reg, uint8_t value) const
    {
        if (_pmu_device == nullptr) {
            return ESP_ERR_INVALID_STATE;
        }
        const uint8_t transaction[] = {reg, value};
        return i2c_master_transmit(
            _pmu_device, transaction, sizeof(transaction), I2C_TIMEOUT_MS
        );
    }

    esp_err_t updateRegisterField(const RegisterFieldUpdate &update) const
    {
        uint8_t current = 0;
        esp_err_t result = readRegisters(update.reg, &current, sizeof(current));
        if (result != ESP_OK) {
            return result;
        }

        const uint8_t desired = static_cast<uint8_t>(
            (current & static_cast<uint8_t>(~update.mask)) | (update.value & update.mask)
        );
        if (desired != current) {
            result = writeRegister(update.reg, desired);
            if (result != ESP_OK) {
                return result;
            }
        }

        uint8_t readback = 0;
        result = readRegisters(update.reg, &readback, sizeof(readback));
        if (result != ESP_OK) {
            return result;
        }
        if ((readback & update.mask) != (update.value & update.mask)) {
            ESP_LOGE(
                TAG,
                "AXP2101 %s readback mismatch (reg=0x%02x, value=0x%02x)",
                update.name,
                update.reg,
                readback
            );
            return ESP_ERR_INVALID_RESPONSE;
        }
        return ESP_OK;
    }

    esp_err_t initializePmuSafeConfiguration() const
    {
        for (const RegisterFieldUpdate &update : AXP2101_SAFE_CONFIGURATION) {
            const esp_err_t result = updateRegisterField(update);
            if (result != ESP_OK) {
                ESP_LOGE(
                    TAG,
                    "Configure AXP2101 %s failed: %s",
                    update.name,
                    esp_err_to_name(result)
                );
                return result;
            }
        }
        ESP_LOGI(
            TAG,
            "AXP2101 configured: TS off, precharge=50mA, CC=400mA, termination=25mA, target=4.2V"
        );
        return ESP_OK;
    }

    esp_err_t tryInitializePmu()
    {
        if (_pmu_device != nullptr) {
            return ESP_OK;
        }

        const i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
        if (bus == nullptr) {
            return ESP_ERR_INVALID_STATE;
        }

        const i2c_device_config_t device_config = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = AXP2101_I2C_ADDRESS,
            .scl_speed_hz = AXP2101_I2C_SPEED_HZ,
            .scl_wait_us = 0,
            .flags = {},
        };
        esp_err_t result = i2c_master_bus_add_device(bus, &device_config, &_pmu_device);
        if (result != ESP_OK) {
            _pmu_device = nullptr;
            return result;
        }

        uint8_t chip_id = 0;
        result = readRegisters(AXP2101_IC_TYPE_REG, &chip_id, sizeof(chip_id));
        if (result != ESP_OK || chip_id != AXP2101_CHIP_ID) {
            ESP_LOGW(
                TAG,
                "AXP2101 probe failed (result=%s, id=0x%02x)",
                esp_err_to_name(result),
                chip_id
            );
            cleanupDevice();
            return result == ESP_OK ? ESP_ERR_NOT_FOUND : result;
        }

        result = initializePmuSafeConfiguration();
        if (result != ESP_OK) {
            cleanupDevice();
            return result;
        }

        ESP_LOGI(TAG, "AXP2101 is online");
        return ESP_OK;
    }

    esp_err_t readBattery(Snapshot &snapshot) const
    {
        if (_pmu_device == nullptr) {
            return ESP_ERR_INVALID_STATE;
        }

        uint8_t status[2] = {};
        esp_err_t result = readRegisters(AXP2101_STATUS1_REG, status, sizeof(status));
        if (result != ESP_OK) {
            return result;
        }

        snapshot.battery_valid = true;
        snapshot.battery_present = (status[0] & (1U << 3)) != 0;
        // STATUS1 bit 5 = VBUS good: authoritative "a cable is supplying us",
        // independent of whether the pack is accepting charge right now.
        snapshot.vbus_present = (status[0] & (1U << 5)) != 0;
        snapshot.charger_status = status[1] & 0x07U;

        const uint8_t power_state = (status[1] >> 5) & 0x07U;
        switch (power_state) {
        case 0:
            snapshot.battery_power_state = BatteryPowerState::STANDBY;
            break;
        case 1:
            snapshot.battery_power_state = BatteryPowerState::CHARGING;
            break;
        case 2:
            snapshot.battery_power_state = BatteryPowerState::DISCHARGING;
            break;
        default:
            snapshot.battery_power_state = BatteryPowerState::UNKNOWN;
            break;
        }
        snapshot.charging = snapshot.battery_power_state == BatteryPowerState::CHARGING;

        if (!snapshot.battery_present) {
            snapshot.battery_percent = -1;
            return ESP_OK;
        }

        uint8_t percent = 0;
        result = readRegisters(AXP2101_BATTERY_PERCENT_REG, &percent, sizeof(percent));
        if (result != ESP_OK) {
            snapshot.battery_valid = false;
            return result;
        }
        if (percent > 100) {
            snapshot.battery_valid = false;
            return ESP_ERR_INVALID_RESPONSE;
        }

        snapshot.battery_percent = percent;

        /* Battery voltage and discharge current. The ADC channels are enabled
         * once; enabling them every second would be pointless I2C traffic. The
         * PMU keeps them on until the next full power cycle. */
        uint8_t adc_ctrl = 0;
        if (readRegisters(AXP2101_ADC_CHANNEL_CTRL_REG, &adc_ctrl, 1) == ESP_OK) {
            constexpr uint8_t kBattVoltBit = 1U << 1;
            constexpr uint8_t kBattCurrentBit = 1U << 2;
            const uint8_t wanted = adc_ctrl | kBattVoltBit | kBattCurrentBit;
            if (wanted != adc_ctrl) {
                writeRegister(AXP2101_ADC_CHANNEL_CTRL_REG, wanted);
            }
        }

        uint8_t voltage[2] = {};
        if (readRegisters(AXP2101_BATTERY_VOLTAGE_REG, voltage, sizeof(voltage)) == ESP_OK) {
            const uint16_t mv = static_cast<uint16_t>(((voltage[0] << 8) | voltage[1]) & 0x3FFFU);
            // 2.5-4.6 V covers this cell; anything else is a stale/zeroed read.
            if (mv > 2500 && mv < 4600) {
                snapshot.battery_mv = mv;
            }
        }

        uint8_t current[2] = {};
        if (readRegisters(AXP2101_BATTERY_CURRENT_REG, current, sizeof(current)) == ESP_OK) {
            const int raw = ((current[0] << 8) | current[1]) & 0x1FFFU;
            snapshot.current_raw_38 = static_cast<uint16_t>(raw);
            const int ma = raw / 2;  // 0.5 mA per LSB
            // Only meaningful while not charging: on USB this register reads a
            // charge-related value that showed up as ~2.3 A on this pack.
            if (!snapshot.charging && ma >= 0 && ma <= 2000) {
                snapshot.battery_current_ma = ma;
                snapshot.battery_current_valid = true;
            }
        }

        uint8_t current_alt[2] = {};
        if (readRegisters(AXP2101_BATTERY_CHARGE_CURRENT_REG, current_alt, sizeof(current_alt)) == ESP_OK) {
            snapshot.current_raw_36 =
                static_cast<uint16_t>(((current_alt[0] << 8) | current_alt[1]) & 0x1FFFU);
        }
        return ESP_OK;
    }

    esp_err_t loadWifiEnabled(bool &enabled) const
    {
        enabled = false;
        nvs_handle_t handle = 0;
        esp_err_t result = nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &handle);
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            return ESP_OK;
        }
        if (result != ESP_OK) {
            return result;
        }

        int32_t value = 0;
        result = nvs_get_i32(handle, WIFI_NVS_ENABLED_KEY, &value);
        nvs_close(handle);
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            return ESP_OK;
        }
        if (result != ESP_OK) {
            return result;
        }
        enabled = value != 0;
        return ESP_OK;
    }

    esp_err_t persistWifiEnabled(bool enabled) const
    {
        nvs_handle_t handle = 0;
        esp_err_t result = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &handle);
        if (result != ESP_OK) {
            return result;
        }
        result = nvs_set_i32(handle, WIFI_NVS_ENABLED_KEY, enabled ? 1 : 0);
        if (result == ESP_OK) {
            result = nvs_commit(handle);
        }
        nvs_close(handle);
        return result;
    }

    esp_err_t applyWifiEnabledState(bool enabled)
    {
        if (enabled) {
            if (!_wifi_started.load()) {
                esp_err_t result = esp_wifi_set_mode(WIFI_MODE_STA);
                if (result != ESP_OK) {
                    return result;
                }
                result = esp_wifi_start();
                if (result != ESP_OK) {
                    return result;
                }
                _wifi_started.store(true);
            }
            _wifi_reconnect_requested.store(true);
            return ESP_OK;
        }

        _wifi_reconnect_requested.store(false);
        _wifi_event_connected.store(false);
        (void)esp_wifi_scan_stop();
        (void)esp_wifi_disconnect();
        if (!_wifi_started.load()) {
            return ESP_OK;
        }

        const esp_err_t result = esp_wifi_stop();
        if (result == ESP_OK || result == ESP_ERR_WIFI_NOT_STARTED) {
            _wifi_started.store(false);
            return ESP_OK;
        }
        return result;
    }

    void serviceWifiReconnect()
    {
        if (!_wifi_enabled.load() || !_wifi_started.load() ||
                _manual_wifi_configuration.load() ||
                !_wifi_reconnect_requested.exchange(false)) {
            return;
        }

        const esp_err_t result = esp_wifi_connect();
        if (result == ESP_OK) {
            _last_wifi_connect_error = ESP_OK;
            return;
        }

        if (_last_wifi_connect_error != result) {
            ESP_LOGW(TAG, "Wi-Fi reconnect request failed: %s", esp_err_to_name(result));
            _last_wifi_connect_error = result;
        }
        if (result != ESP_ERR_WIFI_SSID) {
            _wifi_reconnect_requested.store(true);
        }
    }

    /* Creates the battery ring on the system layer if it does not exist yet.
     * Must be called with the LVGL lock held. Returns false and leaves the
     * pointer null if LVGL has no display yet. */
    bool ensureBatteryRing()
    {
        if (_battery_ring != nullptr) {
            return true;
        }
        lv_obj_t *layer = lv_layer_sys();
        if (layer == nullptr) {
            return false;
        }
        lv_obj_t *arc = lv_arc_create(layer);
        if (arc == nullptr) {
            return false;
        }
        lv_obj_set_size(arc, BATTERY_RING_SIZE, BATTERY_RING_SIZE);
        lv_obj_center(arc);
        lv_arc_set_rotation(arc, 270);
        lv_arc_set_bg_angles(arc, 0, 360);
        lv_arc_set_range(arc, 0, 100);
        lv_arc_set_value(arc, 0);
        lv_obj_remove_style(arc, nullptr, LV_PART_KNOB);
        lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(arc, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_arc_width(arc, BATTERY_RING_STROKE, LV_PART_MAIN);
        lv_obj_set_style_arc_width(arc, BATTERY_RING_STROKE, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(arc, lv_color_hex(BATTERY_RING_TRACK), LV_PART_MAIN);
        lv_obj_set_style_arc_opa(arc, BATTERY_RING_OPA, LV_PART_MAIN);
        /* Only the two strokes may paint: a theme background on the main part
         * would fill a 464 px disc over the entire UI. */
        lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_arc_color(arc, lv_color_hex(BATTERY_RING_OK), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(arc, BATTERY_RING_OPA, LV_PART_INDICATOR);
        _battery_ring = arc;
        _battery_ring_stale = true;
        ESP_LOGI(TAG, "Battery ring created (%d px, %d px stroke)", BATTERY_RING_SIZE, BATTERY_RING_STROKE);
        return true;
    }

    /* ---- notification flash ------------------------------------------- */
    /* The timer alert pulses the ring from its own blink timer, so that the
     * arc outside the digits and this outermost stroke dim on the same frame.
     * Driving it from a second timer here put the two on independent phases:
     * each drifted by however late it was created and by however often it was
     * skipped while a finger was down, and the pulse read as a sweep from the
     * middle of the screen outwards instead of one simultaneous dim. */
public:
    void setBatteryRingPulse(bool dim)
    {
        if (!_running.load() || !brookesia::screen_wake::is_screen_on()) {
            return;
        }
        if (!ensureBatteryRing()) {
            return;
        }
        if (!_battery_ring_pulse_owned) {
            /* Take the ring from the notification pulse: two writers animating
             * the same stroke would simply fight. */
            _battery_ring_pulse_owned = true;
            stopBatteryFlash();
        }
        /* Ease from wherever the ring is toward the new level, so the pulse
         * breathes instead of blinking. */
        animate_battery_ring_opa(_battery_ring,
                                 lv_obj_get_style_arc_opa(_battery_ring, LV_PART_INDICATOR),
                                 dim ? BATTERY_RING_PULSE_DIM : static_cast<lv_opa_t>(LV_OPA_COVER),
                                 BATTERY_ALERT_EASE_MS, 0, 1, nullptr);
    }

    void clearBatteryRingPulse()
    {
        if (!_battery_ring_pulse_owned) {
            return;
        }
        _battery_ring_pulse_owned = false;
        if (_battery_ring != nullptr) {
            lv_anim_delete(_battery_ring, battery_ring_opa_anim_cb);
            lv_obj_set_style_arc_opa(_battery_ring, BATTERY_RING_OPA, LV_PART_INDICATOR);
        }
    }

private:
    void stopBatteryFlash()
    {
        if (_battery_ring != nullptr) {
            lv_anim_delete(_battery_ring, battery_ring_opa_anim_cb);
            lv_obj_set_style_arc_opa(_battery_ring, BATTERY_RING_OPA, LV_PART_INDICATOR);
        }
    }

    /* percent < 0 means "no battery to report". Must be called with the LVGL
     * lock held. Nothing is redrawn while the panel is dark: the ring is only
     * ever seen when lit, and repainting it dark was pure waste. */
    void setBatteryRing(int percent, bool charging)
    {
        if (!ensureBatteryRing()) {
            return;
        }
        if (!brookesia::screen_wake::is_screen_on()) {
            _battery_ring_stale = true;
            return;
        }
        if (!_battery_ring_stale && percent == _battery_ring_percent &&
                charging == _battery_ring_charging) {
            return;
        }
        const int value = percent < 0 ? 0 : std::min(percent, 100);
        const uint32_t color = charging
                               ? BATTERY_RING_CHARGING
                               : (value <= 15 ? BATTERY_RING_LOW : BATTERY_RING_OK);
        lv_arc_set_value(_battery_ring, value);
        lv_obj_set_style_arc_color(_battery_ring, lv_color_hex(color), LV_PART_INDICATOR);
        _battery_ring_percent = percent;
        _battery_ring_charging = charging;
        _battery_ring_stale = false;
        ESP_LOGI(TAG, "Battery ring -> %d%% (%s)", value, charging ? "charging" : "discharging");
    }

    void delBatteryRing()
    {
        /* Deleting the ring also deletes any pulse animation on it. */
        if (_battery_ring != nullptr) {
            lv_obj_delete(_battery_ring);
            _battery_ring = nullptr;
        }
        _battery_ring_stale = true;
    }

    void updateStatusBar(const Snapshot &snapshot)
    {
        if (_status_bar == nullptr || !_running.load()) {
            return;
        }

        // This monitor task does not own the LVGL lock (or the Wi-Fi mutex) on
        // entry.  Wait until the LVGL worker completes its current frame rather
        // than emitting a timeout every refresh cycle during an expensive draw.
        // stop() is not called from an LVGL callback in this firmware.
        auto &gui_lock = esp_brookesia::gui::LvLock::getInstance();
        if (!gui_lock.lock(-1)) {
            return;
        }
        if (!_running.load()) {
            gui_lock.unlock();
            return;
        }

        /* The bar no longer carries a battery icon or percentage: the ring on the
         * system layer shows it over every screen. Calling the bar's battery
         * helpers here would just log "No battery label" every refresh. */
        setBatteryRing(
            (!snapshot.battery_valid || !snapshot.battery_present)
                ? -1 : snapshot.battery_percent,
            snapshot.charging);

        StatusBar::WifiState wifi_state = StatusBar::WifiState::DISCONNECTED;
        if (snapshot.wifi_connected) {
            if (snapshot.wifi_rssi >= -55) {
                wifi_state = StatusBar::WifiState::SIGNAL_3;
            } else if (snapshot.wifi_rssi >= -70) {
                wifi_state = StatusBar::WifiState::SIGNAL_2;
            } else {
                wifi_state = StatusBar::WifiState::SIGNAL_1;
            }
        }
        _status_bar->setWifiIconState(wifi_state);
        gui_lock.unlock();
    }

    void unregisterEventHandlers()
    {
        if (_wifi_event_instance != nullptr) {
            esp_event_handler_instance_unregister(
                WIFI_EVENT, ESP_EVENT_ANY_ID, _wifi_event_instance
            );
            _wifi_event_instance = nullptr;
        }
        if (_ip_event_instance != nullptr) {
            esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, _ip_event_instance);
            _ip_event_instance = nullptr;
        }
    }

    void cleanupDevice()
    {
        if (_pmu_device != nullptr) {
            i2c_master_bus_rm_device(_pmu_device);
            _pmu_device = nullptr;
        }
    }

    StatusBar *_status_bar = nullptr;
    /* Battery ring on the system layer; owned by the monitor task. */
    lv_obj_t *_battery_ring = nullptr;
    int _battery_ring_percent = -1;
    bool _battery_ring_charging = false;
    bool _battery_ring_stale = true;
    bool _battery_ring_pulse_owned = false;
    i2c_master_dev_handle_t _pmu_device = nullptr;
    esp_event_handler_instance_t _wifi_event_instance = nullptr;
    esp_event_handler_instance_t _ip_event_instance = nullptr;
    SemaphoreHandle_t _api_mutex = nullptr;
    SemaphoreHandle_t _wifi_mutex = nullptr;
    std::atomic<TaskHandle_t> _task = nullptr;
    std::atomic<bool> _running = false;
    std::atomic<bool> _wifi_enabled = false;
    std::atomic<bool> _wifi_started = false;
    /* Reasons currently needing the radio; empty means Wi-Fi is powered down. */
    char _wifi_holds[4][16] = {};
    int _wifi_hold_count = 0;
    std::atomic<bool> _wifi_event_connected = false;
    std::atomic<bool> _wifi_reconnect_requested = false;
    std::atomic<bool> _manual_wifi_configuration = false;
    uint32_t _refresh_period_ms = 1000;
    esp_err_t _last_battery_error = ESP_OK;
    esp_err_t _last_pmu_init_error = ESP_OK;
    esp_err_t _last_wifi_start_error = ESP_OK;
    esp_err_t _last_wifi_connect_error = ESP_OK;
    unsigned _battery_error_streak = 0;
    unsigned _pmu_retry_countdown = 0;

    portMUX_TYPE _snapshot_lock = portMUX_INITIALIZER_UNLOCKED;
    Snapshot _snapshot = {};

    /* Discharge-rate window. Only touched by the monitor task. */
    battery_estimate_t _battery_estimate = {};
    bool _battery_estimate_initialized = false;
    int _last_runtime_status = -1;
    int _last_runtime_minutes = -2;
};

Monitor &monitor()
{
    static Monitor instance;
    return instance;
}

} // namespace

void dump_pmu_registers()
{
    const i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == nullptr) {
        ESP_LOGW(TAG, "PMU dump: no I2C bus");
        return;
    }

    /* A second device handle, not the monitor's: the dump runs from the power
     * log task and the I2C master driver serialises transactions on the bus. */
    const i2c_device_config_t device_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AXP2101_I2C_ADDRESS,
        .scl_speed_hz = AXP2101_I2C_SPEED_HZ,
        .scl_wait_us = 0,
        .flags = {},
    };
    i2c_master_dev_handle_t dev = nullptr;
    if (i2c_master_bus_add_device(bus, &device_config, &dev) != ESP_OK || dev == nullptr) {
        ESP_LOGW(TAG, "PMU dump: add_device failed");
        return;
    }

    ESP_LOGI(TAG, "PMU dump 0x%02X regs 0x00-0xFF", AXP2101_I2C_ADDRESS);
    char line[3 * 16 + 8];
    for (int base = 0; base < 0x100; base += 16) {
        int used = snprintf(line, sizeof(line), "%02X:", base);
        for (int i = 0; i < 16; ++i) {
            const uint8_t reg = static_cast<uint8_t>(base + i);
            uint8_t val = 0;
            const esp_err_t rc = i2c_master_transmit_receive(dev, &reg, 1, &val, 1, 100);
            char cell[5];
            if (rc == ESP_OK) {
                snprintf(cell, sizeof(cell), " %02X", val);
            } else {
                snprintf(cell, sizeof(cell), " --");
            }
            used += snprintf(line + used, sizeof(line) - used, "%s", cell);
        }
        ESP_LOGI(TAG, "%s", line);
    }
    i2c_master_bus_rm_device(dev);

    /* TCA9554 IO expander: output register 0x01 shows which board enables the
     * BSP drives high (panel/touch reset and codec lines live there). */
    const i2c_device_config_t expander_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x20,
        .scl_speed_hz = AXP2101_I2C_SPEED_HZ,
        .scl_wait_us = 0,
        .flags = {},
    };
    i2c_master_dev_handle_t expander = nullptr;
    if (i2c_master_bus_add_device(bus, &expander_config, &expander) == ESP_OK &&
            expander != nullptr) {
        uint8_t regs[4] = {};
        for (int r = 0; r < 4; ++r) {
            const uint8_t reg = static_cast<uint8_t>(r);
            uint8_t val = 0;
            if (i2c_master_transmit_receive(expander, &reg, 1, &val, 1, 100) == ESP_OK) {
                regs[r] = val;
            }
        }
        ESP_LOGI(TAG, "IO expander 0x20: in=%02X out=%02X pol=%02X cfg=%02X",
                 regs[0], regs[1], regs[2], regs[3]);
        i2c_master_bus_rm_device(expander);
    } else {
        ESP_LOGW(TAG, "IO expander 0x20 not present");
    }

    /* The NS4150B PA hangs off VCC3V3 and is enabled by this pin; a high level
     * while dark would be a real, fixable load. */
    ESP_LOGI(TAG, "PMU dump end; PA GPIO%d level=%d",
             static_cast<int>(BSP_POWER_AMP_IO), gpio_get_level(BSP_POWER_AMP_IO));
}

esp_err_t start(StatusBar *status_bar, uint32_t refresh_period_ms)
{
    return monitor().start(status_bar, refresh_period_ms);
}

esp_err_t stop()
{
    return monitor().stop();
}

bool get_snapshot(Snapshot &snapshot)
{
    return monitor().getSnapshot(snapshot);
}

void flash_battery_ring(uint8_t pulses)
{
    monitor().flashBatteryRing(pulses);
}

void set_battery_ring_pulse(bool dim)
{
    monitor().setBatteryRingPulse(dim);
}

void clear_battery_ring_pulse()
{
    monitor().clearBatteryRingPulse();
}

esp_err_t set_wifi_enabled(bool enabled)
{
    return monitor().setWifiEnabled(enabled);
}

esp_err_t connect_wifi(const wifi_config_t &config)
{
    return monitor().connectWifi(config);
}

esp_err_t request_wifi_connect()
{
    return monitor().requestWifiConnect();
}

esp_err_t wifi_hold(const char *reason)
{
    return monitor().wifiHold(reason);
}

esp_err_t wifi_release(const char *reason)
{
    return monitor().wifiRelease(reason);
}

} // namespace brookesia::system_status
