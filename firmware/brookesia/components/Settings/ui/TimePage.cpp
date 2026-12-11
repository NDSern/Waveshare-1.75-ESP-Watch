/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "TimePage.hpp"

#include <cstdint>
#include <cstring>
#include <ctime>

#include "../Settings.hpp"
#include "SettingsUI.hpp"
#include "time_service.hpp"

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:TimePage"
#include "esp_lib_utils.h"

namespace esp_brookesia::apps {

namespace {

lv_obj_t *getValueLabel(lv_obj_t *row)
{
    if (row == nullptr) {
        return nullptr;
    }
    const uint32_t child_count = lv_obj_get_child_count(row);
    return child_count > 0 ? lv_obj_get_child(row, static_cast<int32_t>(child_count - 1)) : nullptr;
}

const char *sourceText()
{
    const char *source = brookesia::time_service::last_sync_source();
    if (source == nullptr || source[0] == '\0') {
        return "Waiting for sync";
    }
    if (strcmp(source, "rtc") == 0) {
        return "RTC";
    }
    if (strcmp(source, "sntp") == 0) {
        return "Wi-Fi SNTP";
    }
    if (strcmp(source, "ble") == 0) {
        return "Bluetooth";
    }
    return source;
}

} // namespace

lv_obj_t *TimePage::create_step_button(lv_obj_t *parent, const char *symbol, int delta)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, 56, 48);
    lv_obj_set_style_radius(button, 10, LV_PART_MAIN);
    lv_obj_set_style_border_width(button, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(button, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(settings_ui::COLOR_SURFACE_PRESSED), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(settings_ui::COLOR_ACCENT), LV_STATE_PRESSED);
    lv_obj_set_user_data(button, reinterpret_cast<void *>(static_cast<intptr_t>(delta)));
    lv_obj_add_event_cb(button, adjustCallback, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, symbol);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(settings_ui::COLOR_PRIMARY_TEXT), LV_PART_MAIN);
    lv_obj_center(label);
    return button;
}

TimePage *TimePage::_instance = nullptr;

TimePage *TimePage::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new TimePage(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

TimePage::TimePage(bool use_status_bar, bool use_navigation_bar)
    : App("Date & Time", nullptr, true, use_status_bar, use_navigation_bar)
{
}

TimePage::~TimePage()
{
}

bool TimePage::run()
{
    ESP_UTILS_LOGD("TimePage Run");
    if (page_root != nullptr) {
        close();
    }
    lv_obj_clean(lv_screen_active());

    page_root = settings_ui::create_page(lv_screen_active());
    settings_ui::create_header(page_root, "Date & Time", [](lv_event_t *event) {
        (void)event;
        lv_async_call([](void *param) {
            (void)param;
            Settings::requestInstance()->showRootPage();
        }, nullptr);
    });

    settings_ui::init_list_styles(style_list, style_row, style_section, style_pressed);
    list = settings_ui::create_content_list(page_root);
    lv_obj_add_style(list, &style_list, LV_PART_MAIN);

    settings_ui::add_section(list, "Clock", style_section);
    time_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Time", "--:--:--", style_row)
    );
    date_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Date", "----/--/--", style_row)
    );

    settings_ui::add_section(list, "Sync", style_section);
    source_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Source", "Waiting for sync", style_row)
    );

    settings_ui::add_section(list, "Timezone", style_section);
    lv_obj_t *offset_row = lv_list_add_button(list, nullptr, nullptr);
    if (offset_row != nullptr) {
        lv_obj_add_style(offset_row, &style_row, LV_PART_MAIN);
        lv_obj_clear_flag(offset_row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_flex_flow(offset_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(offset_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        create_step_button(offset_row, LV_SYMBOL_MINUS, -1);
        offset_value = lv_label_create(offset_row);
        lv_label_set_text(offset_value, "UTC+7");
        lv_obj_set_flex_grow(offset_value, 1);
        lv_obj_set_style_text_align(offset_value, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(offset_value, &lv_font_montserrat_24, LV_PART_MAIN);
        lv_obj_set_style_text_color(offset_value, lv_color_hex(settings_ui::COLOR_PRIMARY_TEXT), LV_PART_MAIN);
        create_step_button(offset_row, LV_SYMBOL_PLUS, 1);
    }

    refreshValues();
    refresh_timer = lv_timer_create(refreshTimerCallback, 1000, this);
    return refresh_timer != nullptr;
}

bool TimePage::back()
{
    ESP_UTILS_LOGD("TimePage Back");
    Settings::requestInstance()->showRootPage();
    return true;
}

bool TimePage::close()
{
    ESP_UTILS_LOGD("TimePage Close");
    if (refresh_timer != nullptr) {
        lv_timer_delete(refresh_timer);
        refresh_timer = nullptr;
    }
    if (page_root != nullptr) {
        lv_obj_delete(page_root);
        page_root = nullptr;
        list = nullptr;
        time_value = nullptr;
        date_value = nullptr;
        offset_value = nullptr;
        source_value = nullptr;
        settings_ui::reset_list_styles(style_list, style_row, style_section, style_pressed);
    }
    return true;
}

void TimePage::refreshTimerCallback(lv_timer_t *timer)
{
    auto *page = static_cast<TimePage *>(lv_timer_get_user_data(timer));
    if (page != nullptr) {
        page->refreshValues();
    }
}

void TimePage::adjustCallback(lv_event_t *event)
{
    if (event == nullptr) {
        return;
    }
    lv_obj_t *target = static_cast<lv_obj_t *>(lv_event_get_target(event));
    const int delta = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(target)));
    TimePage *page = TimePage::requestInstance();
    if (page != nullptr) {
        page->applyOffset(delta);
    }
}

void TimePage::applyOffset(int delta_hours)
{
    const int requested = brookesia::time_service::get_timezone_offset_hours() + delta_hours;
    if (requested < brookesia::time_service::MIN_TZ_OFFSET_HOURS ||
        requested > brookesia::time_service::MAX_TZ_OFFSET_HOURS) {
        return;
    }
    const esp_err_t err = brookesia::time_service::set_timezone_offset_hours(requested);
    if (err != ESP_OK) {
        ESP_UTILS_LOGW("Apply timezone failed: %s", esp_err_to_name(err));
    }
    refreshValues();
}

void TimePage::refreshValues()
{
    if (time_value == nullptr || date_value == nullptr || offset_value == nullptr ||
        source_value == nullptr) {
        return;
    }

    const time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);

    if (brookesia::time_service::is_time_valid()) {
        lv_label_set_text_fmt(time_value, "%02d:%02d:%02d", local.tm_hour, local.tm_min, local.tm_sec);
        lv_label_set_text_fmt(date_value, "%04d-%02d-%02d", local.tm_year + 1900, local.tm_mon + 1,
                              local.tm_mday);
    } else {
        lv_label_set_text(time_value, "--:--:--");
        lv_label_set_text(date_value, "----/--/--");
    }

    lv_label_set_text_fmt(offset_value, "UTC%+d", brookesia::time_service::get_timezone_offset_hours());
    lv_label_set_text(source_value, sourceText());
}

} // namespace esp_brookesia::apps