/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cstdio>
#include <ctime>

#include "lvgl.h"
#include "bsp/esp-bsp.h"
#include "esp_brookesia.hpp"
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:Clock"
#include "esp_lib_utils.h"
#include "time_service.hpp"
#include "system_status.hpp"
#include "screen_wake.hpp"
#include "ble_time_svc.hpp"
#include "app_router.h"
#include "esp_brookesia_app_squareline_demo.hpp"

LV_FONT_DECLARE(font_face_digits_120);
LV_FONT_DECLARE(font_face_text_32);
/* Notification text. Wider ranges than the face fonts: Latin-1 (so 28°C works),
 * Vietnamese, and the punctuation real notification bodies use. */
LV_FONT_DECLARE(font_notify_16);
LV_FONT_DECLARE(font_notify_20);

#define APP_NAME "Clock"

using namespace std;
using namespace esp_brookesia::gui;
using namespace esp_brookesia::systems;

/* Procedural clock dial, see ClockIcon.cpp. */
LV_IMG_DECLARE(img_app_clock);

namespace esp_brookesia::apps {

SquarelineDemo *SquarelineDemo::_instance = nullptr;
SquarelineDemo::NotifyDismissHandler SquarelineDemo::_dismiss_handler = nullptr;

void SquarelineDemo::set_notify_dismiss_handler(NotifyDismissHandler handler)
{
    _dismiss_handler = handler;
}

SquarelineDemo *SquarelineDemo::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new SquarelineDemo(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

SquarelineDemo::SquarelineDemo(bool use_status_bar, bool use_navigation_bar):
    App(APP_NAME, &img_app_clock, true, use_status_bar, use_navigation_bar)
{
}

SquarelineDemo::~SquarelineDemo()
{
}

namespace {
constexpr uint32_t ACCENT = 0x27C1A8;      // design-system accent
constexpr uint32_t SECONDARY = 0x8E8E93;   // secondary text
constexpr uint32_t TRACK = 0x1C1C1E;       // dim ring track
constexpr uint32_t LOW = 0xFF453A;         // battery <= 15 %
constexpr uint32_t CHARGING = 0x30D158;
constexpr uint32_t CARD = 0x141416;        // tile / panel card surface

// Round-screen safe content width, centred.
constexpr int PANEL_WIDTH = 300;
/* Touch targets: watchOS asks for 44 pt and Wear OS for 48 dp, about 7 mm. This
 * panel is 466 px across 44.5 mm (~10.5 px/mm), so 72 px is the floor. */
constexpr int TOUCH_MIN = 72;
/* Unread badge at 12 o'clock on the full face. */
constexpr int BADGE_W = 84;
constexpr int BADGE_H = 48;
constexpr int BADGE_Y = 46;
/* The list closes itself after this long without a touch; a short look (a new
 * card arriving on the face) gives way sooner. */
constexpr uint32_t NOTIF_LIST_IDLE_MS = 10000;
constexpr uint32_t NOTIF_SHORT_LOOK_MS = 6000;
}

static void update_time(lv_obj_t *time_label, lv_obj_t *date_label)
{
    if (!brookesia::time_service::is_time_valid()) {
        lv_label_set_text_static(time_label, "--:--");
        lv_label_set_text_static(date_label, "No time");
        return;
    }

    const time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);

    lv_label_set_text_fmt(time_label, "%02d:%02d", local.tm_hour, local.tm_min);

    /* "%a %d/%m" -> "Wed 02/12". Numbers avoid any locale dependency: the font
     * covers only 0x20-0x7E, so a localized month name would render as tofu. */
    char date[24] = {};
    strftime(date, sizeof(date), "%a %d/%m", &local);
    lv_label_set_text(date_label, date);
}

static const char *runtime_text(const brookesia::system_status::Snapshot &snap)
{
    static char buffer[20];

    switch (snap.battery_runtime_status) {
    case BATTERY_ESTIMATE_CHARGING:
        return "Charging";
    case BATTERY_ESTIMATE_NO_BATTERY:
        return "No battery";
    case BATTERY_ESTIMATE_WARMING:
    case BATTERY_ESTIMATE_NO_TREND:
        /* Nothing honest to show yet; the face stays uncluttered. */
        return "";
    case BATTERY_ESTIMATE_OK:
    default:
        break;
    }

    if (snap.battery_minutes_left < 0) {
        return "";
    }
    const int hours = snap.battery_minutes_left / 60;
    const int minutes = snap.battery_minutes_left % 60;
    if (hours > 0) {
        snprintf(buffer, sizeof(buffer), "%dh %02dm left", hours, minutes);
    } else {
        snprintf(buffer, sizeof(buffer), "%dm left", minutes);
    }
    return buffer;
}

static void update_status(lv_obj_t *label, lv_obj_t *runtime, lv_obj_t *wifi,
                          bool compact)
{
    brookesia::system_status::Snapshot snap;
    brookesia::system_status::get_snapshot(snap);

    /* Compact mode owns the lower two thirds of the face (the notification list
     * lives there), so these rows must not be revealed by a data tick. */
    if (compact) {
        if (runtime != nullptr) {
            lv_obj_add_flag(runtime, LV_OBJ_FLAG_HIDDEN);
        }
        if (wifi != nullptr) {
            lv_obj_add_flag(wifi, LV_OBJ_FLAG_HIDDEN);
        }
        if (label != nullptr) {
            lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    if (!snap.battery_valid || !snap.battery_present || snap.battery_percent < 0) {
        /* Say there is no battery instead of leaving the field blank, unless the
         * gauge is merely unreadable. The edge ring is drawn over every screen
         * by system_status, so the face no longer owns a battery arc. */
        const bool absent = snap.battery_valid && !snap.battery_present;
        lv_label_set_text_static(label, absent ? "No battery" : "");
        /* This branch runs after compact mode hid the row, so it has to unhide
         * it again: the text was being set on an invisible label. */
        lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
        if (runtime != nullptr) {
            lv_label_set_text_static(runtime, "");
        }
    } else {
        const int pct = snap.battery_percent;
        lv_label_set_text_fmt(label, "%d%%", pct);
        lv_obj_set_style_text_color(label, lv_color_hex(snap.charging ? CHARGING : SECONDARY), 0);
        lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
        if (runtime != nullptr) {
            const char *text = runtime_text(snap);
            lv_label_set_text_static(runtime, text);
            lv_obj_set_style_text_color(
                runtime,
                lv_color_hex(pct <= 15 && !snap.charging ? LOW : SECONDARY),
                LV_PART_MAIN);
            if (text[0] == '\0') {
                lv_obj_add_flag(runtime, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_remove_flag(runtime, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    if (wifi == nullptr) {
        return;
    }
    if (snap.wifi_connected) {
        lv_obj_remove_flag(wifi, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(wifi, LV_OBJ_FLAG_HIDDEN);
    }
}

static void face_tick_cb(lv_timer_t *timer)
{
    if (timer == nullptr) {
        return;
    }
    auto *self = static_cast<SquarelineDemo *>(lv_timer_get_user_data(timer));
    if (self == nullptr) {
        return;
    }
    /* The panel is off. Updating labels here would only dirty the display so
     * the LVGL pipeline renders frames into a panel nobody can see, which was
     * the 4% "swdraw" that never dropped while the screen was dark. Render once
     * on the transition back to lit instead. */
    const bool lit = brookesia::screen_wake::is_screen_on();
    static bool was_lit = true;
    if (!lit) {
        was_lit = false;
        return;
    }
    if (!was_lit) {
        was_lit = true;
        lv_obj_invalidate(lv_screen_active());
    }
    self->refresh();
}

// ---- overlay helpers ----

static lv_obj_t *make_panel(lv_obj_t *parent)
{
    lv_obj_t *panel = lv_obj_create(parent);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, lv_pct(100), lv_pct(100));
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    return panel;
}

static lv_obj_t *make_column(lv_obj_t *parent)
{
    lv_obj_t *col = lv_obj_create(parent);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, PANEL_WIDTH, LV_SIZE_CONTENT);
    lv_obj_center(col);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, 18, 0);
    return col;
}

/* The whole row is the target, not just the 40 px tall switch: a tap anywhere on
 * "Wi-Fi  [o ]" flips it, the way a watch quick-settings tile works. */
static void on_toggle_row_clicked(lv_event_t *event)
{
    auto *sw = static_cast<lv_obj_t *>(lv_event_get_user_data(event));
    if (sw == nullptr || lv_event_get_target(event) == sw) {
        return;
    }
    if (lv_obj_has_state(sw, LV_STATE_CHECKED)) {
        lv_obj_remove_state(sw, LV_STATE_CHECKED);
    } else {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
}

static lv_obj_t *add_toggle_row(lv_obj_t *parent, const char *text, lv_event_cb_t cb, void *user)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, PANEL_WIDTH, TOUCH_MIN);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *label = lv_label_create(row);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &font_face_text_32, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);

    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_size(sw, 72, 40);
    lv_obj_set_style_bg_color(sw, lv_color_hex(TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, lv_color_hex(ACCENT),
                              static_cast<lv_style_selector_t>(LV_PART_INDICATOR) | LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, user);
    lv_obj_add_event_cb(row, on_toggle_row_clicked, LV_EVENT_CLICKED, sw);
    return sw;
}

// ---- gesture handling ----

void SquarelineDemo::hide_panel(lv_obj_t *panel)
{
    if (panel != nullptr) {
        lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
    }
}

void SquarelineDemo::on_face_gesture(lv_event_t *event)
{
    auto *self = static_cast<SquarelineDemo *>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }

    switch (lv_indev_get_gesture_dir(lv_indev_active())) {
    case LV_DIR_TOP:  // swipe up -> app list
        if (self->getSystemContext() != nullptr) {
            self->getSystemContext()->sendNavigateEvent(systems::base::Manager::NavigateType::HOME);
        }
        break;
    case LV_DIR_BOTTOM:  // swipe down -> quick settings
        if (self->_qs_panel != nullptr) {
            self->refresh_overlays();
            lv_obj_remove_flag(self->_qs_panel, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(self->_qs_panel);
        }
        break;
    /* Horizontal swipes page between the clock and the notification list, the
     * way a watch face pages to its notification stack. Over a card the drag
     * belongs to the card (dismiss), so these only fire outside the cards. */
    case LV_DIR_LEFT:
        if (self->_notif_model_n > 0) {
            self->open_notification_list(false);
        }
        break;
    case LV_DIR_RIGHT:
        self->close_notification_list();
        break;
    default:
        break;
    }
}

void SquarelineDemo::on_panel_gesture(lv_event_t *event)
{
    auto *self = static_cast<SquarelineDemo *>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_TOP || dir == LV_DIR_BOTTOM) {
        hide_panel(static_cast<lv_obj_t *>(lv_event_get_target(event)));
    }
}

// ---- overlay actions ----

void SquarelineDemo::on_wifi_switch(lv_event_t *event)
{
    auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(event));
    const bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    const esp_err_t err = brookesia::system_status::set_wifi_enabled(on);
    if (err != ESP_OK) {
        ESP_UTILS_LOGW("Wi-Fi %s failed: %s", on ? "on" : "off", esp_err_to_name(err));
        if (on) {
            lv_obj_remove_state(sw, LV_STATE_CHECKED);
        } else {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        }
    }
}

void SquarelineDemo::on_ble_switch(lv_event_t *event)
{
    auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(event));
    const bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    const esp_err_t err = ble_time_svc_set_advertising(on);
    if (err != ESP_OK) {
        ESP_UTILS_LOGW("BLE %s failed: %s", on ? "on" : "off", esp_err_to_name(err));
        if (on) {
            lv_obj_remove_state(sw, LV_STATE_CHECKED);
        } else {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        }
    }
}

void SquarelineDemo::on_brightness_slider(lv_event_t *event)
{
    auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(event));
    bsp_display_brightness_set(static_cast<int>(lv_slider_get_value(slider)));
}

void SquarelineDemo::on_navwatch_click(lv_event_t *event)
{
    auto *self = static_cast<SquarelineDemo *>(lv_event_get_user_data(event));
    if (self != nullptr) {
        hide_panel(self->_qs_panel);
    }
    if (!app_router_open("NavWatch")) {
        ESP_UTILS_LOGW("NavWatch is not installed");
    }
}

// ---- overlay construction ----

void SquarelineDemo::build_quick_settings(lv_obj_t *screen)
{
    _qs_panel = make_panel(screen);
    lv_obj_t *col = make_column(_qs_panel);

    _brightness_slider = lv_slider_create(col);
    lv_obj_set_width(_brightness_slider, PANEL_WIDTH - 40);
    /* The default slider is a ~10 px line with a small knob: hard to land on
     * with a fingertip. A thick track plus a padded knob and an extended hit
     * area make it a ~72 px tall target. */
    lv_obj_set_height(_brightness_slider, 28);
    lv_obj_set_style_pad_all(_brightness_slider, 8, LV_PART_KNOB);
    lv_obj_set_ext_click_area(_brightness_slider, (TOUCH_MIN - 28) / 2);
    /* Floor matches screen_wake's MIN_BRIGHTNESS. It only accepts a lit value at
     * or above that, so a slider able to reach 5 would be silently overwritten
     * with the previous setting on the first dim -> lit cycle. */
    lv_slider_set_range(_brightness_slider, 20, 100);
    lv_slider_set_value(_brightness_slider, bsp_display_brightness_get(), LV_ANIM_OFF);
    lv_obj_set_style_bg_color(_brightness_slider, lv_color_hex(TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(_brightness_slider, lv_color_hex(ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(_brightness_slider, lv_color_hex(ACCENT), LV_PART_KNOB);
    lv_obj_add_event_cb(_brightness_slider, on_brightness_slider, LV_EVENT_VALUE_CHANGED, this);

    _wifi_switch = add_toggle_row(col, "Wi-Fi", on_wifi_switch, this);
    _ble_switch = add_toggle_row(col, "Bluetooth", on_ble_switch, this);

    lv_obj_t *button = lv_button_create(col);
    lv_obj_set_size(button, 220, TOUCH_MIN);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(ACCENT), 0);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, "NavWatch");
    lv_obj_set_style_text_font(label, &font_face_text_32, 0);
    lv_obj_set_style_text_color(label, lv_color_black(), 0);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, on_navwatch_click, LV_EVENT_CLICKED, this);

    lv_obj_add_event_cb(_qs_panel, on_panel_gesture, LV_EVENT_GESTURE, this);
    /* Tapping the empty part of the panel closes it. Without this a tap was
     * swallowed by the clickable panel and the only way out was a vertical
     * swipe, which is not how any other overlay on this watch closes. Child
     * widgets consume their own clicks, so this only fires on the backdrop. */
    lv_obj_add_event_cb(_qs_panel, [](lv_event_t *event) {
        hide_panel(static_cast<lv_obj_t *>(lv_event_get_target(event)));
    }, LV_EVENT_CLICKED, nullptr);
}

void SquarelineDemo::refresh_overlays(void)
{
    brookesia::system_status::Snapshot snap;
    brookesia::system_status::get_snapshot(snap);

    if (_wifi_switch != nullptr) {
        if (snap.wifi_enabled) {
            lv_obj_add_state(_wifi_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(_wifi_switch, LV_STATE_CHECKED);
        }
    }
    if (_ble_switch != nullptr) {
        if (ble_time_svc_is_advertising()) {
            lv_obj_add_state(_ble_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(_ble_switch, LV_STATE_CHECKED);
        }
    }
}

// ---- lifecycle ----

bool SquarelineDemo::run(void)
{
    ESP_UTILS_LOGD("Run");

    lv_obj_t *screen = lv_scr_act();
    lv_obj_set_style_bg_color(screen, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    // Swipe up -> app list, swipe down -> quick settings, swipe left -> tiles.
    lv_obj_add_event_cb(screen, on_face_gesture, LV_EVENT_GESTURE, this);

    /* The battery ring used to live here, hugging the face's round edge. It now
     * lives on lv_layer_sys() inside system_status so the same thin, subtle
     * ring shows over the launcher, every app and the face alike. */

    _time_label = lv_label_create(screen);
    lv_label_set_text_static(_time_label, "--:--");
    lv_obj_set_style_text_font(_time_label, &font_face_digits_120, LV_PART_MAIN);
    lv_obj_set_style_text_color(_time_label, lv_color_white(), LV_PART_MAIN);
    lv_obj_align(_time_label, LV_ALIGN_CENTER, 0, -10);
    /* In list mode the shrunken clock is the way back to the full face. */
    lv_obj_add_flag(_time_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(_time_label, 20);
    lv_obj_add_event_cb(_time_label, on_time_clicked, LV_EVENT_CLICKED, this);

    _date_label = lv_label_create(screen);
    lv_label_set_text_static(_date_label, "");
    lv_obj_set_style_text_font(_date_label, &font_face_text_32, LV_PART_MAIN);
    lv_obj_set_style_text_color(_date_label, lv_color_hex(ACCENT), LV_PART_MAIN);
    lv_obj_align_to(_date_label, _time_label, LV_ALIGN_OUT_TOP_MID, 0, -6);

    _battery_label = lv_label_create(screen);
    lv_label_set_text_static(_battery_label, "");
    lv_obj_set_style_text_font(_battery_label, &font_face_text_32, LV_PART_MAIN);
    lv_obj_set_style_text_color(_battery_label, lv_color_hex(SECONDARY), LV_PART_MAIN);
    lv_obj_align(_battery_label, LV_ALIGN_BOTTOM_MID, 0, -72);

    /* Projected runtime under the percentage. Reach at y ~ -40 is ~196 px from
     * the centre, well inside the 233 px bezel. Hidden whenever there is no
     * honest estimate, so the face stays clean rather than showing a guess. */
    _runtime_label = lv_label_create(screen);
    lv_label_set_text_static(_runtime_label, "");
    lv_obj_set_style_text_font(_runtime_label, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(_runtime_label, lv_color_hex(SECONDARY), LV_PART_MAIN);
    lv_obj_align(_runtime_label, LV_ALIGN_BOTTOM_MID, 0, -40);
    lv_obj_add_flag(_runtime_label, LV_OBJ_FLAG_HIDDEN);

    // Small accent dot above the battery: shown only while Wi-Fi is connected.
    _wifi_dot = lv_obj_create(screen);
    lv_obj_remove_style_all(_wifi_dot);
    lv_obj_set_size(_wifi_dot, 10, 10);
    lv_obj_set_style_radius(_wifi_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(_wifi_dot, lv_color_hex(ACCENT), 0);
    lv_obj_set_style_bg_opa(_wifi_dot, LV_OPA_COVER, 0);
    lv_obj_align(_wifi_dot, LV_ALIGN_BOTTOM_MID, 0, -120);
    lv_obj_add_flag(_wifi_dot, LV_OBJ_FLAG_HIDDEN);

    build_quick_settings(screen);
    /* Built after the clock rows so the cards draw above them. */
    build_notification_list(screen);

    build_notification_badge(screen);
    /* Cards the model has been holding while the face was closed. */
    render_model();
    /* The list can already be up when the face is reopened (it dismissed another
     * app), so a rebuilt face must come back in the right mode. */
    apply_compact();

    refresh();
    // Recorded by the core's resource recycler: deleted automatically on close.
    lv_timer_create(face_tick_cb, 1000, this);

    return true;
}

void SquarelineDemo::refresh(void)
{
    if (_time_label == nullptr || _date_label == nullptr || _battery_label == nullptr) {
        return;
    }
    /* The list is a detour, not a mode: after a quiet spell it hands the face
     * back to the full clock (faster after a short look nobody touched). */
    if (_list_open && lv_tick_elaps(_list_touch_ms) >= _list_idle_ms) {
        close_notification_list();
    }
    update_time(_time_label, _date_label);
    update_status(_battery_label, _runtime_label, _wifi_dot, _compact);
    refresh_overlays();
}

void SquarelineDemo::touch_list(void)
{
    _list_touch_ms = lv_tick_get();
    _list_idle_ms = NOTIF_LIST_IDLE_MS;
}

void SquarelineDemo::open_notification_list(bool short_look)
{
    if (_notif_model_n == 0) {
        return;
    }
    _list_open = true;
    _list_touch_ms = lv_tick_get();
    _list_idle_ms = short_look ? NOTIF_SHORT_LOOK_MS : NOTIF_LIST_IDLE_MS;
    if (_qs_panel != nullptr) {
        hide_panel(_qs_panel);
    }
    if (_notif_list != nullptr) {
        lv_obj_scroll_to_y(_notif_list, 0, LV_ANIM_OFF);
    }
    relayout_notifications();
}

void SquarelineDemo::close_notification_list(void)
{
    if (!_list_open) {
        return;
    }
    _list_open = false;
    relayout_notifications();
}

void SquarelineDemo::return_to_clock(void)
{
    hide_panel(_qs_panel);
    close_notification_list();
}

void SquarelineDemo::on_badge_clicked(lv_event_t *event)
{
    auto *self = static_cast<SquarelineDemo *>(lv_event_get_user_data(event));
    if (self != nullptr) {
        self->open_notification_list(false);
    }
}

void SquarelineDemo::on_time_clicked(lv_event_t *event)
{
    auto *self = static_cast<SquarelineDemo *>(lv_event_get_user_data(event));
    if (self != nullptr && self->_list_open) {
        self->close_notification_list();
    }
}

void SquarelineDemo::sync_badge(void)
{
    if (_notif_badge == nullptr) {
        return;
    }
    if (_notif_model_n > 0 && !_list_open) {
        lv_label_set_text_fmt(_notif_badge_label, "%u", static_cast<unsigned>(_notif_model_n));
        lv_obj_remove_flag(_notif_badge, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(_notif_badge, LV_OBJ_FLAG_HIDDEN);
    }
}

void SquarelineDemo::set_compact(bool compact)
{
    if (_compact == compact) {
        return;
    }
    _compact = compact;
    apply_compact();
}

void SquarelineDemo::apply_compact(void)
{
    if (_time_label == nullptr) {
        return;
    }

    /* Compact keeps the time readable at the top so the face is still recognisable
     * as a clock, and hands the rest of the circle to the notification list.
     * font_face_text_32 (31 px line) at y 22 occupies y 22-53, which leaves 9 px
     * above the list at y 62 while still being much larger than 20 px type. */
    if (_compact) {
        lv_obj_set_style_text_font(_time_label, &font_face_text_32, LV_PART_MAIN);
        lv_obj_align(_time_label, LV_ALIGN_TOP_MID, 0, 22);
        if (_date_label != nullptr) {
            lv_obj_add_flag(_date_label, LV_OBJ_FLAG_HIDDEN);
        }
        if (_battery_label != nullptr) {
            lv_obj_add_flag(_battery_label, LV_OBJ_FLAG_HIDDEN);
        }
        if (_runtime_label != nullptr) {
            lv_obj_add_flag(_runtime_label, LV_OBJ_FLAG_HIDDEN);
        }
        if (_wifi_dot != nullptr) {
            lv_obj_add_flag(_wifi_dot, LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        lv_obj_set_style_text_font(_time_label, &font_face_digits_120, LV_PART_MAIN);
        lv_obj_align(_time_label, LV_ALIGN_CENTER, 0, -10);
        if (_date_label != nullptr) {
            lv_obj_remove_flag(_date_label, LV_OBJ_FLAG_HIDDEN);
        }
        /* Battery/runtime/Wi-Fi are left to update_status(): it unhides what the
         * snapshot says should be visible and keeps the "No battery" case right. */
        refresh();
    }
    lv_obj_invalidate(lv_screen_active());
}

// ---- notification list ----
//
// The list is a child of the face's own screen, not of lv_layer_top(). That is
// what guarantees it can only ever be drawn on the face: the core hides this
// screen when another app comes forward, and pause() clears the cards, so
// leaving the face both hides and forgets them.

namespace {
/* Round-panel bounds. Bezel radius 233, battery ring inner edge 229:
 *   list 276 wide, at most 340 tall at y 62 -> worst corner 219.7, 9.3 px
 *   inside the ring. The chips sits below the list, at ~y416-432.
 * Compact clock occupies y 22-53, then the list, then the count chip. */
constexpr int NOTIF_LIST_W = 276;
constexpr int NOTIF_LIST_Y = 62;
/* Cap, not a fixed size: the list wraps its cards and only scrolls once they no
 * longer fit. */
constexpr int NOTIF_LIST_MAX_H = 340;
/* Bottom-aligned chip offset. 34 px above the screen edge puts it in the y416-432
 * band where the bezel chord is ~264 px, far wider than "3" plus its outline. */
constexpr int NOTIF_COUNT_BOTTOM = 34;
constexpr int NOTIF_CARD_W = NOTIF_LIST_W - 24;
/* All card text is font_notify_20 (24 px line): 16 px was below the ~20 px
 * floor for wrist-distance reading on this panel (watchOS footnote ~ 2 mm).
 * app row 24 + gap 1 + title 24 + gap 1 + body 48 + pad 16 */
constexpr int NOTIF_CARD_H = 114;
constexpr int NOTIF_BODY_LINE_H = 24;
/* Horizontal drag that dismisses. Below the 10 px scroll threshold a drag scrolls;
 * above this one it removes the card. */
constexpr int NOTIF_SWIPE_PX = 60;
constexpr uint32_t NOTIF_BG = 0x141416;
constexpr uint32_t NOTIF_BORDER = 0x2C2C30;
constexpr uint32_t NOTIF_TITLE_COLOR = 0xF2F2F7;
constexpr uint32_t NOTIF_BODY_COLOR = 0xA7A7AD;

/* Drag state. One pointer, so one dragged card at a time. */
lv_obj_t *g_drag_card = nullptr;
lv_point_t g_drag_origin = {0, 0};
lv_obj_t *g_pressed_card = nullptr;

void anim_translate_x(void *obj, int32_t value)
{
    lv_obj_set_style_translate_x(static_cast<lv_obj_t *>(obj), value, 0);
}

/* Collapsed body height. DOTS ellipsises at the object's own height, so two lines
 * need a real height, but an empty body must stay zero: lv_text_get_size() returns
 * 0 for it and a fixed height would leave a hole in the card. */
int32_t collapsed_body_height(lv_obj_t *body)
{
    const char *text = lv_label_get_text(body);
    if (text == nullptr || text[0] == '\0') {
        return LV_SIZE_CONTENT;
    }
    return 2 * NOTIF_BODY_LINE_H;
}

/* Expanded body height: exactly the wrapped text, measured.
 *
 * A bare LV_SIZE_CONTENT looks like it should work, but the box then depends on
 * content-sizing propagating up through the card's flex layout, and any rounding
 * there shows up as empty space in the middle of the card. Measuring at the same
 * width the label draws at removes the guesswork. An empty body still returns
 * LV_SIZE_CONTENT so it contributes nothing. */
int32_t expanded_body_height(lv_obj_t *body)
{
    const char *text = lv_label_get_text(body);
    if (text == nullptr || text[0] == '\0') {
        return LV_SIZE_CONTENT;
    }
    lv_point_t size = {};
    lv_text_get_size(&size, text,
                     lv_obj_get_style_text_font(body, LV_PART_MAIN),
                     lv_obj_get_style_text_letter_space(body, LV_PART_MAIN),
                     lv_obj_get_style_text_line_space(body, LV_PART_MAIN),
                     lv_obj_get_content_width(body), LV_TEXT_FLAG_NONE);
    return size.y;
}

/** Frees the PSRAM blocks behind a card's icon when that card goes. */
void on_icon_deleted(lv_event_t *event)
{
    auto *img = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
    auto *dsc = static_cast<lv_image_dsc_t *>(lv_obj_get_user_data(img));
    if (dsc != nullptr) {
        heap_caps_free(const_cast<void *>(static_cast<const void *>(dsc->data)));
        heap_caps_free(dsc);
    }
}

}  // namespace

/* ---- card gestures ------------------------------------------------------- */

/* LVGL's own gesture path cannot be used here: lv_indev.c starts a scroll at 10 px
 * and indev_gesture() returns immediately while a scroll_obj is active, so
 * LV_EVENT_GESTURE never fires over a scrolling list. Tracking press and release
 * coordinates depends on neither, and PRESSING gives the drag animation for free. */
void SquarelineDemo::on_card_pressed(lv_event_t *event)
{
    auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
    lv_indev_t *indev = lv_indev_active();
    if (indev == nullptr) {
        return;
    }
    /* A finished dismissal animation must not leave a translate behind. */
    lv_anim_delete(card, anim_translate_x);
    if (auto *self = SquarelineDemo::requestInstance(); self != nullptr) {
        self->touch_list();
    }
    g_pressed_card = card;
    g_drag_card = nullptr;
    lv_indev_get_point(indev, &g_drag_origin);
}

void SquarelineDemo::on_card_pressing(lv_event_t *event)
{
    auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
    if (g_pressed_card != card) {
        return;
    }
    lv_indev_t *indev = lv_indev_active();
    if (indev == nullptr) {
        return;
    }
    lv_point_t now;
    lv_indev_get_point(indev, &now);
    const int dx = now.x - g_drag_origin.x;
    const int dy = now.y - g_drag_origin.y;
    /* Only claim the drag once it is clearly horizontal: a vertical drag belongs
     * to the list's scroll and must not make the card wander sideways. */
    if (abs(dx) < 12 && g_drag_card == nullptr) {
        return;
    }
    if (g_drag_card == nullptr) {
        if (abs(dx) < abs(dy)) {
            return;
        }
        g_drag_card = card;
    }
    /* translate_x is a transform, so the flex layout and the neighbouring cards
     * are untouched while the finger moves. */
    lv_obj_set_style_translate_x(card, dx, 0);
}

void SquarelineDemo::on_card_released(lv_event_t *event)
{
    auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
    const bool was_dragged = g_drag_card == card;
    g_pressed_card = nullptr;
    g_drag_card = nullptr;
    if (!was_dragged) {
        /* A tap: on_card_clicked toggles the expansion. */
        return;
    }

    lv_indev_t *indev = lv_indev_active();
    lv_point_t now = g_drag_origin;
    if (indev != nullptr) {
        lv_indev_get_point(indev, &now);
    }
    const int dx = now.x - g_drag_origin.x;
    if (abs(dx) < NOTIF_SWIPE_PX) {
        /* Not far enough: spring back. */
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, card);
        lv_anim_set_exec_cb(&a, anim_translate_x);
        lv_anim_set_values(&a, dx, 0);
        lv_anim_set_duration(&a, 180);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_start(&a);
        return;
    }
    /* Far enough: fly off the edge, then dismiss. Marking the card here and
     * deleting it from the completion callback keeps the event dispatch valid. */
    const int target = dx > 0 ? (NOTIF_LIST_W + NOTIF_CARD_W)
                      : -(NOTIF_LIST_W + NOTIF_CARD_W);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, card);
    lv_anim_set_exec_cb(&a, anim_translate_x);
    lv_anim_set_values(&a, dx, target);
    lv_anim_set_duration(&a, 140);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    /* The card travels as user_data: lv_anim has no getter for var. */
    lv_anim_set_user_data(&a, card);
    lv_anim_set_completed_cb(&a, [](lv_anim_t *anim) {
        auto *obj = static_cast<lv_obj_t *>(lv_anim_get_user_data(anim));
        // The face owns every card, and it is a singleton.
        auto *self = SquarelineDemo::requestInstance();
        if (self != nullptr && obj != nullptr) {
            self->dismiss_card(obj);
        }
    });
    lv_anim_start(&a);
}

void SquarelineDemo::dismiss_card(lv_obj_t *card)
{
    size_t at = NOTIF_MAX;
    for (size_t i = 0; i < _notif_count_n; ++i) {
        if (_notif_cards[i] == card) {
            at = i;
            break;
        }
    }
    if (at == NOTIF_MAX) {
        return;
    }
    /* Swiping is a dismissal, not just a hide: drop it from the model so the
     * card does not reappear on the next render, and tell the phone so its
     * shade loses it too. Captured before the record is removed. */
    const uint32_t key = _notif_records[at].key;
    remove_record_at(at);
    /* Clearing the pointer is not enough on its own: the expanded card could
     * otherwise be addressed after its body was freed. */
    _notif_open = nullptr;
    lv_obj_delete(card);
    for (size_t i = at; i + 1 < _notif_count_n; ++i) {
        _notif_cards[i] = _notif_cards[i + 1];
    }
    _notif_cards[_notif_count_n - 1] = nullptr;
    --_notif_count_n;
    relayout_notifications();
    if (_dismiss_handler != nullptr) {
        _dismiss_handler(key);
    }
}

void SquarelineDemo::on_card_clicked(lv_event_t *event)
{
    auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
    auto *body = static_cast<lv_obj_t *>(lv_obj_get_user_data(card));
    if (body == nullptr) {
        return;
    }
    auto *self = SquarelineDemo::requestInstance();
    if (self == nullptr) {
        return;
    }
    if (self->_notif_open != nullptr && self->_notif_open != card) {
        auto *other = static_cast<lv_obj_t *>(
                          lv_obj_get_user_data(self->_notif_open));
        if (other != nullptr) {
            lv_label_set_long_mode(other, LV_LABEL_LONG_DOT);
            lv_obj_set_height(other, collapsed_body_height(other));
            /* The card was grown to fit the wrapped body; shrink it back or it
             * stays tall around two lines of ellipsised text. */
            lv_obj_set_height(self->_notif_open, NOTIF_CARD_H);
        }
    }
    if (self->_notif_open == card) {
        lv_label_set_long_mode(body, LV_LABEL_LONG_DOT);
        lv_obj_set_height(body, collapsed_body_height(body));
        lv_obj_set_height(card, NOTIF_CARD_H);
        self->_notif_open = nullptr;
        return;
    }
    /* Open: the card wraps the text exactly. The body gets a measured height
     * rather than LV_SIZE_CONTENT, and the card follows it. */
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(body, expanded_body_height(body));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    self->_notif_open = card;
}

lv_obj_t *SquarelineDemo::build_notification_card(const char *app, const char *title,
                                                  const char *text, const uint8_t *icon)
{
    lv_obj_t *card = lv_obj_create(_notif_list);
    lv_obj_remove_style_all(card);
    lv_obj_set_width(card, NOTIF_CARD_W);
    /* Fixed height when collapsed, so every card lines up. on_card_clicked swaps
     * this to LV_SIZE_CONTENT while a card is open, because the card does not
     * scroll and would otherwise clip the wrapped body. */
    lv_obj_set_height(card, NOTIF_CARD_H);
    lv_obj_set_style_bg_color(card, lv_color_hex(NOTIF_BG), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(NOTIF_BORDER), 0);
    lv_obj_set_style_pad_left(card, 14, 0);
    lv_obj_set_style_pad_right(card, 14, 0);
    lv_obj_set_style_pad_top(card, 8, 0);
    lv_obj_set_style_pad_bottom(card, 8, 0);
    lv_obj_set_style_pad_row(card, 1, 0);
    lv_obj_set_layout(card, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    /* Centred, not top-aligned: a card with no body would otherwise carry 40 px
     * of dead space at the bottom and read as misaligned. Centring keeps every
     * card the same height with the content balanced. */
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    /* Deliberately NOT GESTURE_BUBBLE: lv_indev.c walks *past* an object that has
     * it, so the flag would deliver the gesture to the list instead of the card. */
    lv_obj_remove_flag(card, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(card, on_card_clicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(card, on_card_pressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(card, on_card_pressing, LV_EVENT_PRESSING, nullptr);
    lv_obj_add_event_cb(card, on_card_released, LV_EVENT_RELEASED, nullptr);
    /* A vertical drag hands the gesture to the list's scroll, so the card never
     * gets RELEASED. Without this the drag would stay latched. */
    lv_obj_add_event_cb(card, on_card_released, LV_EVENT_PRESS_LOST, nullptr);

    /* App row: optional icon, then the app name, sharing one row so title and
     * body keep the full width. */
    lv_obj_t *app_row = lv_obj_create(card);
    lv_obj_remove_style_all(app_row);
    lv_obj_set_width(app_row, LV_SIZE_CONTENT);
    lv_obj_set_height(app_row, NOTIF_ICON_PX);
    lv_obj_set_layout(app_row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(app_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(app_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(app_row, 6, 0);
    lv_obj_remove_flag(app_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(app_row, LV_OBJ_FLAG_CLICKABLE);

    if (icon != nullptr) {
        /* 1-bit mask -> A8 image in PSRAM, tinted. The description must outlive
         * the widget (lv_image_set_src keeps the pointer), so it is allocated with
         * the pixels and freed together by on_icon_deleted. */
        const size_t stride = (NOTIF_ICON_PX + 7) / 8;
        auto *mask = static_cast<uint8_t *>(heap_caps_malloc(
            NOTIF_ICON_PX * NOTIF_ICON_PX, MALLOC_CAP_SPIRAM));
        auto *dsc = static_cast<lv_image_dsc_t *>(
            heap_caps_malloc(sizeof(lv_image_dsc_t), MALLOC_CAP_SPIRAM));
        if (mask != nullptr && dsc != nullptr) {
            for (int y = 0; y < NOTIF_ICON_PX; ++y) {
                for (int x = 0; x < NOTIF_ICON_PX; ++x) {
                    const uint8_t byte = icon[y * stride + (x / 8)];
                    const bool on = ((byte >> (7 - (x % 8))) & 0x1) != 0;
                    mask[y * NOTIF_ICON_PX + x] = on ? 0xFF : 0x00;
                }
            }
            *dsc = {};
            dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
            dsc->header.w = NOTIF_ICON_PX;
            dsc->header.h = NOTIF_ICON_PX;
            dsc->header.cf = LV_COLOR_FORMAT_A8;
            dsc->header.stride = NOTIF_ICON_PX;
            dsc->data = mask;
            dsc->data_size = NOTIF_ICON_PX * NOTIF_ICON_PX;

            lv_obj_t *img = lv_image_create(app_row);
            lv_image_set_src(img, dsc);
            lv_obj_set_style_image_recolor(img, lv_color_hex(ACCENT), 0);
            lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
            lv_obj_set_user_data(img, dsc);
            lv_obj_add_event_cb(img, on_icon_deleted, LV_EVENT_DELETE, nullptr);
        } else {
            /* Out of PSRAM: the card is still readable without its icon. */
            if (mask != nullptr) {
                heap_caps_free(mask);
            }
            if (dsc != nullptr) {
                heap_caps_free(dsc);
            }
        }
    }

    lv_obj_t *app_label = lv_label_create(app_row);
    lv_obj_set_style_text_font(app_label, &font_notify_20, 0);
    lv_obj_set_style_text_color(app_label, lv_color_hex(ACCENT), 0);
    /* Room for the icon when one is present, so the name is not pushed past the
     * card edge (24 icon + 6 gap = 30). */
    lv_obj_set_width(app_label, NOTIF_CARD_W - 28 - (icon != nullptr ? 30 : 0));
    /* One line: DOTS only ellipsises when the object has a height to overflow,
     * so a content-sized label would silently wrap instead. */
    lv_obj_set_height(app_label, lv_font_get_line_height(&font_notify_20));
    lv_label_set_long_mode(app_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(app_label, app);

    lv_obj_t *title_label = lv_label_create(card);
    lv_obj_set_style_text_font(title_label, &font_notify_20, 0);
    lv_obj_set_style_text_color(title_label, lv_color_hex(NOTIF_TITLE_COLOR), 0);
    lv_obj_set_width(title_label, NOTIF_CARD_W - 28);
    /* Same reason as the app name, and this one matters more: with no explicit
     * height the title was LV_SIZE_CONTENT, so DOTS never triggered and a long
     * title wrapped to several lines and inflated the whole card. */
    lv_obj_set_height(title_label, lv_font_get_line_height(&font_notify_20));
    lv_label_set_long_mode(title_label, LV_LABEL_LONG_DOT);
    /* No invented fallback: the app row already names the source, so a summary
     * that carries no title reads as "Google / Feels like 36°", not
     * "Google / Notification / Feels like 36°". */
    lv_label_set_text(title_label, title);

    lv_obj_t *body_label = lv_label_create(card);
    lv_obj_set_style_text_font(body_label, &font_notify_20, 0);
    lv_obj_set_style_text_color(body_label, lv_color_hex(NOTIF_BODY_COLOR), 0);
    lv_obj_set_width(body_label, NOTIF_CARD_W - 28);
    /* DOTS ellipsises at the object's own height, not at a max_height style
     * (.lv_label.c: max_h comes from the content area). */
    lv_obj_set_height(body_label, collapsed_body_height(body_label));
    lv_label_set_long_mode(body_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(body_label, text);
    /* Setting the text may change whether the body is empty; re-apply. */
    lv_obj_set_height(body_label, collapsed_body_height(body_label));
    /* on_card_clicked needs the body to switch its long mode. */
    lv_obj_set_user_data(card, body_label);

    return card;
}

/* ---- notification model ------------------------------------------------ */

void SquarelineDemo::remove_record_at(size_t index)
{
    if (index >= _notif_model_n) {
        return;
    }
    for (size_t i = index; i + 1 < _notif_model_n; ++i) {
        _notif_records[i] = _notif_records[i + 1];
    }
    _notif_records[_notif_model_n - 1] = NotifRecord{};
    --_notif_model_n;
}

bool SquarelineDemo::upsert_notification(uint32_t key, const char *app, const char *title,
                                         const char *text, const uint8_t *icon)
{
    const char *safe_app = app != nullptr ? app : "";
    const char *safe_title = title != nullptr ? title : "";
    const char *safe_text = text != nullptr ? text : "";

    /* A known key is an update: replace the content, keep its position so the
     * card does not jump to the top on every refresh. */
    for (size_t i = 0; i < _notif_model_n; ++i) {
        if (_notif_records[i].key != key) {
            continue;
        }
        NotifRecord &rec = _notif_records[i];
        snprintf(rec.app, sizeof(rec.app), "%s", safe_app);
        snprintf(rec.title, sizeof(rec.title), "%s", safe_title);
        snprintf(rec.text, sizeof(rec.text), "%s", safe_text);
        rec.has_icon = icon != nullptr;
        if (icon != nullptr) {
            memcpy(rec.icon, icon, sizeof(rec.icon));
        } else {
            memset(rec.icon, 0, sizeof(rec.icon));
        }
        /* The widgets are only there while the face is up, so rebuild only then.
         * Otherwise the model is the whole story and run() renders it. */
        if (_notif_list != nullptr) {
            rebuild_cards();
        }
        return false;
    }

    /* New key: insert at the top, dropping the oldest beyond the cap. */
    if (_notif_model_n == NOTIF_MAX) {
        remove_record_at(NOTIF_MAX - 1);
    }
    for (size_t i = _notif_model_n; i > 0; --i) {
        _notif_records[i] = _notif_records[i - 1];
    }
    NotifRecord &rec = _notif_records[0];
    rec = NotifRecord{};
    rec.used = true;
    rec.key = key;
    snprintf(rec.app, sizeof(rec.app), "%s", safe_app);
    snprintf(rec.title, sizeof(rec.title), "%s", safe_title);
    snprintf(rec.text, sizeof(rec.text), "%s", safe_text);
    rec.has_icon = icon != nullptr;
    if (icon != nullptr) {
        memcpy(rec.icon, icon, sizeof(rec.icon));
    }
    ++_notif_model_n;

    if (_notif_list != nullptr) {
        /* Cheaper than rebuilding every card for one insert, and it keeps an
         * expanded card expanded. The oldest widget has to go with the oldest
         * record, or the shift below writes past the end of the array on the
         * insert that follows a full list. */
        if (_notif_count_n == NOTIF_MAX) {
            lv_obj_delete(_notif_cards[NOTIF_MAX - 1]);
            _notif_cards[NOTIF_MAX - 1] = nullptr;
            _notif_open = nullptr;
            --_notif_count_n;
        }
        lv_obj_t *card = build_notification_card(rec.app, rec.title, rec.text,
                                                rec.has_icon ? rec.icon : nullptr);
        lv_obj_move_to_index(card, 0);
        for (size_t i = _notif_count_n; i > 0; --i) {
            _notif_cards[i] = _notif_cards[i - 1];
        }
        _notif_cards[0] = card;
        ++_notif_count_n;
        lv_obj_scroll_to_y(_notif_list, 0, LV_ANIM_OFF);
        relayout_notifications();
        /* A new card on the face gets a short look, then the clock comes back
         * with the badge showing it is still waiting. */
        open_notification_list(true);
    }
    return true;
}

size_t SquarelineDemo::notification_keys(uint32_t *out, size_t cap) const
{
    if (out == nullptr) {
        return 0;
    }
    size_t n = 0;
    for (; n < _notif_model_n && n < cap; ++n) {
        out[n] = _notif_records[n].key;
    }
    return n;
}

void SquarelineDemo::remove_notification(uint32_t key)
{
    for (size_t i = 0; i < _notif_model_n; ++i) {
        if (_notif_records[i].key != key) {
            continue;
        }
        remove_record_at(i);
        if (_notif_list != nullptr) {
            rebuild_cards();
        }
        return;
    }
}

void SquarelineDemo::clear_notifications(void)
{
    /* Model first: this is the part that must not come back. */
    for (size_t i = 0; i < NOTIF_MAX; ++i) {
        _notif_records[i] = NotifRecord{};
    }
    _notif_model_n = 0;
    for (size_t i = 0; i < NOTIF_MAX; ++i) {
        if (_notif_cards[i] != nullptr) {
            lv_obj_delete(_notif_cards[i]);
            _notif_cards[i] = nullptr;
        }
    }
    _notif_count_n = 0;
    _notif_open = nullptr;
    relayout_notifications();
}

void SquarelineDemo::rebuild_cards(void)
{
    if (_notif_list == nullptr) {
        return;
    }
    for (size_t i = 0; i < NOTIF_MAX; ++i) {
        if (_notif_cards[i] != nullptr) {
            lv_obj_delete(_notif_cards[i]);
            _notif_cards[i] = nullptr;
        }
    }
    _notif_open = nullptr;
    _notif_count_n = 0;
    render_model();
}

void SquarelineDemo::render_model(void)
{
    if (_notif_list == nullptr) {
        return;
    }
    /* Newest first, matching the model order. */
    for (size_t i = 0; i < _notif_model_n && i < NOTIF_MAX; ++i) {
        const NotifRecord &rec = _notif_records[i];
        lv_obj_t *card = build_notification_card(
                             rec.app, rec.title, rec.text,
                             rec.has_icon ? rec.icon : nullptr
                         );
        lv_obj_move_to_index(card, i);
        _notif_cards[i] = card;
        ++_notif_count_n;
    }
    relayout_notifications();
}

void SquarelineDemo::relayout_notifications(void)
{
    if (_notif_list == nullptr) {
        return;
    }
    const bool any = _notif_count_n > 0;
    if (!any) {
        _list_open = false;
    }
    if (any && _list_open) {
        lv_obj_remove_flag(_notif_list, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(_notif_list);
    } else {
        lv_obj_add_flag(_notif_list, LV_OBJ_FLAG_HIDDEN);
    }
    sync_compact();
}

void SquarelineDemo::sync_compact(void)
{
    /* Compact follows the list, and the count chip only earns its space when
     * there is more than one card to page through. */
    const bool any = _notif_count_n > 0;
    /* Compact (small clock header) only while the list is actually open: a
     * waiting notification must not take the time away from a glance. */
    set_compact(any && _list_open);
    sync_badge();
    if (_notif_count == nullptr) {
        return;
    }
    if (any && _list_open && _notif_count_n > 1) {
        lv_obj_remove_flag(_notif_count, LV_OBJ_FLAG_HIDDEN);
        update_notif_count();
    } else {
        lv_obj_add_flag(_notif_count, LV_OBJ_FLAG_HIDDEN);
    }
}

void SquarelineDemo::update_notif_count(void)
{
    if (_notif_count == nullptr) {
        return;
    }
    lv_label_set_text_fmt(_notif_count, "%u",
                          static_cast<unsigned>(_notif_count_n));
}

void SquarelineDemo::build_notification_list(lv_obj_t *screen)
{
    /* Card list. Parented to the face screen so it inherits its lifetime and can
     * never be drawn over another app. */
    _notif_list = lv_obj_create(screen);
    lv_obj_remove_style_all(_notif_list);
    /* Wrap the cards rather than reserve a fixed box, but cap the height so a
     * long list cannot grow into the bezel; past the cap the list scrolls.
     * lv_obj_pos.c clamps a content height by max_height for exactly this. */
    lv_obj_set_width(_notif_list, NOTIF_LIST_W);
    lv_obj_set_height(_notif_list, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(_notif_list, NOTIF_LIST_MAX_H, 0);
    lv_obj_align(_notif_list, LV_ALIGN_TOP_MID, 0, NOTIF_LIST_Y);
    lv_obj_set_style_bg_opa(_notif_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(_notif_list, 0, 0);
    lv_obj_set_style_pad_row(_notif_list, 8, 0);
    lv_obj_set_layout(_notif_list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(_notif_list, LV_FLEX_FLOW_COLUMN);
    /* All three axes: cross_place centres a card within its track, and track_place
     * is what centres the track itself. lv_flex.c:174 skips the placement block
     * entirely when track_place is START, which is why centring only the cross
     * axis left the cards flush against the left edge. */
    lv_obj_set_flex_align(_notif_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(_notif_list, LV_DIR_VER);
    lv_obj_set_scroll_snap_y(_notif_list, LV_SCROLL_SNAP_START);
    /* No scrollbar: the cards are the only thing to look at, and a 2 px bar down
     * the right edge unbalances a round face. */
    lv_obj_set_scrollbar_mode(_notif_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(_notif_list, LV_OBJ_FLAG_HIDDEN);

    /* Count chip below the list, hidden until there is more than one card.
     * Bottom-aligned: it is page context for the list, not a header, and the
     * compact clock already owns the top of the face. */
    _notif_count = lv_label_create(screen);
    lv_obj_set_style_text_font(_notif_count, &font_notify_20, 0);
    lv_obj_set_style_text_color(_notif_count, lv_color_hex(ACCENT), 0);
    lv_obj_align(_notif_count, LV_ALIGN_BOTTOM_MID, 0, -NOTIF_COUNT_BOTTOM);
    lv_obj_add_flag(_notif_count, LV_OBJ_FLAG_HIDDEN);
}

void SquarelineDemo::build_notification_badge(lv_obj_t *screen)
{
    /* Unread badge: accent pill with the count at 12 o'clock, above the date.
     * The visible pill is 84 x 48; the hit area is extended to >= 72 px tall.
     * At y 46..94 the bezel chord is > 280 px, so it sits well inside. */
    _notif_badge = lv_obj_create(screen);
    lv_obj_remove_style_all(_notif_badge);
    lv_obj_set_size(_notif_badge, BADGE_W, BADGE_H);
    lv_obj_align(_notif_badge, LV_ALIGN_TOP_MID, 0, BADGE_Y);
    lv_obj_set_style_radius(_notif_badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(_notif_badge, lv_color_hex(ACCENT), 0);
    lv_obj_set_style_bg_opa(_notif_badge, LV_OPA_COVER, 0);
    lv_obj_remove_flag(_notif_badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_notif_badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(_notif_badge, (TOUCH_MIN - BADGE_H) / 2 + 4);
    lv_obj_add_event_cb(_notif_badge, on_badge_clicked, LV_EVENT_CLICKED, this);
    _notif_badge_label = lv_label_create(_notif_badge);
    lv_obj_set_style_text_font(_notif_badge_label, &font_face_text_32, 0);
    lv_obj_set_style_text_color(_notif_badge_label, lv_color_black(), 0);
    lv_obj_center(_notif_badge_label);
    lv_obj_add_flag(_notif_badge, LV_OBJ_FLAG_HIDDEN);
}

bool SquarelineDemo::back(void)
{
    ESP_UTILS_LOGD("Back");

    // If the app needs to exit, call notifyCoreClosed() to notify the core to close the app
    ESP_UTILS_CHECK_FALSE_RETURN(notifyCoreClosed(), false, "Notify core closed failed");

    return true;
}

void SquarelineDemo::drop_notification_widgets(bool delete_objects)
{
    /* A drag or fly-off animation in progress refers to a card about to go. */
    g_drag_card = nullptr;
    g_pressed_card = nullptr;
    if (delete_objects) {
        /* Deleting the list deletes every card with it, and each icon frees its
         * PSRAM through its own LV_EVENT_DELETE handler. */
        if (_notif_list != nullptr) {
            lv_obj_delete(_notif_list);
        }
        if (_notif_count != nullptr) {
            lv_obj_delete(_notif_count);
        }
        if (_notif_badge != nullptr) {
            lv_obj_delete(_notif_badge);
        }
    }
    for (size_t i = 0; i < NOTIF_MAX; ++i) {
        _notif_cards[i] = nullptr;
    }
    _notif_count_n = 0;
    _notif_open = nullptr;
    _notif_list = nullptr;
    _notif_count = nullptr;
    _notif_badge = nullptr;
    _notif_badge_label = nullptr;
    /* Coming back to the face shows the clock, with the badge if cards wait. */
    _list_open = false;
}

bool SquarelineDemo::pause(void)
{
    /* Leaving the face for another app only pauses it: the core keeps this
     * screen and later calls resume(), not run(). The cards are deleted here,
     * while the pointers are still valid, and resume() builds them again from
     * the model. Dropping the pointers without deleting the widgets used to
     * leave the old list on the screen, frozen, with nothing able to update it.
     *
     * The model survives: the phone's shade is still a real thing while the
     * wrist is elsewhere. */
    drop_notification_widgets(true);
    return true;
}

bool SquarelineDemo::resume(void)
{
    /* The core has loaded this app's screen again before calling resume(). The
     * widgets created here are recorded by the core, like those from run(), and
     * cleaned up on close. */
    lv_obj_t *screen = lv_scr_act();
    if (screen == nullptr) {
        return true;
    }
    build_notification_list(screen);
    build_notification_badge(screen);
    /* Cards that arrived or changed while another app was in front. */
    render_model();
    refresh();
    return true;
}

bool SquarelineDemo::close(void)
{
    /* On close the core deletes the screen and everything on it, sometimes only
     * after the screen is unloaded, so the widgets must not be deleted here. The
     * pointers are dropped so a notification arriving before the next run() only
     * updates the model instead of writing into freed objects. */
    drop_notification_widgets(false);
    return true;
}

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, SquarelineDemo, APP_NAME, []()
{
    return std::shared_ptr<SquarelineDemo>(SquarelineDemo::requestInstance(), [](SquarelineDemo * p) {});
})

} // namespace esp_brookesia::apps