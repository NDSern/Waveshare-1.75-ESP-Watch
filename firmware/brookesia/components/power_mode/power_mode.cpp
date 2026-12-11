/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

#include "power_mode.h"

#include "esp_log.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"

namespace {

constexpr char TAG[] = "power_mode";

esp_pm_lock_handle_t s_cpu_lock = nullptr;
esp_pm_lock_handle_t s_sleep_lock = nullptr;
bool s_locks_ready = false;
int s_demand_count = 0;

void ensure_locks()
{
    if (s_locks_ready) {
        return;
    }
    // Two separate locks: frequency and light sleep are independent policies,
    // and a demanding app wants both.
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "app_cpu", &s_cpu_lock) != ESP_OK) {
        s_cpu_lock = nullptr;
    }
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "app_awake", &s_sleep_lock) != ESP_OK) {
        s_sleep_lock = nullptr;
    }
    s_locks_ready = (s_cpu_lock != nullptr || s_sleep_lock != nullptr);
}

}  // namespace

void power_mode_demanding(bool demanding)
{
    ensure_locks();
    if (!s_locks_ready) {
        return;
    }

    if (demanding) {
        if (s_demand_count == 0) {
            if (s_cpu_lock != nullptr) {
                esp_pm_lock_acquire(s_cpu_lock);
            }
            if (s_sleep_lock != nullptr) {
                esp_pm_lock_acquire(s_sleep_lock);
            }
            ESP_LOGI(TAG, "demand on: 240 MHz, light sleep held off");
        }
        ++s_demand_count;
        return;
    }

    if (s_demand_count == 0) {
        return;  // released more often than acquired; ignore
    }
    --s_demand_count;
    if (s_demand_count == 0) {
        if (s_cpu_lock != nullptr) {
            esp_pm_lock_release(s_cpu_lock);
        }
        if (s_sleep_lock != nullptr) {
            esp_pm_lock_release(s_sleep_lock);
        }
        ESP_LOGI(TAG, "demand off: back to 80 MHz + light sleep");
    }
}