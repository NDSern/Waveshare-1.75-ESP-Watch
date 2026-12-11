/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "esp_brookesia.hpp"
#include "lvgl.h"

namespace esp_brookesia::apps {

/* Bluetooth connection page.
 *
 * The watch is the BLE peripheral, so the phone drives connections: this page
 * exposes discoverability, live link state, and the bond. It cannot press
 * "connect" on the phone's behalf, and does not pretend to. */
class BlePage : public systems::phone::App {
public:
    static BlePage *requestInstance(bool use_status_bar = false, bool use_navigation_bar = false);

    BlePage(bool use_status_bar, bool use_navigation_bar);
    ~BlePage() override;

    bool run() override;
    bool back() override;
    bool close() override;

private:
    static BlePage *_instance;

    static void statusTimerCallback(lv_timer_t *timer);
    void refreshStatus();

    lv_obj_t *page_root = nullptr;
    lv_obj_t *list = nullptr;
    lv_obj_t *state_value = nullptr;
    lv_obj_t *bond_value = nullptr;
    lv_obj_t *radio_switch = nullptr;
    lv_obj_t *forget_button = nullptr;
    lv_timer_t *status_timer = nullptr;

    lv_style_t style_list = {};
    lv_style_t style_row = {};
    lv_style_t style_section = {};
    lv_style_t style_pressed = {};
};

} // namespace esp_brookesia::apps
