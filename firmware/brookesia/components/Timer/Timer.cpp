/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Timer.hpp"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "screen_wake.hpp"
#include "system_status.hpp"

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:Timer"
#include "esp_lib_utils.h"

LV_IMG_DECLARE(img_app_timer);

namespace {

constexpr char TAG[] = "Timer";

/* Display geometry. The panel is a 466 px circle with a 233 px bezel radius;
 * the battery ring paints the outer 3 px, so content stays inside ~226 px.
 * Presets are circles to read like a clock face: two 112 px cells plus a 10 px
 * gap span 234 px, and the widest corners land at r~214 inside the bezel. */
constexpr int PRESET_CELL_D = 112;
constexpr int PRESET_GAP = 10;
/* 2*112 + 10 = 234 needed; 244 leaves slack so the flex wrap can never fall
 * back to one column on an off-by-a-few-pixels rendering difference. */
constexpr int PRESET_VIEW_W = 244;
/* Four rows of 112 plus three 10 px gaps is 478 px, well past this viewport, so
 * the grid scrolls instead of clipping the last row. */
constexpr int PRESET_VIEW_H = 320;

constexpr int64_t MAX_DURATION_S = 99 * 60 + 59;
constexpr uint32_t TICK_PERIOD_MS = 200;
/* The countdown timer is stretched while the panel is dark; one second is the
 * finest resolution the display needs then, and it keeps the idle wake count
 * down while a timer runs in the background. */
constexpr uint32_t TICK_PERIOD_DARK_MS = 1000;
/* The end-of-timer pulse: elements go dim, then back to full colour. 500 ms is
 * a slow heartbeat. At the 80 ms it started as, the red arc and the red digits
 * vanished and returned 12.5 times a second, which reads as the whole screen
 * strobe-flashing and saturates the LVGL task hard enough that touch samples
 * are dropped - the reason stopping used to need several taps. */
constexpr uint32_t BLINK_PERIOD_MS = 500;
/* Dimmed, never hidden: "blink" here means the elements lose brightness, not
 * that they disappear. 50% is the floor: at the 30% this started as, the red
 * arc blended to 1.65:1 against black - indistinguishable from off, which read
 * as flashing rather than pulsing. This stays visible while clearly dimmer. */
constexpr lv_opa_t ALERT_DIM_OPA = LV_OPA_50;

/* Manual editor opening position: one minute. Starting from 00:00 would leave
 * the Start button inert until the user turned a roller, and a dead button on a
 * watch reads as broken. */
constexpr uint32_t EDITOR_DEFAULT_MINUTES = 1;

struct Preset {
    const char *label;
    int64_t seconds;
};

constexpr Preset PRESETS[] = {
    {"30 s", 30},
    {"1 m", 60},
    {"2 m", 120},
    {"3 m", 180},
    {"5 m", 300},
    {"10 m", 600},
    {"15 m", 900},
};

constexpr int PRESET_COUNT = static_cast<int>(sizeof(PRESETS) / sizeof(PRESETS[0]));

constexpr uint32_t COLOR_BG = 0x05060A;
constexpr uint32_t COLOR_CELL = 0x161821;
constexpr uint32_t COLOR_CELL_PRESSED = 0x232633;
constexpr uint32_t COLOR_ACCENT = 0x27C1A8;
constexpr uint32_t COLOR_TEXT = 0xF2F4F8;
constexpr uint32_t COLOR_MUTED = 0x9BA0AE;
constexpr uint32_t COLOR_ALERT = 0xFF453A;

void format_clock(int64_t seconds, char *buffer, size_t capacity)
{
    if (seconds < 0) {
        seconds = 0;
    }
    /* Minutes are not capped at 59 in the running view: a 59:59 timer that
     * finishes reads 00:00, but a manual 99 minute entry must show 99:00. */
    const int64_t minutes = seconds / 60;
    const int64_t remainder = seconds % 60;
    snprintf(buffer, capacity, "%02lld:%02lld",
             static_cast<long long>(minutes), static_cast<long long>(remainder));
}

} // namespace

