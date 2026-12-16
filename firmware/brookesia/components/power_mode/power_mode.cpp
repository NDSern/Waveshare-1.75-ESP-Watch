/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

#include "power_mode.h"

#include "esp_log.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <atomic>

namespace {

constexpr char TAG[] = "power_mode";

esp_pm_lock_handle_t s_cpu_lock = nullptr;
esp_pm_lock_handle_t s_sleep_lock = nullptr;
bool s_locks_ready = false;
int s_demand_count = 0;
/* The demand count is changed from the LVGL task (main.cpp) and, since audio
 * and recording claim it themselves, from their worker tasks too. A mutex, not
 * a spinlock: the count change and the PM lock call it decides must happen as
 * one step, or a release from one task can run before the matching acquire
 * from another and leave the locks held with the count at zero. The PM calls
 * and the log line may block, which a critical section does not allow. */
StaticSemaphore_t s_mutex_buf;
SemaphoreHandle_t s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_buf);
std::atomic<int> s_background_count{0};

/* 0 = not created, 1 = being created, 2 = done. Claims can now arrive from
 * more than one task, so creation must happen exactly once. */
std::atomic<int> s_locks_state{0};

void ensure_locks()
{
    int state = s_locks_state.load();
    if (state == 2) {
        return;
    }
    if (state == 0 && s_locks_state.compare_exchange_strong(state, 1)) {
        // Two separate locks: frequency and light sleep are independent
        // policies, and a demanding app wants both. (ESP-IDF already keeps
        // light sleep off while a CPU_FREQ_MAX lock is held, so the second
        // lock is belt and braces.)
        if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "app_cpu", &s_cpu_lock) != ESP_OK) {
            s_cpu_lock = nullptr;
        }
        if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "app_awake", &s_sleep_lock) != ESP_OK) {
            s_sleep_lock = nullptr;
        }
        s_locks_ready = (s_cpu_lock != nullptr || s_sleep_lock != nullptr);
        s_locks_state.store(2);
        return;
    }
    while (s_locks_state.load() != 2) {
        vTaskDelay(1);
    }
}

}  // namespace

void power_mode_demanding(bool demanding)
{
    ensure_locks();
    if (!s_locks_ready) {
        return;
    }

    /* Decide and act under one mutex (see s_mutex). */
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool acquire = false;
    bool release = false;
    if (demanding) {
        acquire = (s_demand_count == 0);
        ++s_demand_count;
    } else if (s_demand_count > 0) {
        --s_demand_count;
        release = (s_demand_count == 0);
    }

    if (acquire) {
        if (s_cpu_lock != nullptr) {
            esp_pm_lock_acquire(s_cpu_lock);
        }
        if (s_sleep_lock != nullptr) {
            esp_pm_lock_acquire(s_sleep_lock);
        }
        ESP_LOGI(TAG, "demand on: 240 MHz, light sleep held off");
    } else if (release) {
        if (s_cpu_lock != nullptr) {
            esp_pm_lock_release(s_cpu_lock);
        }
        if (s_sleep_lock != nullptr) {
            esp_pm_lock_release(s_sleep_lock);
        }
        ESP_LOGI(TAG, "demand off: back to 80 MHz + light sleep");
    }
    xSemaphoreGive(s_mutex);
}

void power_mode_background(bool active)
{
    if (active) {
        s_background_count.fetch_add(1);
        power_mode_demanding(true);
        return;
    }
    int current = s_background_count.load();
    while (current > 0 && !s_background_count.compare_exchange_weak(current, current - 1)) {
    }
    if (current > 0) {
        power_mode_demanding(false);
    }
}

bool power_mode_background_active(void)
{
    return s_background_count.load() > 0;
}
