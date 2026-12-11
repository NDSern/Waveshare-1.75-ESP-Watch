/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "esp_brookesia.hpp"
#include "lvgl.h"

namespace esp_brookesia::apps {

class TimePage : public systems::phone::App {
public:
    static TimePage *requestInstance(bool use_status_bar = false, bool use_navigation_bar = false);

    TimePage(bool use_status_bar, bool use_navigation_bar);
    ~TimePage() override;

    bool run() override;
    bool back() override;
    bool close() override;

private:
    static TimePage *_instance;

    static void refreshTimerCallback(lv_timer_t *timer);
    static void adjustCallback(lv_event_t *event);
    lv_obj_t *create_step_button(lv_obj_t *parent, const char *symbol, int delta);
    void refreshValues();
    void applyOffset(int delta_hours);

    lv_obj_t *page_root = nullptr;
    lv_obj_t *list = nullptr;
    lv_obj_t *time_value = nullptr;
    lv_obj_t *date_value = nullptr;
    lv_obj_t *offset_value = nullptr;
    lv_obj_t *source_value = nullptr;
    lv_timer_t *refresh_timer = nullptr;

    lv_style_t style_list = {};
    lv_style_t style_row = {};
    lv_style_t style_section = {};
    lv_style_t style_pressed = {};
};

} // namespace esp_brookesia::apps