namespace esp_brookesia::apps {

Timer *Timer::_instance = nullptr;

Timer *Timer::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (!_instance) {
        _instance = new Timer(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

Timer::Timer(bool use_status_bar, bool use_navigation_bar)
    : App("Timer", &img_app_timer, true, use_status_bar, use_navigation_bar)
{
}

Timer::~Timer()
{
    releaseKeepAwake();
    destroyUi();
    exitAlert();
    if (_tick_timer != nullptr) {
        brookesia::screen_wake::clear_dark_timer(_tick_timer);
        lv_timer_delete(_tick_timer);
        _tick_timer = nullptr;
    }
    _instance = nullptr;
}

bool Timer::init()
{
    /* The countdown tick timer outlives the UI: it has to keep firing while the
     * user is in another app, because a timer that only counts while visible is
     * useless. It is created once here and merely paused when idle. */
    if (_tick_timer == nullptr) {
        _tick_timer = lv_timer_create(tickTimerCb, TICK_PERIOD_MS, this);
        if (_tick_timer == nullptr) {
            return false;
        }
        lv_timer_pause(_tick_timer);
        brookesia::screen_wake::set_dark_timer(
            _tick_timer, TICK_PERIOD_MS, TICK_PERIOD_DARK_MS
        );
    }
    _state.store(State::Idle);
    _deadline_us.store(0);
    _duration_us.store(0);
    return true;
}

bool Timer::deinit()
{
    stopCountdown();
    exitAlert();
    destroyUi();
    if (_tick_timer != nullptr) {
        brookesia::screen_wake::clear_dark_timer(_tick_timer);
        lv_timer_delete(_tick_timer);
        _tick_timer = nullptr;
    }
    return true;
}

bool Timer::run()
{
    destroyUi();
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(COLOR_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    buildUi();
    _foreground = true;

    /* Re-entering while a timer runs rebuilds the running view from the
     * deadline; a finished countdown shows the alert in the same view; anything
     * else gets the last view the user had (or the presets). */
    if (_state.load() == State::Alert) {
        /* The widgets were just rebuilt, and if the alert fired while this app
         * was backgrounded they were never styled at all. Apply the alert look
         * and (re)start the blink; the state itself is already Alert. */
        applyAlertVisuals();
        startAlertBlink();
    } else if (_state.load() == State::Running) {
        showRunning();
    } else if (_state.load() == State::Editing) {
        showEditor();
    } else {
        showPresets();
    }
    updateAlertHandler();
    return true;
}

bool Timer::back()
{
    return notifyCoreClosed();
}

bool Timer::close()
{
    /* Leaving the app does not stop the countdown: the user asked for it to
     * keep running and alert at zero from wherever they are. */
    _foreground = false;
    if (_state.load() != State::Alert) {
        releaseKeepAwake();
    }
    /* The blink timer keeps running while Alert: it drives the battery ring,
     * which is all that is visible once this view is gone. Its widget writes
     * are null-guarded. */
    updateAlertHandler();
    destroyUi();
    return true;
}

bool Timer::pause()
{
    _foreground = false;
    if (_state.load() != State::Alert) {
        releaseKeepAwake();
    }
    updateAlertHandler();
    return true;
}

bool Timer::resume()
{
    _foreground = true;
    if (_state.load() == State::Running) {
        brookesia::screen_wake::set_keep_awake(true);
    } else if (_state.load() == State::Alert) {
        applyAlertVisuals();
        startAlertBlink();
    }
    updateAlertHandler();
    return true;
}

void Timer::buildUi()
{
    lv_obj_t *screen = lv_screen_active();

    /* ---- presets ------------------------------------------------------- */
    _presets_view = lv_obj_create(screen);
    lv_obj_set_size(_presets_view, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(_presets_view, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_opa(_presets_view, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_all(_presets_view, 0, LV_PART_MAIN);
    lv_obj_remove_flag(_presets_view, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(_presets_view);
    lv_label_set_text(title, "Timer");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 46);

    lv_obj_t *grid = lv_obj_create(_presets_view);
    lv_obj_set_size(grid, PRESET_VIEW_W, PRESET_VIEW_H);
    lv_obj_align(grid, LV_ALIGN_TOP_MID, 0, 92);
    lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_opa(grid, LV_OPA_TRANSP, LV_PART_MAIN);
    /* A transparent border still consumes layout space: the theme's card style
     * gives every lv_obj a 2 px border, which ate 4 px of the grid's content box
     * and made two 112 px cells plus the gap wrap onto separate rows. Zero the
     * width, not just the opacity. */
    lv_obj_set_style_border_width(grid, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(grid, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_row(grid, PRESET_GAP, LV_PART_MAIN);
    lv_obj_set_style_pad_column(grid, PRESET_GAP, LV_PART_MAIN);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    /* Rows scroll: eight cells at 58 px need 256 px in a 250 px viewport, and
     * the row count only grows if presets are added later. The scrollbar is
     * hidden because on a round screen it would sit off the bezel edge. */
    lv_obj_set_scroll_dir(grid, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(grid, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(grid, LV_OBJ_FLAG_SCROLL_ELASTIC);

    for (int i = 0; i < PRESET_COUNT; ++i) {
        lv_obj_t *cell = lv_button_create(grid);
        lv_obj_set_size(cell, PRESET_CELL_D, PRESET_CELL_D);
        lv_obj_set_style_bg_color(cell, lv_color_hex(COLOR_CELL), LV_PART_MAIN);
        lv_obj_set_style_bg_color(cell, lv_color_hex(COLOR_CELL_PRESSED), static_cast<lv_style_selector_t>(LV_PART_MAIN) | static_cast<lv_style_selector_t>(LV_STATE_PRESSED));
        lv_obj_set_style_radius(cell, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_border_opa(cell, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_shadow_width(cell, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(cell, 0, LV_PART_MAIN);
        lv_obj_add_event_cb(cell, presetEventCb, LV_EVENT_CLICKED,
                            reinterpret_cast<void *>(static_cast<intptr_t>(PRESETS[i].seconds)));

        lv_obj_t *label = lv_label_create(cell);
        lv_label_set_text(label, PRESETS[i].label);
        lv_obj_set_style_text_font(label, &lv_font_montserrat_22, LV_PART_MAIN);
        lv_obj_set_style_text_color(label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
        lv_obj_center(label);
    }

    lv_obj_t *custom = lv_button_create(grid);
    lv_obj_set_size(custom, PRESET_CELL_D, PRESET_CELL_D);
    lv_obj_set_style_bg_color(custom, lv_color_hex(COLOR_CELL), LV_PART_MAIN);
    lv_obj_set_style_bg_color(custom, lv_color_hex(COLOR_CELL_PRESSED), static_cast<lv_style_selector_t>(LV_PART_MAIN) | static_cast<lv_style_selector_t>(LV_STATE_PRESSED));
    lv_obj_set_style_radius(custom, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_border_width(custom, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(custom, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(custom, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(custom, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(custom, customEventCb, LV_EVENT_CLICKED, this);

    lv_obj_t *custom_label = lv_label_create(custom);
    lv_label_set_text(custom_label, "Custom");
    lv_obj_set_style_text_font(custom_label, &lv_font_montserrat_22, LV_PART_MAIN);
    lv_obj_set_style_text_color(custom_label, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_center(custom_label);

    /* ---- manual editor ------------------------------------------------- */
    _editor_view = lv_obj_create(screen);
    lv_obj_set_size(_editor_view, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(_editor_view, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_opa(_editor_view, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_all(_editor_view, 0, LV_PART_MAIN);
    lv_obj_remove_flag(_editor_view, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_editor_view, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *editor_title = lv_label_create(_editor_view);
    lv_label_set_text(editor_title, "Set timer");
    lv_obj_set_style_text_font(editor_title, &lv_font_montserrat_28, LV_PART_MAIN);
    lv_obj_set_style_text_color(editor_title, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_align(editor_title, LV_ALIGN_TOP_MID, 0, 46);

    /* Two rollers, minutes and seconds: a flick spins a whole range, a tap
     * nudges one step, and no keyboard is needed on a 466 px circle. */
    char buff[512];
    size_t used = 0;
    for (int m = 0; m <= 99; ++m) {
        used += snprintf(buff + used, sizeof(buff) - used, "%02d\n", m);
    }
    buff[used > 0 ? used - 1 : 0] = '\0';
    _roller_min = lv_roller_create(_editor_view);
    lv_roller_set_options(_roller_min, buff, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(_roller_min, 3);
    lv_roller_set_selected(_roller_min, EDITOR_DEFAULT_MINUTES, LV_ANIM_OFF);
    lv_obj_set_width(_roller_min, 104);
    lv_obj_align(_roller_min, LV_ALIGN_CENTER, -60, -42);

    used = 0;
    for (int s = 0; s <= 59; ++s) {
        used += snprintf(buff + used, sizeof(buff) - used, "%02d\n", s);
    }
    buff[used > 0 ? used - 1 : 0] = '\0';
    _roller_sec = lv_roller_create(_editor_view);
    lv_roller_set_options(_roller_sec, buff, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(_roller_sec, 3);
    lv_obj_set_width(_roller_sec, 104);
    lv_obj_align(_roller_sec, LV_ALIGN_CENTER, 60, -42);

    const lv_font_t *roller_font = &lv_font_montserrat_28;
    lv_obj_set_style_text_font(_roller_min, roller_font, LV_PART_MAIN);
    lv_obj_set_style_text_font(_roller_sec, roller_font, LV_PART_MAIN);
    lv_obj_set_style_text_font(_roller_min, roller_font, LV_PART_SELECTED);
    lv_obj_set_style_text_font(_roller_sec, roller_font, LV_PART_SELECTED);
    lv_obj_set_style_bg_color(_roller_min, lv_color_hex(COLOR_CELL), LV_PART_MAIN);
    lv_obj_set_style_bg_color(_roller_sec, lv_color_hex(COLOR_CELL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_roller_min, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_roller_sec, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_opa(_roller_min, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_opa(_roller_sec, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_radius(_roller_min, 16, LV_PART_MAIN);
    lv_obj_set_style_radius(_roller_sec, 16, LV_PART_MAIN);
    lv_obj_set_style_text_color(_roller_min, lv_color_hex(COLOR_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_color(_roller_sec, lv_color_hex(COLOR_MUTED), LV_PART_MAIN);
    lv_obj_set_style_text_color(_roller_min, lv_color_hex(COLOR_ACCENT), LV_PART_SELECTED);
    lv_obj_set_style_text_color(_roller_sec, lv_color_hex(COLOR_ACCENT), LV_PART_SELECTED);
    lv_obj_set_style_bg_color(_roller_min, lv_color_hex(0x1D2030), LV_PART_SELECTED);
    lv_obj_set_style_bg_color(_roller_sec, lv_color_hex(0x1D2030), LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(_roller_min, LV_OPA_COVER, LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(_roller_sec, LV_OPA_COVER, LV_PART_SELECTED);

    _start_button = lv_button_create(_editor_view);
    /* 72 px = ~7 mm on this panel, the watchOS/Wear OS minimum touch target. */
    lv_obj_set_size(_start_button, 168, 72);
    lv_obj_align(_start_button, LV_ALIGN_CENTER, 0, 78);
    lv_obj_set_style_bg_color(_start_button, lv_color_hex(COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_radius(_start_button, 36, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(_start_button, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(_start_button, startEventCb, LV_EVENT_CLICKED, this);

    lv_obj_t *start_label = lv_label_create(_start_button);
    lv_label_set_text(start_label, "Start");
    lv_obj_set_style_text_font(start_label, &lv_font_montserrat_22, LV_PART_MAIN);
    lv_obj_set_style_text_color(start_label, lv_color_hex(0x04221D), LV_PART_MAIN);
    lv_obj_center(start_label);

    /* Back out of the editor without starting. A chevron-only button keeps the
     * round screen uncluttered and stops the editor from trapping the user. */
    lv_obj_t *back_button = lv_button_create(_editor_view);
    lv_obj_set_size(back_button, 120, 72);
    lv_obj_align(back_button, LV_ALIGN_BOTTOM_MID, 0, -32);
    lv_obj_set_style_bg_color(back_button, lv_color_hex(COLOR_CELL), LV_PART_MAIN);
    lv_obj_set_style_bg_color(
        back_button, lv_color_hex(COLOR_CELL_PRESSED),
        static_cast<lv_style_selector_t>(LV_PART_MAIN) |
        static_cast<lv_style_selector_t>(LV_STATE_PRESSED)
    );
    lv_obj_set_style_radius(back_button, 36, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(back_button, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(back_button, backToPresetsEventCb, LV_EVENT_CLICKED, this);

    lv_obj_t *back_label = lv_label_create(back_button);
    lv_label_set_text(back_label, "Back");
    lv_obj_set_style_text_font(back_label, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(back_label, lv_color_hex(COLOR_MUTED), LV_PART_MAIN);
    lv_obj_center(back_label);

    /* ---- running ------------------------------------------------------- */
    _running_view = lv_obj_create(screen);
    lv_obj_set_size(_running_view, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(_running_view, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_opa(_running_view, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_all(_running_view, 0, LV_PART_MAIN);
    lv_obj_remove_flag(_running_view, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_running_view, LV_OBJ_FLAG_HIDDEN);

    _progress_arc = lv_arc_create(_running_view);
    lv_obj_set_size(_progress_arc, 300, 300);
    lv_obj_center(_progress_arc);
    lv_arc_set_rotation(_progress_arc, 270);
    lv_arc_set_bg_angles(_progress_arc, 0, 360);
    lv_arc_set_range(_progress_arc, 0, 1000);
    lv_arc_set_value(_progress_arc, 1000);
    lv_obj_remove_style(_progress_arc, nullptr, LV_PART_KNOB);
    lv_obj_remove_flag(_progress_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(_progress_arc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_arc_width(_progress_arc, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(_progress_arc, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(_progress_arc, lv_color_hex(0x1B1D26), LV_PART_MAIN);
    lv_obj_set_style_arc_color(_progress_arc, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(_progress_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_opa(_progress_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(_progress_arc, true, LV_PART_INDICATOR);

    _countdown_label = lv_label_create(_running_view);
    lv_label_set_text(_countdown_label, "00:00");
    lv_obj_set_style_text_font(_countdown_label, &lv_font_montserrat_44, LV_PART_MAIN);
    lv_obj_set_style_text_color(_countdown_label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_center(_countdown_label);

    /* No hint text and no stop button: a double tap anywhere on the glass
     * stops the timer (see Timer::onDoubleTap). */
}

void Timer::destroyUi()
{
    _presets_view = nullptr;
    _editor_view = nullptr;
    _running_view = nullptr;
    _countdown_label = nullptr;
    _progress_arc = nullptr;
    _roller_min = nullptr;
    _roller_sec = nullptr;
    _start_button = nullptr;
    /* The core owns the app screen and deletes it with the app; the widgets
     * above are all its children. */
}

void Timer::showPresets()
{
    if (_presets_view == nullptr) {
        return;
    }
    lv_obj_remove_flag(_presets_view, LV_OBJ_FLAG_HIDDEN);
    if (_editor_view != nullptr) {
        lv_obj_add_flag(_editor_view, LV_OBJ_FLAG_HIDDEN);
    }
    if (_running_view != nullptr) {
        lv_obj_add_flag(_running_view, LV_OBJ_FLAG_HIDDEN);
    }
    releaseKeepAwake();
}

void Timer::showEditor()
{
    if (_editor_view == nullptr) {
        return;
    }
    lv_obj_add_flag(_presets_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(_editor_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(_running_view, LV_OBJ_FLAG_HIDDEN);
    releaseKeepAwake();
}

void Timer::showRunning()
{
    if (_running_view == nullptr) {
        return;
    }
    lv_obj_add_flag(_presets_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(_editor_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(_running_view, LV_OBJ_FLAG_HIDDEN);
    updateRunningView();
    /* The user asked for the panel to stay lit for the whole countdown, but
     * only while they are looking at it: keep_awake is released on pause so a
     * backgrounded timer does not hold the display on. */
    if (_foreground) {
        brookesia::screen_wake::set_keep_awake(true);
    }
}

void Timer::releaseKeepAwake()
{
    if (_state.load() != State::Alert) {
        brookesia::screen_wake::set_keep_awake(false);
    }
}

void Timer::startCountdown(int64_t duration_us)
{
    if (duration_us <= 0) {
        return;
    }
    if (duration_us > MAX_DURATION_S * 1000000LL) {
        duration_us = MAX_DURATION_S * 1000000LL;
    }
    _duration_us.store(duration_us);
    _deadline_us.store(esp_timer_get_time() + duration_us);
    _state.store(State::Running);
    armTickTimer();
    showRunning();
    updateAlertHandler();
    ESP_LOGI(TAG, "Timer started: %lld s", static_cast<long long>(duration_us / 1000000));
}

void Timer::stopCountdown()
{
    const bool was_running = _state.load() == State::Running;
    _deadline_us.store(0);
    _duration_us.store(0);
    if (_state.load() != State::Alert) {
        _state.store(State::Idle);
    }
    disarmTickTimer();
    if (was_running) {
        releaseKeepAwake();
        updateAlertHandler();
        ESP_LOGI(TAG, "Timer stopped");
    }
}

void Timer::updateRunningView()
{
    if (_countdown_label == nullptr) {
        return;
    }
    /* The alert owns the arc and the digits: a full red arc and 00:00. Rebuilding
     * them from the (now zero) deadline would erase that, so leave them alone. */
    if (_state.load() == State::Alert) {
        return;
    }
    const int64_t deadline = _deadline_us.load();
    const int64_t duration = _duration_us.load();
    const int64_t now = esp_timer_get_time();
    int64_t remaining_us = deadline - now;
    if (remaining_us < 0) {
        remaining_us = 0;
    }
    /* Round up: a 30 s timer should read 00:30 on the first frame, not 00:29. */
    const int64_t remaining_s = (remaining_us + 999999) / 1000000;
    char text[16];
    format_clock(remaining_s, text, sizeof(text));
    lv_label_set_text(_countdown_label, text);

    if (_progress_arc != nullptr && duration > 0) {
        int64_t value = remaining_us * 1000 / duration;
        if (value < 0) {
            value = 0;
        } else if (value > 1000) {
            value = 1000;
        }
        lv_arc_set_value(_progress_arc, static_cast<int32_t>(value));
    }
}

void Timer::armTickTimer()
{
    if (_tick_timer != nullptr) {
        lv_timer_reset(_tick_timer);
        lv_timer_resume(_tick_timer);
    }
}

void Timer::disarmTickTimer()
{
    /* The alert has its own blink timer; once both are idle the only timer left
     * running is the one behind a live countdown. */
    if (_tick_timer != nullptr) {
        lv_timer_pause(_tick_timer);
    }
}

void Timer::tickTimerCb(lv_timer_t *timer)
{
    auto *self = static_cast<Timer *>(lv_timer_get_user_data(timer));
    if (self == nullptr) {
        return;
    }
    if (self->_state.load() != State::Running) {
        return;
    }
    const int64_t deadline = self->_deadline_us.load();
    if (deadline != 0 && esp_timer_get_time() >= deadline) {
        /* enterAlert() owns the transition: storing Alert here first would
         * trip its already-alerted guard and skip the restyle, the blink and
         * the ring entirely. */
        self->enterAlert();
        return;
    }
    if (self->_countdown_label != nullptr) {
        self->updateRunningView();
    }
}

void Timer::presetEventCb(lv_event_t *event)
{
    /* The event's user data carries the preset seconds, and there is only one
     * Timer instance, so the singleton supplies the rest. Reusing the widget's
     * own user data would fight the core's bookkeeping on the same slot. */
    if (_instance == nullptr) {
        return;
    }
    const intptr_t seconds =
        reinterpret_cast<intptr_t>(lv_event_get_user_data(event));
    _instance->startCountdown(static_cast<int64_t>(seconds) * 1000000LL);
}

void Timer::customEventCb(lv_event_t *event)
{
    auto *self = static_cast<Timer *>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->_state.store(State::Editing);
    self->showEditor();
}

void Timer::backToPresetsEventCb(lv_event_t *event)
{
    auto *self = static_cast<Timer *>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->_state.store(State::Idle);
    self->showPresets();
}

void Timer::startEventCb(lv_event_t *event)
{
    auto *self = static_cast<Timer *>(lv_event_get_user_data(event));
    if (self == nullptr || self->_roller_min == nullptr || self->_roller_sec == nullptr) {
        return;
    }
    const int64_t minutes = lv_roller_get_selected(self->_roller_min);
    const int64_t seconds = lv_roller_get_selected(self->_roller_sec);
    const int64_t total = minutes * 60 + seconds;
    if (total <= 0) {
        return;
    }
    self->startCountdown(total * 1000000LL);
}

/* ---- end of countdown -------------------------------------------------- */

void Timer::applyAlertVisuals()
{
    /* Restyle whatever widgets exist right now: a full red arc and 00:00.
     * Nothing is created, so there is no overlay to route taps through and no
     * second set of widgets to keep in sync. */
    if (_running_view == nullptr) {
        return;
    }
    if (_progress_arc != nullptr) {
        lv_arc_set_value(_progress_arc, 1000);
        lv_obj_set_style_arc_color(_progress_arc, lv_color_hex(COLOR_ALERT),
                                   LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(_progress_arc, LV_OPA_COVER, LV_PART_INDICATOR);
    }
    if (_countdown_label != nullptr) {
        lv_label_set_text(_countdown_label, "00:00");
        lv_obj_set_style_text_color(_countdown_label, lv_color_hex(COLOR_ALERT),
                                    LV_PART_MAIN);
        lv_obj_set_style_text_opa(_countdown_label, LV_OPA_COVER, LV_PART_MAIN);
    }
    if (_presets_view != nullptr) {
        lv_obj_add_flag(_presets_view, LV_OBJ_FLAG_HIDDEN);
    }
    if (_editor_view != nullptr) {
        lv_obj_add_flag(_editor_view, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_remove_flag(_running_view, LV_OBJ_FLAG_HIDDEN);
}

void Timer::startAlertBlink()
{
    _alert_lit = true;
    /* Backgrounded, the ring is the only element still on screen, so it starts
     * its lit half here. Foreground it stays steady: touching it repaints its
     * 464 px square on the system layer, which LVGL flushes as ~39 strips of 12
     * rows down the panel - a visible top-to-bottom wipe for an element that is
     * only 3 px wide. See blinkTimerCb(). */
    if (!_foreground) {
        brookesia::system_status::set_battery_ring_pulse(false);
    }
    if (_blink_timer == nullptr) {
        _blink_timer = lv_timer_create(blinkTimerCb, BLINK_PERIOD_MS, this);
    } else {
        lv_timer_set_period(_blink_timer, BLINK_PERIOD_MS);
        lv_timer_reset(_blink_timer);
        lv_timer_resume(_blink_timer);
    }
}

void Timer::enterAlert()
{
    if (_state.load() == State::Alert) {
        return;
    }
    _state.store(State::Alert);
    _deadline_us.store(0);
    disarmTickTimer();

    if (_foreground) {
        applyAlertVisuals();
    }
    /* Started in both cases: it is the pulse driver for the ring, which is the
     * only thing on screen when another app is in front. The widget writes are
     * null-guarded, so a backgrounded alert costs one style write per step. */
    startAlertBlink();

    /* Both calls matter: wake lights a dark panel, and keep_awake stops the
     * idle path from dimming it again before the user dismisses. */
    brookesia::screen_wake::request_wake("timer");
    brookesia::screen_wake::set_keep_awake(true);
    updateAlertHandler();
    ESP_LOGI(TAG, "Timer finished; alert shown (foreground=%d)", _foreground ? 1 : 0);
}

void Timer::exitAlert()
{
    if (_blink_timer != nullptr) {
        lv_timer_delete(_blink_timer);
        _blink_timer = nullptr;
    }
    brookesia::system_status::clear_battery_ring_pulse();
    if (_progress_arc != nullptr) {
        lv_obj_set_style_arc_color(_progress_arc, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(_progress_arc, LV_OPA_COVER, LV_PART_INDICATOR);
    }
    if (_countdown_label != nullptr) {
        lv_obj_set_style_text_color(_countdown_label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
        lv_obj_set_style_text_opa(_countdown_label, LV_OPA_COVER, LV_PART_MAIN);
    }
    if (_state.load() == State::Alert) {
        _state.store(State::Idle);
    }
    _deadline_us.store(0);
    _duration_us.store(0);
    brookesia::screen_wake::set_keep_awake(false);
    updateAlertHandler();
    if (_foreground) {
        showPresets();
    }
    ESP_LOGI(TAG, "Timer alert dismissed");
}

void Timer::updateAlertHandler()
{
    /* Only take the double tap while it means something: a running timer in
     * front of the user, or a pending alert (which must be dismissible even if
     * another app is in front, since the ring is all that is visible there).
     * Anywhere else the gesture stays with the app. */
    const State state = _state.load();
    const bool want = (state == State::Alert) || (state == State::Running && _foreground);
    /* Always re-arm, even when the answer did not change: set_lit_double_tap_
     * handler() also drops the pending half-pair, and a tap taken a moment
     * before the countdown expired must not complete a pair on the first tap
     * of the alert. */
    _handler_installed = want;
    brookesia::screen_wake::set_lit_double_tap_handler(want ? &Timer::onDoubleTap : nullptr);
}

void Timer::onDoubleTap()
{
    if (_instance == nullptr) {
        return;
    }
    const State state = _instance->_state.load();
    if (state == State::Alert) {
        _instance->exitAlert();
    } else if (state == State::Running) {
        _instance->stopCountdown();
        if (_instance->_foreground) {
            _instance->showPresets();
        }
    }
}

void Timer::blinkTimerCb(lv_timer_t *timer)
{
    auto *self = static_cast<Timer *>(lv_timer_get_user_data(timer));
    if (self == nullptr) {
        return;
    }
    /* Nothing to animate while the panel is dark, and repainting the 464 px
     * ring for an invisible frame is pure battery. The phase resumes on wake. */
    if (!brookesia::screen_wake::is_screen_on()) {
        return;
    }
    /* Hold the pulse still while a finger is on the glass. Every step repaints
     * the arc's 300 px box, and a repaint in flight is exactly what makes the
     * touch read timer miss the press that would have completed a pair. It also
     * keeps every element frozen together, so a tap never catches them
     * mid-transition. */
    lv_indev_t *indev = lv_indev_active();
    if (indev != nullptr && lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
        return;
    }
    self->_alert_lit = !self->_alert_lit;
    const lv_opa_t opa = self->_alert_lit ? LV_OPA_COVER : ALERT_DIM_OPA;
    /* Why the elements are split by view rather than pulsed all at once.
     *
     * The panel is a QSPI AMOLED with no usable tearing-effect pin and the
     * adapter runs a single 12-row draw buffer in internal RAM (a PSRAM buffer
     * is not usable: esp_lcd's SPI panel IO does not mark queued transfers with
     * SPI_TRANS_DMA_USE_PSRAM, so every flush would need a temporary internal
     * copy). One invalidated rectangle therefore reaches the glass as a series
     * of 12-row strips written top to bottom, and the eye sees that as a wipe.
     *
     * The battery ring on the system layer is a 464 px square - nearly the
     * whole panel - so pulsing it means 39 sequential strip writes and a
     * full-screen wipe on every step, for a 3 px stroke. It is therefore not
     * pulsed while the timer view is in front; it stays at full and the arc and
     * the digits carry the alert. Backgrounded, the ring is the only thing
     * still visible, so it is the one thing that pulses.
     */
    if (self->_foreground) {
        /* Only the two elements that carry the alert dim, and each through a
         * property that blends in place: arc_opa for the stroke and text_opa
         * for the glyphs. Setting the label's own opacity would push it through
         * an intermediate layer for no visible gain. */
        if (self->_progress_arc != nullptr) {
            lv_obj_set_style_arc_opa(self->_progress_arc, opa, LV_PART_INDICATOR);
        }
        if (self->_countdown_label != nullptr) {
            lv_obj_set_style_text_opa(self->_countdown_label, opa, LV_PART_MAIN);
        }
    } else {
        brookesia::system_status::set_battery_ring_pulse(!self->_alert_lit);
    }
}

} // namespace esp_brookesia::apps

