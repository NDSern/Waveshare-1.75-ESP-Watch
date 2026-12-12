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
/* 10 Hz while lit so the ring creeps rather than steps: at 5 Hz a short timer
 * moved in visible 2-3 degree jumps. Each tick only repaints the sliver of arc
 * that changed, and the dark period below is unchanged. */
constexpr uint32_t TICK_PERIOD_MS = 100;
/* The countdown timer is stretched while the panel is dark; one second is the
 * finest resolution the display needs then, and it keeps the idle wake count
 * down while a timer runs in the background. */
constexpr uint32_t TICK_PERIOD_DARK_MS = 1000;
/* Alert flash period: one half-cycle lit, one dimmed (1 Hz).
 *
 * In front, the whole screen flashes through the panel's brightness register
 * (screen_wake::set_brightness_cap), not by restyling widgets. Toggling the
 * arc and digits used to reach the glass as a top-to-bottom wipe of 12-row
 * strips (single small draw buffer, no tearing-effect pin); a brightness
 * write is one QSPI command, repaints nothing and changes every pixel at
 * once. Behind another app the battery ring pulses instead, so the flash
 * never fights another app's own brightness cap (navigation). */
constexpr uint32_t BLINK_PERIOD_MS = 500;
/* Brightness of the dim half of the flash, 0-100. Low enough to read as a
 * clear flash against the user's level, high enough that the Stop button
 * stays visible in the dark phase. */
constexpr int ALERT_FLASH_DIM_PCT = 12;
constexpr int STOP_W = 168;
/* How long a finished timer holds the panel lit and pulses the ring before it
 * lets the display sleep normally. The alert stays pending (and keeps counting)
 * until dismissed; it just stops burning the battery on an unattended watch. */
constexpr int64_t ALERT_ATTENTION_US = 60LL * 1000000LL;
/* Arc on the rim, inside the 3 px battery ring: leaves the middle for digits,
 * caption and two 72 px (~7 mm) buttons. */
constexpr int ARC_D = 420;
constexpr int ARC_W = 10;
/* Arc resolution: one step per 0.1 degree. */
constexpr int32_t ARC_MAX = 3600;
/* Views slide up this far as they appear (no fade: a full-screen opacity
 * change would need a full-screen layer). */
constexpr int VIEW_ENTER_DY = 18;
constexpr uint32_t VIEW_ENTER_MS = 200;
constexpr int CTRL_W = 104;
constexpr int CTRL_H = 72;
constexpr int CTRL_DX = 60;
constexpr int CTRL_DY = 82;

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

/* The watch-wide palette (face, quick settings, Settings): true black, the
 * same card grey and the same secondary text, instead of a blue-tinted set
 * of its own. */
constexpr uint32_t COLOR_BG = 0x000000;
constexpr uint32_t COLOR_CELL = 0x161618;
constexpr uint32_t COLOR_CELL_PRESSED = 0x222226;
constexpr uint32_t COLOR_ACCENT = 0x27C1A8;
constexpr uint32_t COLOR_TEXT = 0xFFFFFF;
constexpr uint32_t COLOR_MUTED = 0x8E8E93;
constexpr uint32_t COLOR_ALERT = 0xFF453A;
constexpr uint32_t COLOR_ARC_TRACK = 0x1C1C1E;
constexpr uint32_t COLOR_ROLLER_SELECTED = 0x222226;

void view_enter_anim_cb(void *obj, int32_t value)
{
    lv_obj_set_style_translate_y(static_cast<lv_obj_t *>(obj), value, LV_PART_MAIN);
}

/* Slide a view that was just unhidden into place. Only while the panel is lit:
 * a dark panel would render frames nobody sees. */
void animate_view_in(lv_obj_t *view)
{
    lv_anim_delete(view, view_enter_anim_cb);
    if (!brookesia::screen_wake::is_screen_on()) {
        lv_obj_set_style_translate_y(view, 0, LV_PART_MAIN);
        return;
    }
    view_enter_anim_cb(view, VIEW_ENTER_DY);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, view);
    lv_anim_set_exec_cb(&a, view_enter_anim_cb);
    lv_anim_set_values(&a, VIEW_ENTER_DY, 0);
    lv_anim_set_duration(&a, VIEW_ENTER_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}
