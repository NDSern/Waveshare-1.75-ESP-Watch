/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
/* Quick settings rows: four 72 px cards with 10 px gaps, 318 px tall. The worst
 * corner sits at (150, 159), 219 px from the centre, inside the battery ring. */
constexpr int QS_ROW_GAP = 10;
constexpr uint32_t QS_CARD = 0x161618;        /* same surface as the notification cards */
constexpr uint32_t QS_CARD_PRESSED = 0x222226;
constexpr uint32_t QS_BORDER = 0x26262A;
constexpr int QS_RADIUS = 22;
constexpr uint32_t QS_IN_MS = 240;
constexpr uint32_t QS_OUT_MS = 170;
constexpr int QS_SHIFT = -36;
/* Touch targets: watchOS asks for 44 pt and Wear OS for 48 dp, about 7 mm. This
 * panel is 466 px across 44.5 mm (~10.5 px/mm), so 72 px is the floor. */
constexpr int TOUCH_MIN = 72;
/* Unread badge at 12 o'clock on the full face: bell plus count. */
constexpr int BADGE_W = 92;
constexpr int BADGE_H = 48;
constexpr int BADGE_Y = 46;
/* The list closes itself after this long without a touch; a short look (a new
 * card arriving on the face) gives way sooner. */
constexpr uint32_t NOTIF_LIST_IDLE_MS = 10000;
constexpr uint32_t NOTIF_SHORT_LOOK_MS = 6000;

/* Motion. Short and eased: the clock leaves quickly, the new view settles a bit
 * slower. Both halves together stay near 300 ms, inside the range watch UIs use
 * for a view change so it reads as responsive rather than decorative. */
constexpr uint32_t FADE_OUT_MS = 110;
constexpr uint32_t FADE_IN_MS = 200;
/* Vertical travel of the views during the change. Positive is down. The motion
 * runs upward when the list opens (clock rises away, list rises in) and
 * downward when it closes. */
constexpr int BIG_CLOCK_SHIFT = -24;
constexpr int SMALL_CLOCK_SHIFT = 12;
constexpr int LIST_SHIFT = 28;
/* The badge pops (grows past full size and settles) when it appears or its
 * count changes, so a new arrival is noticed on a glance. */
constexpr uint32_t BADGE_POP_MS = 320;

void anim_opa_cb(void *obj, int32_t value)
{
    lv_obj_set_style_opa(static_cast<lv_obj_t *>(obj), static_cast<lv_opa_t>(value), 0);
}

void anim_translate_y_cb(void *obj, int32_t value)
{
    lv_obj_set_style_translate_y(static_cast<lv_obj_t *>(obj), value, 0);
}

/* 256 is full size. Used only on the small badge, where the transform layer
 * it needs is cheap. */
void anim_scale_cb(void *obj, int32_t value)
{
    lv_obj_set_style_transform_scale(static_cast<lv_obj_t *>(obj), value, 0);
}

/* Starts (or restarts from where it is) one property animation on one object.
 * The object is the animation's var, so deleting the object deletes the
 * animation with it and a callback can never reach a freed widget. */
void animate(lv_obj_t *obj, lv_anim_exec_xcb_t exec, int32_t from, int32_t to,
             uint32_t duration, lv_anim_path_cb_t path,
             lv_anim_completed_cb_t done = nullptr)
{
    if (obj == nullptr) {
        return;
    }
    lv_anim_delete(obj, exec);
    exec(obj, from);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, exec);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, duration);
    lv_anim_set_path_cb(&a, path);
    /* lv_anim has no getter for var, so completion callbacks read the object
     * from user_data. */
    lv_anim_set_user_data(&a, obj);
    if (done != nullptr) {
        lv_anim_set_completed_cb(&a, done);
    }
    lv_anim_start(&a);
}

/* Setting a label's text or colour invalidates it even when nothing changed.
 * The face ticks every second, so the 120 px clock was being redrawn once a
 * second for a minute's worth of identical frames, and that redraw landed in
 * the middle of any animation running at the time. */
void set_label_text(lv_obj_t *label, const char *text)
{
    if (label == nullptr || text == nullptr) {
        return;
    }
    const char *now = lv_label_get_text(label);
    if (now != nullptr && strcmp(now, text) == 0) {
        return;
    }
    lv_label_set_text(label, text);
}

void set_text_color(lv_obj_t *obj, uint32_t hex)
{
    const lv_color_t color = lv_color_hex(hex);
    if (lv_color_eq(lv_obj_get_style_text_color(obj, LV_PART_MAIN), color)) {
        return;
    }
    lv_obj_set_style_text_color(obj, color, LV_PART_MAIN);
}
}

