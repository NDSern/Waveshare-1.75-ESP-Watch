/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#include "esp_err.h"
#include "lvgl.h"

/**
 * @brief Start the optional, low-overhead display performance logger.
 *
 * The implementation is compiled to a no-op when
 * CONFIG_BROOKESIA_DISPLAY_PERF_LOG is disabled.
 */
esp_err_t display_perf_monitor_start(lv_display_t *display);

/**
 * @brief Pause the report timer while the panel is dark and resume on wake.
 *
 * The 2 s report is pure overhead while nothing renders; the adapter's FPS
 * hooks stay registered but do nothing because the refresh timer is paused.
 */
void display_perf_monitor_set_dark(bool dark);
