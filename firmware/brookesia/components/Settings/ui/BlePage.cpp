/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "BlePage.hpp"

#include "../Settings.hpp"
#include "SettingsUI.hpp"
#include "ble_time_svc.hpp"
#include "esp_log.h"

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:BlePage"
#include "esp_lib_utils.h"

LV_IMG_DECLARE(BLE);

namespace esp_brookesia::apps {

namespace {

/* How long a status refresh may take. The values come from cached flags, so
 * this is a plain read, not a stack query. */
constexpr uint32_t STATUS_PERIOD_MS = 500;

/* The value label of an add_info_row is its last child (see PowerPage). */
lv_obj_t *getValueLabel(lv_obj_t *row)
{
    if (row == nullptr) {
        return nullptr;
    }
    const uint32_t child_count = lv_obj_get_child_count(row);
    return child_count > 0 ? lv_obj_get_child(row, static_cast<int32_t>(child_count - 1)) : nullptr;
}

} // namespace

BlePage *BlePage::_instance = nullptr;

BlePage *BlePage::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new BlePage(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

BlePage::BlePage(bool use_status_bar, bool use_navigation_bar)
    : App("Bluetooth", nullptr, true, use_status_bar, use_navigation_bar)
{
}

BlePage::~BlePage()
{
}

bool BlePage::run()
{
    ESP_UTILS_LOGD("BlePage Run");
    if (page_root != nullptr) {
        close();
    }
    lv_obj_clean(lv_screen_active());

    page_root = settings_ui::create_page(lv_screen_active());
    settings_ui::create_header(page_root, "Bluetooth", [](lv_event_t *event) {
        (void)event;
        lv_async_call([](void *param) {
            (void)param;
            Settings::requestInstance()->showRootPage();
        }, nullptr);
    });

    settings_ui::init_list_styles(style_list, style_row, style_section, style_pressed);
    list = settings_ui::create_content_list(page_root);
    lv_obj_add_style(list, &style_list, LV_PART_MAIN);

    settings_ui::add_section(list, "Radio", style_section);

    lv_obj_t *radio_row = lv_list_add_button(list, &BLE, "Bluetooth");
    lv_obj_add_style(radio_row, &style_row, LV_PART_MAIN);
    settings_ui::use_ellipsis_for_button_label(radio_row);
    lv_obj_remove_flag(radio_row, LV_OBJ_FLAG_CLICKABLE);

    radio_switch = lv_switch_create(radio_row);
    lv_obj_set_size(radio_switch, 54, 30);
    if (ble_time_svc_is_advertising()) {
        lv_obj_add_state(radio_switch, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(radio_switch, [](lv_event_t *event) {
        lv_obj_t *sw = static_cast<lv_obj_t *>(lv_event_get_target(event));
        const bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
        ble_time_svc_set_advertising(on);
        auto *page = BlePage::requestInstance();
        if (page != nullptr) {
            page->refreshStatus();
        }
    }, LV_EVENT_VALUE_CHANGED, nullptr);

    settings_ui::add_section(list, "Status", style_section);
    state_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "State", "--", style_row)
    );
    bond_value = getValueLabel(
        settings_ui::add_info_row(list, nullptr, "Paired phone", "--", style_row)
    );

    settings_ui::add_section(list, "Pairing", style_section);
    forget_button = lv_list_add_button(list, nullptr, "Forget phone");
    lv_obj_add_style(forget_button, &style_row, LV_PART_MAIN);
    settings_ui::use_ellipsis_for_button_label(forget_button);
    lv_obj_add_event_cb(forget_button, [](lv_event_t *event) {
        (void)event;
        ble_time_svc_forget_bonds();
        auto *page = BlePage::requestInstance();
        if (page != nullptr) {
            page->refreshStatus();
        }
    }, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *hint = lv_list_add_text(list, "Pair from the companion app");
    lv_obj_add_style(hint, &style_section, LV_PART_MAIN);

    refreshStatus();
    status_timer = lv_timer_create(statusTimerCallback, STATUS_PERIOD_MS, this);
    return status_timer != nullptr;
}

bool BlePage::back()
{
    ESP_UTILS_LOGD("BlePage Back");
    Settings::requestInstance()->showRootPage();
    return true;
}

bool BlePage::close()
{
    ESP_UTILS_LOGD("BlePage Close");
    if (status_timer != nullptr) {
        lv_timer_delete(status_timer);
        status_timer = nullptr;
    }
    if (page_root != nullptr) {
        lv_obj_delete(page_root);
        page_root = nullptr;
        list = nullptr;
        state_value = nullptr;
        bond_value = nullptr;
        radio_switch = nullptr;
        forget_button = nullptr;
        settings_ui::reset_list_styles(style_list, style_row, style_section, style_pressed);
    }
    return true;
}

void BlePage::statusTimerCallback(lv_timer_t *timer)
{
    auto *page = static_cast<BlePage *>(lv_timer_get_user_data(timer));
    if (page != nullptr) {
        page->refreshStatus();
    }
}

void BlePage::refreshStatus()
{
    if (state_value == nullptr || bond_value == nullptr) {
        return;
    }

    const bool advertising = ble_time_svc_is_advertising();
    const bool connected = ble_time_svc_is_connected();

    /* Keep the switch honest when the state was changed from quick settings. */
    if (radio_switch != nullptr) {
        if (advertising && !lv_obj_has_state(radio_switch, LV_STATE_CHECKED)) {
            lv_obj_add_state(radio_switch, LV_STATE_CHECKED);
        } else if (!advertising && lv_obj_has_state(radio_switch, LV_STATE_CHECKED)) {
            lv_obj_remove_state(radio_switch, LV_STATE_CHECKED);
        }
    }

    if (!advertising) {
        lv_label_set_text(state_value, "Off");
        lv_obj_set_style_text_color(state_value, lv_color_hex(settings_ui::COLOR_SECONDARY_TEXT), LV_PART_MAIN);
    } else if (connected) {
        lv_label_set_text(state_value, "Connected");
        lv_obj_set_style_text_color(state_value, lv_color_hex(settings_ui::COLOR_ACCENT), LV_PART_MAIN);
    } else {
        lv_label_set_text(state_value, "Discoverable");
        lv_obj_set_style_text_color(state_value, lv_color_hex(settings_ui::COLOR_PRIMARY_TEXT), LV_PART_MAIN);
    }

    lv_label_set_text(bond_value, ble_time_svc_has_bond() ? "Yes" : "No");

    /* Nothing to forget with no bond, and forgetting while off would look
     * inert. */
    if (forget_button != nullptr) {
        if (ble_time_svc_has_bond() && advertising) {
            lv_obj_add_flag(forget_button, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_state(forget_button, LV_STATE_DISABLED);
        } else {
            lv_obj_remove_flag(forget_button, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_state(forget_button, LV_STATE_DISABLED);
        }
    }
}

} // namespace esp_brookesia::apps