/* Returns true when the clock moved on to a new minute (not on first set). */
static bool update_time(lv_obj_t *time_label, lv_obj_t *date_label)
{
    if (!brookesia::time_service::is_time_valid()) {
        set_label_text(time_label, "--:--");
        /* Say what fixes it, not just that it is missing: the phone app sets
         * the clock as soon as it connects. */
        set_label_text(date_label, "Sync from phone");
        return false;
    }

    const time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);

    char hhmm[8] = {};
    snprintf(hhmm, sizeof(hhmm), "%02d:%02d", local.tm_hour, local.tm_min);
    const char *shown = lv_label_get_text(time_label);
    const bool minute_changed = shown != nullptr && shown[0] != '-' && shown[0] != '\0' &&
                                strcmp(shown, hhmm) != 0;
    set_label_text(time_label, hhmm);

    /* "%a %d/%m" -> "Wed 02/12". Numbers avoid any locale dependency: the font
     * covers only 0x20-0x7E, so a localized month name would render as tofu. */
    char date[24] = {};
    strftime(date, sizeof(date), "%a %d/%m", &local);
    set_label_text(date_label, date);
    return minute_changed;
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
        set_label_text(label, absent ? "No battery" : "");
        /* This branch runs after compact mode hid the row, so it has to unhide
         * it again: the text was being set on an invisible label. */
        lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
        if (runtime != nullptr) {
            set_label_text(runtime, "");
        }
    } else {
        const int pct = snap.battery_percent;
        const char *estimate = runtime_text(snap);
        /* One battery line, not two. While discharging with an honest estimate
         * the time left is what matters, so it takes the big line on its own;
         * the percentage comes back when charging, when low, or when there is
         * no estimate yet. The edge ring still shows the level at all times. */
        const bool show_time_left = runtime != nullptr && !snap.charging && pct > 20 &&
                                    snap.battery_runtime_status == BATTERY_ESTIMATE_OK &&
                                    estimate[0] != '\0';
        if (show_time_left) {
            set_label_text(label, estimate);
            set_text_color(label, SECONDARY);
            lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(runtime, LV_OBJ_FLAG_HIDDEN);
        } else {
            char percent[16] = {};
            snprintf(percent, sizeof(percent), "%d%%", pct);
            set_label_text(label, percent);
            set_text_color(label, snap.charging ? CHARGING : pct <= 15 ? LOW : SECONDARY);
            lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
            if (runtime != nullptr) {
                set_label_text(runtime, estimate);
                set_text_color(runtime, pct <= 15 && !snap.charging ? LOW : SECONDARY);
                if (estimate[0] == '\0') {
                    lv_obj_add_flag(runtime, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_remove_flag(runtime, LV_OBJ_FLAG_HIDDEN);
                }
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

/* The face's 1 s tick. Registered with screen_wake as a dark timer, so it runs
 * once a minute while the panel is off instead of every second. Cleared in
 * close() before the resource recycler deletes it. */
static lv_timer_t *s_face_tick_timer = nullptr;
constexpr uint32_t FACE_TICK_LIT_MS = 1000;
constexpr uint32_t FACE_TICK_DARK_MS = 60000;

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
     * the LVGL pipeline renders frames into a panel nobody can see. A gesture
     * wake calls refresh() itself before the wake frame is drawn, and refresh()
     * only marks the labels that changed, so the old full-screen invalidate on
     * the first lit tick (a whole extra frame on every wake) is gone. */
    if (!brookesia::screen_wake::is_screen_on()) {
        return;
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
    lv_obj_set_style_pad_row(col, QS_ROW_GAP, 0);
    return col;
}

static void style_qs_card(lv_obj_t *card, bool pressable)
{
    lv_obj_set_size(card, PANEL_WIDTH, TOUCH_MIN);
    lv_obj_set_style_radius(card, QS_RADIUS, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(QS_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(QS_BORDER), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_pad_hor(card, 18, 0);
    lv_obj_set_style_pad_column(card, 12, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    if (pressable) {
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(card, lv_color_hex(QS_CARD_PRESSED), LV_STATE_PRESSED);
        /* A light squeeze under the finger, eased by the style transition. */
        lv_obj_set_style_transform_width(card, -4, LV_STATE_PRESSED);
        lv_obj_set_style_transform_height(card, -2, LV_STATE_PRESSED);
        static const lv_style_prop_t props[] = {
            LV_STYLE_BG_COLOR, LV_STYLE_TRANSFORM_WIDTH, LV_STYLE_TRANSFORM_HEIGHT, LV_STYLE_PROP_INV,
        };
        static lv_style_transition_dsc_t trans;
        static bool trans_ready = false;
        if (!trans_ready) {
            lv_style_transition_dsc_init(&trans, props, lv_anim_path_ease_out, 120, 0, nullptr);
            trans_ready = true;
        }
        lv_obj_set_style_transition(card, &trans, LV_STATE_DEFAULT);
        lv_obj_set_style_transition(card, &trans, LV_STATE_PRESSED);
    }
}

/* One card row: icon, title over a status line, then a trailing widget. */
static lv_obj_t *add_qs_row(lv_obj_t *parent, const char *icon, const char *title,
                            lv_obj_t **icon_out, lv_obj_t **sub_out)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    style_qs_card(row, true);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *glyph = lv_label_create(row);
    lv_label_set_text_static(glyph, icon);
    lv_obj_set_style_text_font(glyph, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(glyph, lv_color_hex(SECONDARY), 0);
    lv_obj_set_width(glyph, 30);
    lv_obj_set_style_text_align(glyph, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *text = lv_obj_create(row);
    lv_obj_remove_style_all(text);
    lv_obj_set_height(text, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(text, 1);
    lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(text, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(text, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t *name = lv_label_create(text);
    lv_label_set_text_static(name, title);
    lv_obj_set_style_text_font(name, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(name, lv_color_white(), 0);

    lv_obj_t *sub = lv_label_create(text);
    lv_label_set_text_static(sub, "");
    lv_label_set_long_mode(sub, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(sub, lv_pct(100));
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(SECONDARY), 0);

    if (icon_out != nullptr) {
        *icon_out = glyph;
    }
    if (sub_out != nullptr) {
        *sub_out = sub;
    }
    return row;
}

/* The whole card is the target, not just the switch: a tap anywhere on the row
 * flips it, the way a watch quick-settings tile works. */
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

static lv_obj_t *add_toggle_row(lv_obj_t *parent, const char *icon, const char *text,
                                lv_event_cb_t cb, void *user, lv_obj_t **icon_out,
                                lv_obj_t **sub_out)
{
    lv_obj_t *row = add_qs_row(parent, icon, text, icon_out, sub_out);

    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_size(sw, 64, 36);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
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
        self->show_quick_settings();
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
        self->close_quick_settings(true);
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
    /* Through screen_wake, so the dim and wake fades use the new level and it
     * is kept across reboots. Setting the panel directly was overwritten by the
     * next dim and wake. */
    brookesia::screen_wake::set_user_brightness(static_cast<int>(lv_slider_get_value(slider)));
}

void SquarelineDemo::on_navwatch_click(lv_event_t *event)
{
    auto *self = static_cast<SquarelineDemo *>(lv_event_get_user_data(event));
    if (self != nullptr) {
        self->close_quick_settings(false);
    }
    if (!app_router_open("NavWatch")) {
        ESP_UTILS_LOGW("NavWatch is not installed");
    }
}

// ---- overlay construction ----

namespace {
void anim_bg_opa_cb(void *obj, int32_t value)
{
    lv_obj_set_style_bg_opa(static_cast<lv_obj_t *>(obj), static_cast<lv_opa_t>(value), 0);
}
} // namespace

void SquarelineDemo::build_quick_settings(lv_obj_t *screen)
{
    _qs_closing = false;
    _qs_panel = make_panel(screen);
    lv_obj_t *col = make_column(_qs_panel);
    _qs_column = col;
    /* The column's own taps belong to its rows; the backdrop handler below must
     * only see taps on the black around them. */
    lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);

    /* Brightness: a card holding a thick slider. The default slider is a ~10 px
     * line with a small knob: hard to land on with a fingertip. A thick track
     * plus a padded knob and an extended hit area make it a ~72 px target. */
    lv_obj_t *bright_card = lv_obj_create(col);
    lv_obj_remove_style_all(bright_card);
    style_qs_card(bright_card, false);
    lv_obj_set_flex_flow(bright_card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bright_card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *sun = lv_obj_create(bright_card);
    lv_obj_remove_style_all(sun);
    lv_obj_set_size(sun, 18, 18);
    lv_obj_set_style_radius(sun, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(sun, 3, 0);
    lv_obj_set_style_border_color(sun, lv_color_hex(ACCENT), 0);
    lv_obj_set_style_bg_color(sun, lv_color_hex(ACCENT), 0);
    lv_obj_set_style_bg_opa(sun, LV_OPA_40, 0);
    lv_obj_set_style_margin_left(sun, 6, 0);
    lv_obj_set_style_margin_right(sun, 6, 0);
    lv_obj_remove_flag(sun, LV_OBJ_FLAG_CLICKABLE);

    _brightness_slider = lv_slider_create(bright_card);
    lv_obj_set_height(_brightness_slider, 24);
    lv_obj_set_flex_grow(_brightness_slider, 1);
    lv_obj_set_style_margin_right(_brightness_slider, 8, 0);
    lv_obj_set_style_pad_all(_brightness_slider, 6, LV_PART_KNOB);
    lv_obj_set_ext_click_area(_brightness_slider, (TOUCH_MIN - 24) / 2);
    /* Floor matches screen_wake's MIN_BRIGHTNESS. It only accepts a lit value at
     * or above that, so a slider able to reach 5 would be silently overwritten
     * with the previous setting on the first dim -> lit cycle. */
    lv_slider_set_range(_brightness_slider, 20, 100);
    lv_slider_set_value(_brightness_slider, brookesia::screen_wake::user_brightness(), LV_ANIM_OFF);
    lv_obj_set_style_bg_color(_brightness_slider, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
    lv_obj_set_style_bg_color(_brightness_slider, lv_color_hex(ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(_brightness_slider, lv_color_white(), LV_PART_KNOB);
    lv_obj_add_event_cb(_brightness_slider, on_brightness_slider, LV_EVENT_VALUE_CHANGED, this);

    _wifi_switch = add_toggle_row(col, LV_SYMBOL_WIFI, "Wi-Fi", on_wifi_switch, this,
                                  &_wifi_icon, &_wifi_sub);
    _ble_switch = add_toggle_row(col, LV_SYMBOL_BLUETOOTH, "Bluetooth", on_ble_switch, this,
                                 &_ble_icon, &_ble_sub);

    /* Navigation, as a row like the others rather than a lone accent button. */
    lv_obj_t *nav_sub = nullptr;
    lv_obj_t *nav_icon = nullptr;
    lv_obj_t *nav = add_qs_row(col, LV_SYMBOL_GPS, "Navigation", &nav_icon, &nav_sub);
    lv_label_set_text_static(nav_sub, "Open NavWatch");
    lv_obj_set_style_text_color(nav_icon, lv_color_hex(ACCENT), 0);
    lv_obj_t *chevron = lv_label_create(nav);
    lv_label_set_text_static(chevron, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(chevron, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(chevron, lv_color_hex(SECONDARY), 0);
    lv_obj_add_event_cb(nav, on_navwatch_click, LV_EVENT_CLICKED, this);

    lv_obj_add_event_cb(_qs_panel, on_panel_gesture, LV_EVENT_GESTURE, this);
    /* Tapping the empty part of the panel closes it. Without this a tap was
     * swallowed by the clickable panel and the only way out was a vertical
     * swipe, which is not how any other overlay on this watch closes. Child
     * widgets consume their own clicks, so this only fires on the backdrop. */
    lv_obj_add_event_cb(_qs_panel, [](lv_event_t *event) {
        auto *self = static_cast<SquarelineDemo *>(lv_event_get_user_data(event));
        if (self != nullptr && lv_event_get_target(event) == self->_qs_panel) {
            self->close_quick_settings(true);
        }
    }, LV_EVENT_CLICKED, this);
}

void SquarelineDemo::show_quick_settings(void)
{
    if (_qs_panel == nullptr || _qs_column == nullptr) {
        return;
    }
    refresh_overlays();
    if (_brightness_slider != nullptr) {
        lv_slider_set_value(_brightness_slider, brookesia::screen_wake::user_brightness(), LV_ANIM_OFF);
    }
    const bool was_hidden = lv_obj_has_flag(_qs_panel, LV_OBJ_FLAG_HIDDEN);
    _qs_closing = false;
    lv_obj_remove_flag(_qs_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(_qs_panel);
    if (!can_animate()) {
        lv_anim_delete(_qs_panel, anim_bg_opa_cb);
        lv_anim_delete(_qs_column, anim_opa_cb);
        lv_anim_delete(_qs_column, anim_translate_y_cb);
        lv_obj_set_style_bg_opa(_qs_panel, LV_OPA_COVER, 0);
        lv_obj_set_style_opa(_qs_column, LV_OPA_COVER, 0);
        lv_obj_set_style_translate_y(_qs_column, 0, 0);
        return;
    }
    /* From wherever a cut-short close had got to, or from the top. */
    const int32_t bg_from = was_hidden ? 0 : static_cast<int32_t>(lv_obj_get_style_bg_opa(_qs_panel, LV_PART_MAIN));
    const int32_t opa_from = was_hidden ? 0 : static_cast<int32_t>(lv_obj_get_style_opa(_qs_column, LV_PART_MAIN));
    const int32_t y_from = was_hidden ? QS_SHIFT : lv_obj_get_style_translate_y(_qs_column, LV_PART_MAIN);
    animate(_qs_panel, anim_bg_opa_cb, bg_from, LV_OPA_COVER, QS_IN_MS, lv_anim_path_ease_out);
    animate(_qs_column, anim_opa_cb, opa_from, LV_OPA_COVER, QS_IN_MS, lv_anim_path_ease_out);
    animate(_qs_column, anim_translate_y_cb, y_from, 0, QS_IN_MS, lv_anim_path_ease_out);
}

void SquarelineDemo::on_qs_closed(lv_anim_t *)
{
    auto *self = SquarelineDemo::requestInstance();
    if (self == nullptr || !self->_qs_closing || self->_qs_panel == nullptr) {
        return;
    }
    self->_qs_closing = false;
    lv_obj_add_flag(self->_qs_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_opa(self->_qs_panel, LV_OPA_COVER, 0);
    if (self->_qs_column != nullptr) {
        lv_obj_set_style_opa(self->_qs_column, LV_OPA_COVER, 0);
        lv_obj_set_style_translate_y(self->_qs_column, 0, 0);
    }
}

void SquarelineDemo::close_quick_settings(bool animated)
{
    if (_qs_panel == nullptr || lv_obj_has_flag(_qs_panel, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    if (!animated || !can_animate() || _qs_column == nullptr) {
        lv_anim_delete(_qs_panel, anim_bg_opa_cb);
        if (_qs_column != nullptr) {
            lv_anim_delete(_qs_column, anim_opa_cb);
            lv_anim_delete(_qs_column, anim_translate_y_cb);
        }
        _qs_closing = true;
        on_qs_closed(nullptr);
        return;
    }
    if (_qs_closing) {
        return;
    }
    _qs_closing = true;
    animate(_qs_panel, anim_bg_opa_cb, lv_obj_get_style_bg_opa(_qs_panel, LV_PART_MAIN), LV_OPA_TRANSP,
            QS_OUT_MS, lv_anim_path_ease_in);
    animate(_qs_column, anim_translate_y_cb, lv_obj_get_style_translate_y(_qs_column, LV_PART_MAIN),
            QS_SHIFT, QS_OUT_MS, lv_anim_path_ease_in);
    animate(_qs_column, anim_opa_cb, lv_obj_get_style_opa(_qs_column, LV_PART_MAIN), LV_OPA_TRANSP,
            QS_OUT_MS, lv_anim_path_ease_in, on_qs_closed);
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
    if (_wifi_sub != nullptr) {
        const char *text = !snap.wifi_enabled ? "Off"
                           : (snap.wifi_connected && snap.wifi_ssid[0] != '\0') ? snap.wifi_ssid
                           : snap.wifi_connected ? "Connected" : "Not connected";
        set_label_text(_wifi_sub, text);
    }
    if (_wifi_icon != nullptr) {
        set_text_color(_wifi_icon, snap.wifi_enabled ? ACCENT : SECONDARY);
    }

    /* "Advertising" here is the radio switch itself (see ble_time_svc.hpp): on
     * while a phone is linked too, so it drives the toggle exactly as before. */
    const bool ble_on = ble_time_svc_is_advertising();
    const bool connected = ble_on && ble_time_svc_is_connected();
    if (_ble_switch != nullptr) {
        if (ble_on) {
            lv_obj_add_state(_ble_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(_ble_switch, LV_STATE_CHECKED);
        }
    }
    if (_ble_sub != nullptr) {
        set_label_text(_ble_sub, !ble_on ? "Off" : connected ? "Phone connected" : "Waiting for phone");
    }
    if (_ble_icon != nullptr) {
        set_text_color(_ble_icon, ble_on ? ACCENT : SECONDARY);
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
    /* lv_obj_align_to() places the object once and does not follow later size
     * changes, so a content-sized label aligned while empty grew off to the
     * right of centre. A fixed-width, centre-aligned box stays put. */
    lv_obj_set_width(_date_label, 380);
    lv_obj_set_style_text_align(_date_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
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

    /* Wi-Fi glyph above the battery line, shown only while Wi-Fi is connected.
     * It used to be a bare 10 px dot, which nobody could read as "Wi-Fi". */
    _wifi_dot = lv_label_create(screen);
    lv_label_set_text_static(_wifi_dot, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(_wifi_dot, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(_wifi_dot, lv_color_hex(ACCENT), LV_PART_MAIN);
    lv_obj_align(_wifi_dot, LV_ALIGN_BOTTOM_MID, 0, -116);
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
    if (s_face_tick_timer != nullptr) {
        brookesia::screen_wake::clear_dark_timer(s_face_tick_timer);
    }
    s_face_tick_timer = lv_timer_create(face_tick_cb, FACE_TICK_LIT_MS, this);
    if (s_face_tick_timer != nullptr) {
        brookesia::screen_wake::set_dark_timer(s_face_tick_timer, FACE_TICK_LIT_MS, FACE_TICK_DARK_MS);
    }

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
    const bool new_minute = update_time(_time_label, _date_label);
    /* A small settle as the minute turns over, only on the full face with no
     * list transition running, since those drive the same two properties. */
    if (new_minute && !_compact && !_list_open && _phase == ListPhase::NONE && can_animate()) {
        animate(_time_label, anim_translate_y_cb, 8, 0, 280, lv_anim_path_ease_out);
        animate(_time_label, anim_opa_cb, LV_OPA_50, LV_OPA_COVER, 280, lv_anim_path_ease_out);
    }
    update_status(_battery_label, _runtime_label, _wifi_dot, _compact);
    refresh_overlays();
    if (_list_shown) {
        refresh_card_ages();
    }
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
    close_quick_settings(false);
    /* Only jump to the top when the list is coming in: scrolling a list that is
     * already on screen would yank it out from under the finger. */
    if (_notif_list != nullptr && !_list_shown) {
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
    close_quick_settings(true);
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
    if (_notif_badge == nullptr || _notif_badge_label == nullptr) {
        return;
    }
    if (_notif_model_n == 0 || _list_open) {
        lv_obj_add_flag(_notif_badge, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    char count[16] = {};
    snprintf(count, sizeof(count), "%u", static_cast<unsigned>(_notif_model_n));
    const char *shown = lv_label_get_text(_notif_badge_label);
    const bool changed = shown == nullptr || strcmp(shown, count) != 0;
    const bool appearing = lv_obj_has_flag(_notif_badge, LV_OBJ_FLAG_HIDDEN);
    set_label_text(_notif_badge_label, count);
    lv_obj_remove_flag(_notif_badge, LV_OBJ_FLAG_HIDDEN);
    /* A badge that appears, or a count that moves, while the clock is simply
     * sitting there gets a small pop so the change is seen. During a view change
     * the badge fades with the rest of the clock instead. */
    if ((appearing || changed) && _phase == ListPhase::NONE && can_animate()) {
        animate(_notif_badge, anim_scale_cb, appearing ? 150 : 210, LV_SCALE_NONE,
                BADGE_POP_MS, lv_anim_path_overshoot);
        if (appearing) {
            animate(_notif_badge, anim_opa_cb, LV_OPA_TRANSP, LV_OPA_COVER,
                    BADGE_POP_MS / 2, lv_anim_path_ease_out);
        }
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

    /* The label invalidates its old and new areas itself when the font changes.
     * This used to invalidate the whole screen as well, which cost a full
     * 466 x 466 redraw in the middle of every list open and close. The explicit
     * call only covers the old glyph box in case the resize is deferred. */
    lv_obj_invalidate(_time_label);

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
}

// ---- list transition ----
//
// Opening and closing the list used to swap the 120 px clock for the list in a
// single frame. Now the outgoing view fades and drifts away, the layout swaps
// while nothing is visible, and the incoming view fades and settles in. Every
// property animated is opacity or translation: neither forces LVGL to render
// the object into an intermediate layer, so each frame only redraws the areas
// that actually change.

size_t SquarelineDemo::layout_objects(bool compact, lv_obj_t **out) const
{
    size_t n = 0;
    out[n++] = _time_label;
    if (compact) {
        out[n++] = _notif_list;
        out[n++] = _notif_count;
    } else {
        out[n++] = _date_label;
        out[n++] = _battery_label;
        out[n++] = _runtime_label;
        out[n++] = _wifi_dot;
        out[n++] = _notif_badge;
    }
    return n;
}

bool SquarelineDemo::can_animate(void) const
{
    /* Nobody sees an animation on a dark panel or on a face that is not the
     * active screen, and rendering one there only burns battery. */
    return _time_label != nullptr && _notif_list != nullptr &&
           brookesia::screen_wake::is_screen_on() &&
           lv_obj_get_screen(_time_label) == lv_screen_active();
}

void SquarelineDemo::stop_transition(bool reset_styles)
{
    lv_obj_t *objects[] = {
        _time_label, _date_label, _battery_label, _runtime_label,
        _wifi_dot, _notif_badge, _notif_list, _notif_count,
    };
    for (lv_obj_t *obj : objects) {
        if (obj == nullptr) {
            continue;
        }
        lv_anim_delete(obj, anim_opa_cb);
        lv_anim_delete(obj, anim_translate_y_cb);
        if (reset_styles) {
            lv_obj_set_style_opa(obj, LV_OPA_COVER, 0);
            lv_obj_set_style_translate_y(obj, 0, 0);
        }
    }
    _phase = ListPhase::NONE;
}

void SquarelineDemo::apply_list_state(bool show)
{
    if (_notif_list != nullptr) {
        if (show) {
            lv_obj_remove_flag(_notif_list, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(_notif_list);
        } else {
            lv_obj_add_flag(_notif_list, LV_OBJ_FLAG_HIDDEN);
        }
    }
    /* Compact (small clock header) only while the list is actually open: a
     * waiting notification must not take the time away from a glance. */
    set_compact(show);
    sync_badge();
    /* The count chip only earns its space when there is more than one card. */
    if (_notif_count != nullptr) {
        if (show && _notif_count_n > 1) {
            lv_obj_remove_flag(_notif_count, LV_OBJ_FLAG_HIDDEN);
            update_notif_count();
        } else {
            lv_obj_add_flag(_notif_count, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void SquarelineDemo::transition_list(bool show)
{
    const bool animated = can_animate();
    stop_transition(!animated);
    if (!animated) {
        apply_list_state(show);
        return;
    }
    if (_compact == show) {
        /* A change was cut short (open, then close before the swap, or the other
         * way round): the layout is already the wanted one, so just bring it
         * back from wherever its fade had got to. */
        apply_list_state(show);
        _phase = ListPhase::IN;
        fade_layout(show, true);
        return;
    }
    _phase = ListPhase::OUT;
    fade_layout(_compact, false);
}

void SquarelineDemo::fade_layout(bool compact, bool in)
{
    lv_obj_t *objects[8] = {};
    const size_t n = layout_objects(compact, objects);
    const uint32_t duration = in ? FADE_IN_MS : FADE_OUT_MS;
    lv_anim_path_cb_t path = in ? lv_anim_path_ease_out : lv_anim_path_ease_in;
    const lv_opa_t target = in ? LV_OPA_COVER : LV_OPA_TRANSP;

    /* objects[0] is the time label, handled last because it carries the
     * callback that moves the change to its next phase. */
    for (size_t i = 1; i < n; ++i) {
        if (objects[i] != nullptr) {
            animate(objects[i], anim_opa_cb, lv_obj_get_style_opa(objects[i], LV_PART_MAIN), target,
                    duration, path);
        }
    }
    if (compact && _notif_list != nullptr) {
        animate(_notif_list, anim_translate_y_cb, lv_obj_get_style_translate_y(_notif_list, LV_PART_MAIN),
                in ? 0 : LIST_SHIFT / 2, duration, path);
    }
    /* Opening, everything travels up; closing, everything travels down. */
    const int clock_away = compact ? SMALL_CLOCK_SHIFT : BIG_CLOCK_SHIFT;
    animate(_time_label, anim_translate_y_cb, lv_obj_get_style_translate_y(_time_label, LV_PART_MAIN),
            in ? 0 : clock_away, duration, path);
    animate(_time_label, anim_opa_cb, lv_obj_get_style_opa(_time_label, LV_PART_MAIN), target,
            duration, path, in ? on_fade_in_done : on_fade_out_done);
}

void SquarelineDemo::on_fade_out_done(lv_anim_t *)
{
    auto *self = SquarelineDemo::requestInstance();
    if (self == nullptr || self->_phase != ListPhase::OUT) {
        return;
    }
    self->_phase = ListPhase::IN;
    /* Swap while nothing is visible: the font change and the hidden rows cost
     * nothing on screen. */
    self->apply_list_state(self->_list_shown);

    lv_obj_t *objects[8] = {};
    const size_t n = self->layout_objects(self->_compact, objects);
    for (size_t i = 0; i < n; ++i) {
        if (objects[i] != nullptr) {
            lv_obj_set_style_opa(objects[i], LV_OPA_TRANSP, 0);
        }
    }
    /* The incoming view starts where the outgoing one was heading, so the
     * motion reads as one continuous movement. */
    if (self->_compact) {
        lv_obj_set_style_translate_y(self->_time_label, SMALL_CLOCK_SHIFT, 0);
        if (self->_notif_list != nullptr) {
            lv_obj_set_style_translate_y(self->_notif_list, LIST_SHIFT, 0);
        }
    } else {
        lv_obj_set_style_translate_y(self->_time_label, BIG_CLOCK_SHIFT, 0);
    }
    self->fade_layout(self->_compact, true);
}

void SquarelineDemo::on_fade_in_done(lv_anim_t *)
{
    auto *self = SquarelineDemo::requestInstance();
    if (self == nullptr || self->_phase != ListPhase::IN) {
        return;
    }
    self->_phase = ListPhase::NONE;
    /* Back on the clock with cards still waiting: the badge settles in with a
     * small pop, so the eye follows the list into it. */
    if (!self->_compact && self->_notif_badge != nullptr &&
            !lv_obj_has_flag(self->_notif_badge, LV_OBJ_FLAG_HIDDEN) && self->can_animate()) {
        animate(self->_notif_badge, anim_scale_cb, 200, LV_SCALE_NONE, BADGE_POP_MS,
                lv_anim_path_overshoot);
    }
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
 *   inside the ring. The count pill sits below the list, at ~y406-436.
 * Compact clock occupies y 22-53, then the list, then the count pill. */
constexpr int NOTIF_LIST_W = 276;
constexpr int NOTIF_LIST_Y = 62;
/* Cap, not a fixed size: the list wraps its cards and only scrolls once they no
 * longer fit. */
constexpr int NOTIF_LIST_MAX_H = 340;
/* Bottom-aligned pill offset. At y 406-436 the ring's inner chord is still
 * ~212 px, wider than "8 notifications" plus its padding. */
constexpr int NOTIF_COUNT_BOTTOM = 30;
constexpr int NOTIF_CARD_W = NOTIF_LIST_W - 24;
/* All card text is font_notify_20 (24 px line): 16 px was below the ~20 px
 * floor for wrist-distance reading on this panel (watchOS footnote ~ 2 mm).
 * app row 24 + gap 1 + title 24 + gap 1 + body 48 + pad 16 */
constexpr int NOTIF_CARD_H = 114;
constexpr int NOTIF_BODY_LINE_H = 24;
/* Gap between cards; an entering or leaving card pulls it in with a negative
 * top margin so the neighbours glide instead of jumping the last 8 px. */
constexpr int NOTIF_GAP = 8;
/* Horizontal drag that dismisses. Below the 10 px scroll threshold a drag scrolls;
 * above this one it removes the card. */
constexpr int NOTIF_SWIPE_PX = 60;
/* Card surface. A touch lighter than the face's tiles so cards lift off the
 * black, with a hairline edge that turns accent while a card is open. */
constexpr uint32_t NOTIF_BG = 0x161618;
constexpr uint32_t NOTIF_BG_PRESSED = 0x222226;
constexpr uint32_t NOTIF_BORDER = 0x26262A;
constexpr uint32_t NOTIF_TITLE_COLOR = 0xF2F2F7;
constexpr uint32_t NOTIF_BODY_COLOR = 0xA7A7AD;
constexpr uint32_t NOTIF_PILL_BG = 0x1C1C1E;
constexpr int NOTIF_RADIUS = 22;

/* Card motion. */
constexpr uint32_t CARD_ENTER_MS = 260;
constexpr uint32_t CARD_LEAVE_MS = 200;
constexpr uint32_t CARD_RESIZE_MS = 220;
constexpr uint32_t CARD_SPRING_MS = 280;
constexpr uint32_t CARD_FLY_MS = 170;
/* A new card's edge glows accent and cools to the normal hairline. */
constexpr uint32_t CARD_GLOW_MS = 1600;
/* Fully opaque at rest, fading to this as the card is dragged out. */
constexpr lv_opa_t DRAG_MIN_OPA = 90;
constexpr int DRAG_FADE_PX = 180;

/* Drag state. One pointer, so one dragged card at a time. */
lv_obj_t *g_drag_card = nullptr;
lv_point_t g_drag_origin = {0, 0};
lv_obj_t *g_pressed_card = nullptr;
/* LVGL still sends CLICKED when a quick horizontal drag is released, which
 * would open or close the card the finger just threw. */
lv_obj_t *g_swallow_click = nullptr;

void anim_translate_x(void *obj, int32_t value)
{
    lv_obj_set_style_translate_x(static_cast<lv_obj_t *>(obj), value, 0);
}

void anim_height_cb(void *obj, int32_t value)
{
    lv_obj_set_height(static_cast<lv_obj_t *>(obj), value);
}

void anim_margin_top_cb(void *obj, int32_t value)
{
    lv_obj_set_style_margin_top(static_cast<lv_obj_t *>(obj), value, 0);
}

void anim_glow_cb(void *obj, int32_t value)
{
    lv_obj_set_style_border_color(
        static_cast<lv_obj_t *>(obj),
        lv_color_mix(lv_color_hex(ACCENT), lv_color_hex(NOTIF_BORDER), static_cast<uint8_t>(value)),
        0);
}

lv_opa_t drag_opa(int dx)
{
    const int d = LV_MIN(abs(dx), DRAG_FADE_PX);
    return static_cast<lv_opa_t>(LV_OPA_COVER - (LV_OPA_COVER - DRAG_MIN_OPA) * d / DRAG_FADE_PX);
}

/* "now", "4m", "2h", "3d": how long ago the card arrived. Measured on the tick,
 * so it works before the phone has set the clock. */
void format_age(char *out, size_t size, uint32_t posted_ms)
{
    const uint32_t s = lv_tick_elaps(posted_ms) / 1000;
    if (s < 60) {
        snprintf(out, size, "now");
    } else if (s < 3600) {
        snprintf(out, size, "%um", static_cast<unsigned>(s / 60));
    } else if (s < 86400) {
        snprintf(out, size, "%uh", static_cast<unsigned>(s / 3600));
    } else {
        snprintf(out, size, "%ud", static_cast<unsigned>(s / 86400));
    }
}

/* Background and edge ease between rest, pressed and open instead of snapping. */
const lv_style_transition_dsc_t *card_transition()
{
    static const lv_style_prop_t props[] = {
        LV_STYLE_BG_COLOR, LV_STYLE_BORDER_COLOR, LV_STYLE_BORDER_OPA, LV_STYLE_PROP_INV,
    };
    static lv_style_transition_dsc_t dsc;
    static bool ready = false;
    if (!ready) {
        lv_style_transition_dsc_init(&dsc, props, lv_anim_path_ease_out, 140, 0, nullptr);
        ready = true;
    }
    return &dsc;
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

/* The collapsed look: two ellipsised lines, content centred in the fixed card. */
void collapse_body(lv_obj_t *card)
{
    auto *body = static_cast<lv_obj_t *>(lv_obj_get_user_data(card));
    if (body != nullptr) {
        lv_label_set_long_mode(body, LV_LABEL_LONG_DOT);
        lv_obj_set_height(body, collapsed_body_height(body));
    }
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
}

/* The card's age label: last child of the app row (see build_notification_card). */
lv_obj_t *card_age_label(lv_obj_t *card)
{
    lv_obj_t *row = lv_obj_get_child(card, 0);
    return row != nullptr ? lv_obj_get_child(row, -1) : nullptr;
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
    /* A spring-back still running must not leave a translate behind. A card
     * that is already flying off or leaving is not clickable any more, so it
     * never gets here and its exit cannot be cancelled half way. */
    lv_anim_delete(card, anim_translate_x);
    if (auto *self = SquarelineDemo::requestInstance(); self != nullptr) {
        self->touch_list();
    }
    g_pressed_card = card;
    g_drag_card = nullptr;
    g_swallow_click = nullptr;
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
        /* The press tint would ride along with the drag; the fade below is the
         * feedback now. */
        lv_obj_remove_state(card, LV_STATE_PRESSED);
    }
    /* translate_x is a transform, so the flex layout and the neighbouring cards
     * are untouched while the finger moves. Fading with distance shows the card
     * is on its way out before the finger lifts. */
    lv_anim_delete(card, anim_opa_cb);
    lv_obj_set_style_translate_x(card, dx, 0);
    lv_obj_set_style_opa(card, drag_opa(dx), 0);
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
    g_swallow_click = card;

    lv_indev_t *indev = lv_indev_active();
    lv_point_t now = g_drag_origin;
    if (indev != nullptr) {
        lv_indev_get_point(indev, &now);
    }
    const int dx = now.x - g_drag_origin.x;
    if (abs(dx) < NOTIF_SWIPE_PX) {
        /* Not far enough: spring back, with a little overshoot so it settles
         * like something with weight instead of stopping dead. */
        animate(card, anim_translate_x, dx, 0, CARD_SPRING_MS, lv_anim_path_overshoot);
        animate(card, anim_opa_cb, lv_obj_get_style_opa(card, LV_PART_MAIN), LV_OPA_COVER,
                CARD_SPRING_MS / 2, lv_anim_path_ease_out);
        return;
    }
    /* Far enough: keep going the way it was thrown, fading out, then dismiss.
     * The card stops taking input now so a second touch cannot cancel the
     * exit half way. Deleting it from the completion callback keeps the event
     * dispatch valid. */
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
    const int target = dx > 0 ? (NOTIF_LIST_W + NOTIF_CARD_W)
                      : -(NOTIF_LIST_W + NOTIF_CARD_W);
    animate(card, anim_opa_cb, lv_obj_get_style_opa(card, LV_PART_MAIN), LV_OPA_TRANSP,
            CARD_FLY_MS, lv_anim_path_ease_out);
    animate(card, anim_translate_x, dx, target, CARD_FLY_MS, lv_anim_path_ease_out,
    [](lv_anim_t *anim) {
        auto *obj = static_cast<lv_obj_t *>(lv_anim_get_user_data(anim));
        // The face owns every card, and it is a singleton.
        auto *self = SquarelineDemo::requestInstance();
        if (self != nullptr && obj != nullptr) {
            self->dismiss_card(obj);
        }
    });
}

lv_obj_t *SquarelineDemo::detach_card(size_t at)
{
    if (at >= _notif_count_n) {
        return nullptr;
    }
    lv_obj_t *card = _notif_cards[at];
    for (size_t i = at; i + 1 < _notif_count_n; ++i) {
        _notif_cards[i] = _notif_cards[i + 1];
    }
    _notif_cards[_notif_count_n - 1] = nullptr;
    --_notif_count_n;
    /* Clearing the pointer is not enough on its own: the expanded card could
     * otherwise be addressed after its body was freed. */
    if (_notif_open == card) {
        _notif_open = nullptr;
    }
    if (g_drag_card == card) {
        g_drag_card = nullptr;
    }
    if (g_swallow_click == card) {
        g_swallow_click = nullptr;
    }
    if (g_pressed_card == card) {
        g_pressed_card = nullptr;
    }
    return card;
}

void SquarelineDemo::retire_card(lv_obj_t *card, bool fade)
{
    if (card == nullptr) {
        return;
    }
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
    /* Off screen there is nothing to watch: remove it at once. */
    if (!_list_shown || !can_animate()) {
        lv_obj_delete(card);
        return;
    }
    /* The card is already out of the model and the widget array; it lives on
     * only to close its gap. Shrinking the height (and swallowing the gap with
     * a negative margin) lets the cards below slide up into the space. */
    if (fade) {
        animate(card, anim_opa_cb, lv_obj_get_style_opa(card, LV_PART_MAIN), LV_OPA_TRANSP,
                CARD_LEAVE_MS, lv_anim_path_ease_out);
    }
    animate(card, anim_margin_top_cb, 0, -NOTIF_GAP, CARD_LEAVE_MS, lv_anim_path_ease_in_out);
    animate(card, anim_height_cb, lv_obj_get_height(card), 0, CARD_LEAVE_MS,
    lv_anim_path_ease_in_out, [](lv_anim_t *anim) {
        auto *obj = static_cast<lv_obj_t *>(lv_anim_get_user_data(anim));
        if (obj != nullptr) {
            lv_obj_delete(obj);
        }
    });
}

void SquarelineDemo::enter_card(lv_obj_t *card)
{
    /* Grows from nothing at the top of the list, pushing the others down, and
     * fades in; its edge then cools from accent to the normal hairline so the
     * newest card is easy to spot for a moment. */
    lv_obj_set_style_opa(card, LV_OPA_TRANSP, 0);
    animate(card, anim_margin_top_cb, -NOTIF_GAP, 0, CARD_ENTER_MS, lv_anim_path_ease_out);
    animate(card, anim_height_cb, 0, NOTIF_CARD_H, CARD_ENTER_MS, lv_anim_path_ease_out);
    animate(card, anim_opa_cb, LV_OPA_TRANSP, LV_OPA_COVER, CARD_ENTER_MS, lv_anim_path_ease_out);
    animate(card, anim_glow_cb, LV_OPA_COVER, LV_OPA_TRANSP, CARD_GLOW_MS, lv_anim_path_ease_in);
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
    detach_card(at);
    /* Already faded out by the fly-off; only its gap is left to close. */
    retire_card(card, false);
    relayout_notifications();
    if (_dismiss_handler != nullptr) {
        _dismiss_handler(key);
    }
}

void SquarelineDemo::set_card_expanded(lv_obj_t *card, bool expanded)
{
    auto *body = static_cast<lv_obj_t *>(lv_obj_get_user_data(card));
    if (body == nullptr) {
        return;
    }
    const bool animated = _list_shown && can_animate();
    lv_anim_delete(card, anim_height_cb);
    const int32_t from = lv_obj_get_height(card);

    if (expanded) {
        lv_obj_add_state(card, LV_STATE_CHECKED);
        /* Open: the card wraps the text exactly. The body gets a measured height
         * rather than LV_SIZE_CONTENT, and the card follows it. Top-aligned while
         * it grows, so the text is revealed downward like a drawer. */
        lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
        lv_obj_set_height(body, expanded_body_height(body));
        lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        lv_obj_update_layout(card);
        const int32_t target = LV_MAX(lv_obj_get_height(card), NOTIF_CARD_H);
        if (!animated || target == from) {
            lv_obj_set_height(card, target);
            return;
        }
        animate(card, anim_height_cb, from, target, CARD_RESIZE_MS, lv_anim_path_ease_in_out,
        [](lv_anim_t *anim) {
            /* A card opened near the bottom grows past the list's edge; bring
             * the whole of it into view. */
            auto *obj = static_cast<lv_obj_t *>(lv_anim_get_user_data(anim));
            if (obj != nullptr) {
                lv_obj_scroll_to_view(obj, LV_ANIM_ON);
            }
        });
        return;
    }

    lv_obj_remove_state(card, LV_STATE_CHECKED);
    if (!animated || from == NOTIF_CARD_H) {
        collapse_body(card);
        lv_obj_set_height(card, NOTIF_CARD_H);
        return;
    }
    /* Close like a drawer: the wrapped text stays while the card shrinks over
     * it, and only then goes back to two ellipsised lines. */
    animate(card, anim_height_cb, from, NOTIF_CARD_H, CARD_RESIZE_MS, lv_anim_path_ease_in_out,
    [](lv_anim_t *anim) {
        auto *obj = static_cast<lv_obj_t *>(lv_anim_get_user_data(anim));
        if (obj != nullptr) {
            collapse_body(obj);
        }
    });
}

void SquarelineDemo::on_card_clicked(lv_event_t *event)
{
    auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
    if (g_swallow_click == card) {
        g_swallow_click = nullptr;
        return;
    }
    auto *self = SquarelineDemo::requestInstance();
    if (self == nullptr || lv_obj_get_user_data(card) == nullptr ||
            !lv_obj_has_flag(card, LV_OBJ_FLAG_CLICKABLE)) {
        return;
    }
    if (self->_notif_open != nullptr && self->_notif_open != card) {
        /* One open card at a time; both move together. */
        self->set_card_expanded(self->_notif_open, false);
    }
    if (self->_notif_open == card) {
        self->set_card_expanded(card, false);
        self->_notif_open = nullptr;
        return;
    }
    self->set_card_expanded(card, true);
    self->_notif_open = card;
}

lv_obj_t *SquarelineDemo::build_notification_card(const NotifRecord &rec)
{
    const uint8_t *icon = rec.has_icon ? rec.icon : nullptr;

    lv_obj_t *card = lv_obj_create(_notif_list);
    lv_obj_remove_style_all(card);
    lv_obj_set_width(card, NOTIF_CARD_W);
    /* Fixed height when collapsed, so every card lines up. set_card_expanded
     * grows it to fit the wrapped body while a card is open, because the card
     * does not scroll and would otherwise clip it. */
    lv_obj_set_height(card, NOTIF_CARD_H);
    lv_obj_set_style_bg_color(card, lv_color_hex(NOTIF_BG), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, NOTIF_RADIUS, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(NOTIF_BORDER), 0);
    /* Pressed: the surface lifts a shade. Open: the hairline turns accent. Both
     * ease in and out through card_transition(). */
    lv_obj_set_style_bg_color(card, lv_color_hex(NOTIF_BG_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(card, lv_color_hex(ACCENT), LV_STATE_CHECKED);
    lv_obj_set_style_border_opa(card, LV_OPA_60, LV_STATE_CHECKED);
    lv_obj_set_style_transition(card, card_transition(), 0);
    lv_obj_set_style_transition(card, card_transition(), LV_STATE_PRESSED);
    lv_obj_set_style_transition(card, card_transition(), LV_STATE_CHECKED);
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

    /* App row: optional icon, the app name, and on the right how long ago it
     * came in. Sharing one row keeps the full width for title and body. */
    lv_obj_t *app_row = lv_obj_create(card);
    lv_obj_remove_style_all(app_row);
    lv_obj_set_width(app_row, NOTIF_CARD_W - 28);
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
    /* Takes whatever the icon and the age leave, and ellipsises inside it. */
    lv_obj_set_flex_grow(app_label, 1);
    /* One line: DOTS only ellipsises when the object has a height to overflow,
     * so a content-sized label would silently wrap instead. */
    lv_obj_set_height(app_label, lv_font_get_line_height(&font_notify_20));
    lv_label_set_long_mode(app_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(app_label, rec.app);

    /* Must stay the row's last child: card_age_label() finds it there. */
    lv_obj_t *age_label = lv_label_create(app_row);
    lv_obj_set_style_text_font(age_label, &font_notify_20, 0);
    lv_obj_set_style_text_color(age_label, lv_color_hex(SECONDARY), 0);
    char age[12] = {};
    format_age(age, sizeof(age), rec.posted_ms);
    lv_label_set_text(age_label, age);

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
    lv_label_set_text(title_label, rec.title);

    lv_obj_t *body_label = lv_label_create(card);
    lv_obj_set_style_text_font(body_label, &font_notify_20, 0);
    lv_obj_set_style_text_color(body_label, lv_color_hex(NOTIF_BODY_COLOR), 0);
    lv_obj_set_width(body_label, NOTIF_CARD_W - 28);
    /* DOTS ellipsises at the object's own height, not at a max_height style
     * (.lv_label.c: max_h comes from the content area). */
    lv_obj_set_height(body_label, collapsed_body_height(body_label));
    lv_label_set_long_mode(body_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(body_label, rec.text);
    /* Setting the text may change whether the body is empty; re-apply. */
    lv_obj_set_height(body_label, collapsed_body_height(body_label));
    /* set_card_expanded needs the body to switch its long mode. */
    lv_obj_set_user_data(card, body_label);

    return card;
}

void SquarelineDemo::refresh_card_ages(void)
{
    char age[12] = {};
    for (size_t i = 0; i < _notif_count_n && i < _notif_model_n; ++i) {
        format_age(age, sizeof(age), _notif_records[i].posted_ms);
        /* Only rewritten when the text moves on, about once a minute. */
        set_label_text(card_age_label(_notif_cards[i]), age);
    }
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

void SquarelineDemo::replace_card(size_t at)
{
    if (_notif_list == nullptr || at >= _notif_count_n || at >= _notif_model_n) {
        return;
    }
    /* Only this card is rebuilt, in its own slot: the others keep their place,
     * scroll position and open state, and nothing flickers. */
    lv_obj_t *old = _notif_cards[at];
    lv_obj_t *card = build_notification_card(_notif_records[at]);
    lv_obj_move_to_index(card, lv_obj_get_index(old));
    if (_notif_open == old) {
        _notif_open = nullptr;
    }
    if (g_drag_card == old) {
        g_drag_card = nullptr;
    }
    if (g_swallow_click == old) {
        g_swallow_click = nullptr;
    }
    if (g_pressed_card == old) {
        g_pressed_card = nullptr;
    }
    lv_obj_delete(old);
    _notif_cards[at] = card;
}

bool SquarelineDemo::upsert_notification(uint32_t key, const char *app, const char *title,
                                         const char *text, const uint8_t *icon, bool quiet)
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
        /* An edit is usually new content (the next message in a thread). */
        rec.posted_ms = lv_tick_get();
        /* The widgets are only there while the face is up, so rebuild only then.
         * Otherwise the model is the whole story and run() renders it. */
        if (_notif_list != nullptr) {
            if (_notif_count_n == _notif_model_n) {
                replace_card(i);
            } else {
                rebuild_cards();
            }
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
    rec.posted_ms = lv_tick_get();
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
            lv_obj_delete(detach_card(NOTIF_MAX - 1));
        }
        lv_obj_t *card = build_notification_card(rec);
        lv_obj_move_to_index(card, 0);
        for (size_t i = _notif_count_n; i > 0; --i) {
            _notif_cards[i] = _notif_cards[i - 1];
        }
        _notif_cards[0] = card;
        ++_notif_count_n;
        /* With the list already up the new card slides in at the top. With the
         * clock up, the short look below brings the whole list in instead. */
        if (_list_shown && can_animate()) {
            enter_card(card);
            lv_obj_scroll_to_y(_notif_list, 0, LV_ANIM_ON);
        } else {
            lv_obj_scroll_to_y(_notif_list, 0, LV_ANIM_OFF);
        }
        /* A new card on the face gets a short look, then the clock comes back
         * with the badge showing it is still waiting. This also relays the
         * list out (count pill, badge). A quiet insert (re-sync) only relays
         * it out, so the badge count is right without opening the list. */
        if (quiet) {
            relayout_notifications();
        } else {
            open_notification_list(true);
        }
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
        const bool aligned = _notif_list != nullptr && _notif_count_n == _notif_model_n;
        remove_record_at(i);
        if (_notif_list == nullptr) {
            return;
        }
        if (!aligned) {
            rebuild_cards();
            return;
        }
        /* Cleared on the phone: the card fades and folds away in place. */
        retire_card(detach_card(i), true);
        relayout_notifications();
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
    if (_notif_list != nullptr) {
        /* Every child of the list is a card, including any still animating out
         * after leaving the array. */
        lv_obj_clean(_notif_list);
    }
    for (size_t i = 0; i < NOTIF_MAX; ++i) {
        _notif_cards[i] = nullptr;
    }
    _notif_count_n = 0;
    _notif_open = nullptr;
    g_drag_card = nullptr;
    g_pressed_card = nullptr;
    g_swallow_click = nullptr;
    relayout_notifications();
}

void SquarelineDemo::rebuild_cards(void)
{
    if (_notif_list == nullptr) {
        return;
    }
    lv_obj_clean(_notif_list);
    for (size_t i = 0; i < NOTIF_MAX; ++i) {
        _notif_cards[i] = nullptr;
    }
    _notif_open = nullptr;
    g_drag_card = nullptr;
    g_pressed_card = nullptr;
    g_swallow_click = nullptr;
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
        lv_obj_t *card = build_notification_card(_notif_records[i]);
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
    const bool show = any && _list_open;
    if (show != _list_shown) {
        _list_shown = show;
        transition_list(show);
        return;
    }
    if (_phase == ListPhase::OUT) {
        /* Mid-change, before the swap: leave visibility to the transition and
         * only keep the numbers right. */
        update_notif_count();
        return;
    }
    apply_list_state(show);
}

void SquarelineDemo::update_notif_count(void)
{
    if (_notif_count == nullptr) {
        return;
    }
    char text[24] = {};
    snprintf(text, sizeof(text), "%u notifications", static_cast<unsigned>(_notif_count_n));
    set_label_text(_notif_count, text);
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
    lv_obj_set_style_pad_row(_notif_list, NOTIF_GAP, 0);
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

    /* Count pill below the list, hidden until there is more than one card.
     * Bottom-aligned: it is page context for the list, not a header, and the
     * compact clock already owns the top of the face. */
    _notif_count = lv_label_create(screen);
    lv_obj_set_style_text_font(_notif_count, &font_notify_20, 0);
    lv_obj_set_style_text_color(_notif_count, lv_color_hex(SECONDARY), 0);
    lv_obj_set_style_bg_color(_notif_count, lv_color_hex(NOTIF_PILL_BG), 0);
    lv_obj_set_style_bg_opa(_notif_count, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(_notif_count, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(_notif_count, 14, 0);
    lv_obj_set_style_pad_ver(_notif_count, 3, 0);
    lv_obj_align(_notif_count, LV_ALIGN_BOTTOM_MID, 0, -NOTIF_COUNT_BOTTOM);
    lv_obj_add_flag(_notif_count, LV_OBJ_FLAG_HIDDEN);
}

void SquarelineDemo::build_notification_badge(lv_obj_t *screen)
{
    /* Unread badge at 12 o'clock, above the date: a bell and the count in an
     * accent-edged pill on a faint accent wash. Quieter than the solid accent
     * block it replaces, so the time stays the first thing the eye lands on,
     * while the accent edge still reads at a glance. The visible pill is
     * 92 x 48; the hit area is extended to >= 72 px tall. At y 46..94 the bezel
     * chord is > 280 px, so it sits well inside. */
    _notif_badge = lv_obj_create(screen);
    lv_obj_remove_style_all(_notif_badge);
    lv_obj_set_size(_notif_badge, BADGE_W, BADGE_H);
    lv_obj_align(_notif_badge, LV_ALIGN_TOP_MID, 0, BADGE_Y);
    lv_obj_set_style_radius(_notif_badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(_notif_badge, lv_color_hex(ACCENT), 0);
    lv_obj_set_style_bg_opa(_notif_badge, LV_OPA_20, 0);
    lv_obj_set_style_border_color(_notif_badge, lv_color_hex(ACCENT), 0);
    lv_obj_set_style_border_width(_notif_badge, 2, 0);
    lv_obj_set_style_bg_opa(_notif_badge, LV_OPA_40, LV_STATE_PRESSED);
    lv_obj_set_layout(_notif_badge, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(_notif_badge, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(_notif_badge, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(_notif_badge, 8, 0);
    /* Pops around its own centre (see sync_badge). */
    lv_obj_set_style_transform_pivot_x(_notif_badge, BADGE_W / 2, 0);
    lv_obj_set_style_transform_pivot_y(_notif_badge, BADGE_H / 2, 0);
    lv_obj_remove_flag(_notif_badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_notif_badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(_notif_badge, (TOUCH_MIN - BADGE_H) / 2 + 4);
    lv_obj_add_event_cb(_notif_badge, on_badge_clicked, LV_EVENT_CLICKED, this);

    lv_obj_t *bell = lv_label_create(_notif_badge);
    lv_label_set_text_static(bell, LV_SYMBOL_BELL);
    lv_obj_set_style_text_font(bell, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(bell, lv_color_hex(ACCENT), 0);
    lv_obj_remove_flag(bell, LV_OBJ_FLAG_CLICKABLE);

    _notif_badge_label = lv_label_create(_notif_badge);
    lv_label_set_text_static(_notif_badge_label, "");
    lv_obj_set_style_text_font(_notif_badge_label, &font_face_text_32, 0);
    lv_obj_set_style_text_color(_notif_badge_label, lv_color_white(), 0);
    lv_obj_remove_flag(_notif_badge_label, LV_OBJ_FLAG_CLICKABLE);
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
    g_swallow_click = nullptr;
    /* With delete_objects the clock labels live on, so they must come back
     * fully drawn and in place; without it only the animations are dropped. */
    stop_transition(delete_objects);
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
    _list_shown = false;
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
    /* The recycler deletes the tick timer after this; screen_wake must not
     * keep a pointer to it. */
    if (s_face_tick_timer != nullptr) {
        brookesia::screen_wake::clear_dark_timer(s_face_tick_timer);
        s_face_tick_timer = nullptr;
    }
    /* On close the core deletes the screen and everything on it, sometimes only
     * after the screen is unloaded, so the widgets must not be deleted here. The
     * pointers are dropped so a notification arriving before the next run() only
     * updates the model instead of writing into freed objects. */
    drop_notification_widgets(false);
    /* The quick settings panel goes with the screen too; run() builds a new one. */
    _qs_closing = false;
    _qs_panel = nullptr;
    _qs_column = nullptr;
    _wifi_switch = nullptr;
    _ble_switch = nullptr;
    _brightness_slider = nullptr;
    _wifi_icon = nullptr;
    _ble_icon = nullptr;
    _wifi_sub = nullptr;
    _ble_sub = nullptr;
    return true;
}

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, SquarelineDemo, APP_NAME, []()
{
    return std::shared_ptr<SquarelineDemo>(SquarelineDemo::requestInstance(), [](SquarelineDemo * p) {});
})

} // namespace esp_brookesia::apps