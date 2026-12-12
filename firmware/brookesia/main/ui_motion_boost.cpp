/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */
#include "ui_motion_boost.hpp"

#include "esp_log.h"
#include "esp_pm.h"
#include "misc/lv_timer_private.h"  // period of the stock timers, to restore it

namespace {

constexpr const char *TAG = "MotionBoost";

/* ~60 Hz while moving. The panel and the 24-row strip buffer cannot always keep
 * up with a full-screen change, but a card or list area renders well inside it
 * at 240 MHz, and LVGL simply skips a beat when a frame runs long. */
constexpr uint32_t MOTION_PERIOD_MS = 16;
/* How long the boost outlives the last moving frame. Covers the gap between a
 * finger lifting and a scroll throw or snap animation starting. */
constexpr uint32_t HOLD_MS = 250;
/* Longest stretch animations alone may hold full speed. Every face transition
 * finishes in well under a second; only something that loops (a spinner) gets
 * near this. A new touch starts a fresh episode. */
constexpr uint32_t ANIM_ONLY_CAP_MS = 2500;
/* Lit touch-read period, matching screen_wake's TOUCH_PERIOD_LIT_MS. */
constexpr uint32_t TOUCH_PERIOD_LIT_MS = 33;

lv_display_t *s_display = nullptr;
esp_pm_lock_handle_t s_cpu_lock = nullptr;
lv_timer_t *s_release_timer = nullptr;
uint32_t s_refr_period_idle = LV_DEF_REFR_PERIOD;
uint32_t s_anim_period_idle = LV_DEF_REFR_PERIOD;
bool s_screen_on = true;
bool s_boosted = false;
/* Animations have held the boost too long without a touch; ignore them until
 * they all end or a finger comes back. */
bool s_anim_capped = false;
uint32_t s_episode_ms = 0;

bool any_pointer_pressed()
{
    for (lv_indev_t *indev = lv_indev_get_next(nullptr); indev != nullptr;
            indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_display(indev) != s_display ||
                lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
            continue;
        }
        if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
            return true;
        }
    }
    return false;
}

/* Touch read cadence follows the boost only while lit: screen_wake owns the
 * timer (paused, 50 ms) while the panel is dark and must not be overridden. */
void set_touch_period(uint32_t period_ms)
{
    if (!s_screen_on) {
        return;
    }
    for (lv_indev_t *indev = lv_indev_get_next(nullptr); indev != nullptr;
            indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_display(indev) != s_display ||
                lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
            continue;
        }
        lv_timer_t *timer = lv_indev_get_read_timer(indev);
        if (timer != nullptr) {
            lv_timer_set_period(timer, period_ms);
        }
    }
}

void set_render_periods(bool fast)
{
    lv_timer_t *refr = lv_display_get_refr_timer(s_display);
    if (refr != nullptr) {
        lv_timer_set_period(refr, fast ? MOTION_PERIOD_MS : s_refr_period_idle);
    }
    lv_timer_t *anim = lv_anim_get_timer();
    if (anim != nullptr) {
        lv_timer_set_period(anim, fast ? MOTION_PERIOD_MS : s_anim_period_idle);
    }
    set_touch_period(fast ? MOTION_PERIOD_MS : TOUCH_PERIOD_LIT_MS);
}

void boost_on()
{
    if (s_boosted) {
        return;
    }
    s_boosted = true;
    s_episode_ms = lv_tick_get();
    if (s_cpu_lock != nullptr) {
        esp_pm_lock_acquire(s_cpu_lock);
    }
    set_render_periods(true);
}

void boost_off()
{
    if (!s_boosted) {
        return;
    }
    s_boosted = false;
    if (s_cpu_lock != nullptr) {
        esp_pm_lock_release(s_cpu_lock);
    }
    set_render_periods(false);
    if (s_release_timer != nullptr) {
        lv_timer_pause(s_release_timer);
    }
}

void arm_release()
{
    if (s_release_timer != nullptr) {
        lv_timer_reset(s_release_timer);
        lv_timer_resume(s_release_timer);
    }
}

/* Runs at the start of every refresh-timer tick, dirty or not, so it sees a
 * finger or an animation within one period of it starting. */
void on_refresh_start(lv_event_t *)
{
    if (!s_screen_on) {
        return;
    }
    const bool pressed = any_pointer_pressed();
    const bool animating = lv_anim_count_running() > 0;
    if (!animating) {
        s_anim_capped = false;
    }
    if (pressed) {
        s_anim_capped = false;
        s_episode_ms = lv_tick_get();
    } else if (animating && s_boosted && !s_anim_capped &&
               lv_tick_elaps(s_episode_ms) >= ANIM_ONLY_CAP_MS) {
        s_anim_capped = true;
        ESP_LOGI(TAG, "animation-only boost capped");
    }
    const bool moving = pressed || (animating && !s_anim_capped);
    if (!moving) {
        return;
    }
    boost_on();
    arm_release();
}

void on_release_timer(lv_timer_t *)
{
    /* A long animation renders on every frame and keeps re-arming this timer
     * through on_refresh_start; getting here means nothing has moved for
     * HOLD_MS, or the animation cap was reached. */
    boost_off();
}

}  // namespace

void ui_motion_boost_start(lv_display_t *display)
{
    if (display == nullptr || s_display != nullptr) {
        return;
    }
    s_display = display;
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "ui_motion", &s_cpu_lock) != ESP_OK) {
        s_cpu_lock = nullptr;
        ESP_LOGW(TAG, "no PM lock: animations stay at the idle clock");
    }
    lv_timer_t *refr = lv_display_get_refr_timer(display);
    if (refr != nullptr && refr->period > 0) {
        s_refr_period_idle = refr->period;
    }
    lv_timer_t *anim = lv_anim_get_timer();
    if (anim != nullptr && anim->period > 0) {
        s_anim_period_idle = anim->period;
    }
    s_release_timer = lv_timer_create(on_release_timer, HOLD_MS, nullptr);
    if (s_release_timer != nullptr) {
        lv_timer_pause(s_release_timer);
    }
    lv_display_add_event_cb(display, on_refresh_start, LV_EVENT_REFR_START, nullptr);
}

void ui_motion_boost_set_screen_on(bool on)
{
    /* Mark dark before releasing: screen_wake has already taken the touch-read
     * timer over for the dark cadence, and restoring the lit period here would
     * undo that. It sets the lit period itself on the next wake. */
    s_screen_on = on;
    if (!on) {
        boost_off();
    }
    s_anim_capped = false;
}