constexpr uint32_t COLOR_ON_ACCENT = 0x04221D;
constexpr uint32_t COLOR_ON_ALERT = 0x2A0705;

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
    } else if (_state.load() == State::Running || _state.load() == State::Paused) {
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
    setFlashDim(false);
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
    setFlashDim(false);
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
    } else if (_state.load() == State::Alert && !_alert_quiet) {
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
    lv_obj_set_style_bg_color(_roller_min, lv_color_hex(COLOR_ROLLER_SELECTED), LV_PART_SELECTED);
    lv_obj_set_style_bg_color(_roller_sec, lv_color_hex(COLOR_ROLLER_SELECTED), LV_PART_SELECTED);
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
    lv_obj_set_size(_progress_arc, ARC_D, ARC_D);
    lv_obj_center(_progress_arc);
    lv_arc_set_rotation(_progress_arc, 270);
    lv_arc_set_bg_angles(_progress_arc, 0, 360);
    lv_arc_set_range(_progress_arc, 0, ARC_MAX);
    lv_arc_set_value(_progress_arc, ARC_MAX);
    lv_obj_remove_style(_progress_arc, nullptr, LV_PART_KNOB);
    lv_obj_remove_flag(_progress_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(_progress_arc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_arc_width(_progress_arc, ARC_W, LV_PART_MAIN);
    lv_obj_set_style_arc_width(_progress_arc, ARC_W, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(_progress_arc, lv_color_hex(COLOR_ARC_TRACK), LV_PART_MAIN);
    lv_obj_set_style_arc_color(_progress_arc, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(_progress_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_opa(_progress_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(_progress_arc, true, LV_PART_INDICATOR);

    _countdown_label = lv_label_create(_running_view);
    lv_label_set_text(_countdown_label, "00:00");
    lv_obj_set_style_text_font(_countdown_label, &lv_font_montserrat_44, LV_PART_MAIN);
    lv_obj_set_style_text_color(_countdown_label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_align(_countdown_label, LV_ALIGN_CENTER, 0, -16);
    _last_text[0] = '\0';

    /* Context line: the set duration while counting, "Paused", or "Time's up". */
    _caption_label = lv_label_create(_running_view);
    lv_label_set_text(_caption_label, "");
    lv_obj_set_style_text_font(_caption_label, &lv_font_montserrat_22, LV_PART_MAIN);
    lv_obj_set_style_text_color(_caption_label, lv_color_hex(COLOR_MUTED), LV_PART_MAIN);
    lv_obj_align(_caption_label, LV_ALIGN_CENTER, 0, -74);

    /* Visible controls, as on commercial watches: secondary action on the
     * left (Cancel), primary on the right (Pause / Resume); the alert shows
     * only Stop, centred (syncControls).
     * The double tap still dismisses a finished timer from any app. */
    auto make_ctrl = [this](int dx, lv_event_cb_t cb, lv_obj_t **label_out) {
        lv_obj_t *button = lv_button_create(_running_view);
        lv_obj_set_size(button, CTRL_W, CTRL_H);
        lv_obj_align(button, LV_ALIGN_CENTER, dx, CTRL_DY);
        lv_obj_set_style_radius(button, CTRL_H / 2, LV_PART_MAIN);
        lv_obj_set_style_shadow_width(button, 0, LV_PART_MAIN);
        lv_obj_set_style_bg_color(button, lv_color_hex(COLOR_CELL), LV_PART_MAIN);
        lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, this);
        lv_obj_t *label = lv_label_create(button);
        lv_obj_set_style_text_font(label, &lv_font_montserrat_22, LV_PART_MAIN);
        lv_obj_center(label);
        *label_out = label;
        return button;
    };
    _left_button = make_ctrl(-CTRL_DX, leftButtonCb, &_left_label);
    _right_button = make_ctrl(CTRL_DX, rightButtonCb, &_right_label);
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
    _caption_label = nullptr;
    _left_button = nullptr;
    _left_label = nullptr;
    _right_button = nullptr;
    _right_label = nullptr;
    /* The core owns the app screen and deletes it with the app; the widgets
     * above are all its children. */
}

void Timer::showPresets()
{
    if (_presets_view == nullptr) {
        return;
    }
    const bool was_hidden = lv_obj_has_flag(_presets_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(_presets_view, LV_OBJ_FLAG_HIDDEN);
    if (was_hidden) {
        animate_view_in(_presets_view);
    }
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
    const bool was_hidden = lv_obj_has_flag(_editor_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(_presets_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(_editor_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(_running_view, LV_OBJ_FLAG_HIDDEN);
    if (was_hidden) {
        animate_view_in(_editor_view);
    }
    releaseKeepAwake();
}

void Timer::showRunning()
{
    if (_running_view == nullptr) {
        return;
    }
    const bool was_hidden = lv_obj_has_flag(_running_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(_presets_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(_editor_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(_running_view, LV_OBJ_FLAG_HIDDEN);
    if (was_hidden) {
        animate_view_in(_running_view);
    }
    syncControls();
    updateRunningView();
    /* The user asked for the panel to stay lit for the whole countdown, but
     * only while they are looking at it: keep_awake is released on pause so a
     * backgrounded timer does not hold the display on. A paused timer is not
     * going anywhere, so it lets the panel sleep. */
    if (_foreground) {
        brookesia::screen_wake::set_keep_awake(_state.load() == State::Running);
    }
}

void Timer::setCountdownText(const char *text)
{
    /* lv_label_set_text() invalidates even for identical text, and the tick
     * runs at 5 Hz; only repaint when the second actually changes. */
    if (_countdown_label == nullptr || strcmp(_last_text, text) == 0) {
        return;
    }
    snprintf(_last_text, sizeof(_last_text), "%s", text);
    lv_label_set_text(_countdown_label, text);
}

void Timer::syncControls()
{
    if (_left_label == nullptr || _right_label == nullptr) {
        return;
    }
    const State state = _state.load();
    uint32_t primary_bg = COLOR_ACCENT;
    uint32_t primary_fg = COLOR_ON_ACCENT;
    uint32_t arc_col = COLOR_ACCENT;
    uint32_t digits_col = COLOR_TEXT;
    uint32_t caption_col = COLOR_MUTED;
    char caption[40] = "";

    /* Alert has one action, Stop, as a wide button in the middle; the
     * counting states have Cancel on the left and Pause/Resume on the right. */
    if (state == State::Alert) {
        lv_obj_add_flag(_left_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(_right_button, STOP_W);
        lv_obj_align(_right_button, LV_ALIGN_CENTER, 0, CTRL_DY);
    } else {
        lv_obj_remove_flag(_left_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(_right_button, CTRL_W);
        lv_obj_align(_right_button, LV_ALIGN_CENTER, CTRL_DX, CTRL_DY);
    }

    if (state == State::Alert) {
        lv_label_set_text(_right_label, "Stop");
        primary_bg = COLOR_ALERT;
        primary_fg = COLOR_ON_ALERT;
        arc_col = COLOR_ALERT;
        digits_col = COLOR_ALERT;
        caption_col = COLOR_ALERT;
        snprintf(caption, sizeof(caption), "Time's up");
    } else {
        lv_label_set_text(_left_label, LV_SYMBOL_CLOSE);
        if (state == State::Paused) {
            lv_label_set_text(_right_label, LV_SYMBOL_PLAY);
            arc_col = COLOR_MUTED;
            digits_col = COLOR_MUTED;
            snprintf(caption, sizeof(caption), "Paused");
        } else {
            lv_label_set_text(_right_label, LV_SYMBOL_PAUSE);
            char total[24];
            format_clock(_duration_us.load() / 1000000, total, sizeof(total));
            snprintf(caption, sizeof(caption), "of %s", total);
        }
    }
    lv_obj_set_style_text_font(_left_label, &lv_font_montserrat_28, LV_PART_MAIN);
    lv_obj_set_style_text_font(_right_label,
                               state == State::Alert ? &lv_font_montserrat_22
                                                     : &lv_font_montserrat_28,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(_left_label, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_set_style_bg_color(_right_button, lv_color_hex(primary_bg), LV_PART_MAIN);
    lv_obj_set_style_text_color(_right_label, lv_color_hex(primary_fg), LV_PART_MAIN);
    if (_progress_arc != nullptr) {
        lv_obj_set_style_arc_color(_progress_arc, lv_color_hex(arc_col), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(_progress_arc, LV_OPA_COVER, LV_PART_INDICATOR);
    }
    if (_countdown_label != nullptr) {
        lv_obj_set_style_text_color(_countdown_label, lv_color_hex(digits_col), LV_PART_MAIN);
        lv_obj_set_style_text_opa(_countdown_label, LV_OPA_COVER, LV_PART_MAIN);
    }
    if (_caption_label != nullptr) {
        lv_label_set_text(_caption_label, caption);
        lv_obj_set_style_text_color(_caption_label, lv_color_hex(caption_col), LV_PART_MAIN);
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
    const bool was_running = _state.load() == State::Running ||
                             _state.load() == State::Paused;
    _deadline_us.store(0);
    _duration_us.store(0);
    _paused_remaining_us.store(0);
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
    /* The alert owns the arc and the digits (full red arc, count-up). */
    if (_state.load() == State::Alert) {
        updateAlertView();
        return;
    }
    const int64_t duration = _duration_us.load();
    int64_t remaining_us;
    if (_state.load() == State::Paused) {
        remaining_us = _paused_remaining_us.load();
    } else {
        remaining_us = _deadline_us.load() - esp_timer_get_time();
    }
    if (remaining_us < 0) {
        remaining_us = 0;
    }
    /* Round up: a 30 s timer should read 00:30 on the first frame, not 00:29. */
    const int64_t remaining_s = (remaining_us + 999999) / 1000000;
    char text[32];
    format_clock(remaining_s, text, sizeof(text));
    setCountdownText(text);

    if (_progress_arc != nullptr && duration > 0) {
        int64_t value = remaining_us * ARC_MAX / duration;
        if (value < 0) {
            value = 0;
        } else if (value > ARC_MAX) {
            value = ARC_MAX;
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
    if (self->_state.load() == State::Alert) {
        if (!self->_alert_quiet &&
                esp_timer_get_time() - self->_alert_start_us >= ALERT_ATTENTION_US) {
            self->quietAlert();
        }
        self->updateAlertView();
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

void Timer::pauseCountdown()
{
    if (_state.load() != State::Running) {
        return;
    }
    int64_t remaining = _deadline_us.load() - esp_timer_get_time();
    if (remaining <= 0) {
        enterAlert();
        return;
    }
    _paused_remaining_us.store(remaining);
    _state.store(State::Paused);
    disarmTickTimer();
    showRunning();
    updateAlertHandler();
    ESP_LOGI(TAG, "Timer paused: %lld ms left", static_cast<long long>(remaining / 1000));
}

void Timer::resumeCountdown()
{
    if (_state.load() != State::Paused) {
        return;
    }
    _deadline_us.store(esp_timer_get_time() + _paused_remaining_us.load());
    _paused_remaining_us.store(0);
    _state.store(State::Running);
    armTickTimer();
    showRunning();
    updateAlertHandler();
    ESP_LOGI(TAG, "Timer resumed");
}

void Timer::leftButtonCb(lv_event_t *event)
{
    auto *self = static_cast<Timer *>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    switch (self->_state.load()) {
    case State::Running:
    case State::Paused:
        self->stopCountdown();
        self->showPresets();
        break;
    default:
        break;
    }
}

void Timer::rightButtonCb(lv_event_t *event)
{
    auto *self = static_cast<Timer *>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    switch (self->_state.load()) {
    case State::Alert:
        self->exitAlert();
        break;
    case State::Running:
        self->pauseCountdown();
        break;
    case State::Paused:
        self->resumeCountdown();
        break;
    default:
        break;
    }
}

/* ---- end of countdown -------------------------------------------------- */

void Timer::updateAlertView()
{
    if (_countdown_label == nullptr || _state.load() != State::Alert) {
        return;
    }
    /* Count up from zero in red, like commercial watch timers: it shows how
     * long ago the timer went off, and the once-a-second change of a label-sized
     * area is all the motion the screen needs. */
    int64_t over_s = (esp_timer_get_time() - _alert_start_us) / 1000000;
    if (over_s < 0) {
        over_s = 0;
    }
    if (over_s > MAX_DURATION_S) {
        over_s = MAX_DURATION_S;
    }
    char clock[24];
    format_clock(over_s, clock, sizeof(clock));
    char text[32];
    snprintf(text, sizeof(text), "-%s", clock);
    setCountdownText(text);
}

void Timer::quietAlert()
{
    /* The attention window is over: stop holding the panel lit and stop the
     * ring pulse, but keep the alert pending so the user still finds it (and
     * how long ago it fired) the next time they look. */
    _alert_quiet = true;
    if (_blink_timer != nullptr) {
        lv_timer_delete(_blink_timer);
        _blink_timer = nullptr;
    }
    brookesia::system_status::clear_battery_ring_pulse();
    setFlashDim(false);
    brookesia::screen_wake::set_keep_awake(false);
    ESP_LOGI(TAG, "Timer alert unattended for %lld s; letting the display sleep",
             static_cast<long long>(ALERT_ATTENTION_US / 1000000));
}

void Timer::setFlashDim(bool dim)
{
    /* Only ever moves the cap this app set; 100 lifts it back to the user's
     * own brightness (screen_wake keeps that setting untouched). */
    if (dim == _flash_dimmed) {
        return;
    }
    _flash_dimmed = dim;
    brookesia::screen_wake::set_brightness_cap(dim ? ALERT_FLASH_DIM_PCT : 100);
}

void Timer::applyAlertVisuals()
{
    /* Restyle the run view in place: full red arc, "Time's up", a red
     * count-up and one Stop button. Nothing is created, so there is no overlay
     * to route taps through. The widgets stay still; the flash is brightness
     * only (blinkTimerCb). */
    if (_running_view == nullptr) {
        return;
    }
    if (_progress_arc != nullptr) {
        lv_arc_set_value(_progress_arc, ARC_MAX);
    }
    if (_presets_view != nullptr) {
        lv_obj_add_flag(_presets_view, LV_OBJ_FLAG_HIDDEN);
    }
    if (_editor_view != nullptr) {
        lv_obj_add_flag(_editor_view, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_remove_flag(_running_view, LV_OBJ_FLAG_HIDDEN);
    _last_text[0] = '\0';
    syncControls();
    updateAlertView();
}

void Timer::startAlertBlink()
{
    /* In front the whole panel flashes (brightness); behind another app the
     * battery ring pulses (blinkTimerCb). Once the attention window has passed
     * nothing flashes. */
    if (_alert_quiet) {
        return;
    }
    _alert_lit = true;
    if (!_foreground) {
        brookesia::system_status::set_battery_ring_pulse(false);
    } else {
        /* Back in front after pulsing the ring from behind another app: the
         * ring goes back to normal and the brightness flash takes over. */
        brookesia::system_status::clear_battery_ring_pulse();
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
    _paused_remaining_us.store(0);
    _alert_start_us = esp_timer_get_time();
    _alert_quiet = false;
    /* The tick keeps running: it advances the count-up and ends the
     * attention window. */
    armTickTimer();

    if (_foreground) {
        applyAlertVisuals();
    }
    startAlertBlink();

    /* Both calls matter: wake lights a dark panel, and keep_awake stops the
     * idle path from dimming it again during the attention window. */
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
    setFlashDim(false);
    const bool was_alert = _state.load() == State::Alert;
    if (was_alert) {
        _state.store(State::Idle);
    }
    _alert_quiet = false;
    _deadline_us.store(0);
    _duration_us.store(0);
    disarmTickTimer();
    brookesia::screen_wake::set_keep_awake(false);
    syncControls();
    updateAlertHandler();
    if (_foreground) {
        showPresets();
    }
    if (was_alert) {
        ESP_LOGI(TAG, "Timer alert dismissed");
    }
}

void Timer::updateAlertHandler()
{
    /* The double tap only dismisses a pending alert, which must work from any
     * app since the ring is all that is visible there. While counting, the
     * on-screen Pause/Cancel buttons are the controls: a double tap there
     * would race two button clicks (pause + resume) against a stop. */
    const bool want = _state.load() == State::Alert;
    /* Always re-arm, even when the answer did not change: set_lit_double_tap_
     * handler() also drops the pending half-pair, so a tap taken a moment
     * before the countdown expired cannot complete a pair on the first tap of
     * the alert. */
    _handler_installed = want;
    brookesia::screen_wake::set_lit_double_tap_handler(want ? &Timer::onDoubleTap : nullptr);
}

void Timer::onDoubleTap()
{
    if (_instance == nullptr) {
        return;
    }
    if (_instance->_state.load() == State::Alert) {
        _instance->exitAlert();
    }
}

void Timer::blinkTimerCb(lv_timer_t *timer)
{
    auto *self = static_cast<Timer *>(lv_timer_get_user_data(timer));
    if (self == nullptr) {
        return;
    }
    /* Nothing to animate while the panel is dark; the phase resumes on wake.
     * Never leave the cap down across a dark period. */
    if (!brookesia::screen_wake::is_screen_on()) {
        self->setFlashDim(false);
        return;
    }
    lv_indev_t *indev = lv_indev_active();
    const bool pressed =
        indev != nullptr && lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED;
    if (self->_foreground) {
        /* Flash the whole screen with the panel brightness: no widget is
         * touched, so nothing repaints and there is no strip wipe. The ring is
         * left steady (repainting its 464 px square would be that wipe). A
         * finger on the glass holds the lit phase so Stop is easy to see. */
        if (pressed) {
            self->_alert_lit = true;
        } else {
            self->_alert_lit = !self->_alert_lit;
        }
        self->setFlashDim(!self->_alert_lit);
        return;
    }
    self->setFlashDim(false);
    /* Backgrounded, the ring is the only Timer element on screen, so it is the
     * one thing that pulses. Hold still while a finger is down so a repaint in
     * flight cannot cost the press that completes a dismissing double tap. */
    if (pressed) {
        return;
    }
    self->_alert_lit = !self->_alert_lit;
    brookesia::system_status::set_battery_ring_pulse(!self->_alert_lit);
}

} // namespace esp_brookesia::apps

