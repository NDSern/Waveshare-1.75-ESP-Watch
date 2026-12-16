/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "screen_wake.hpp"

#include <atomic>
#include <cstring>

// motion_service.hpp is deliberately free of qmi8658.h (the vendor header has a
// broken include guard), so no driver type is needed here.
#include "motion_service.hpp"

#include <cmath>

#include "bsp/esp-bsp.h"
#include "esp_attr.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lv_adapter_input.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

/* Defaults for the options in main/Kconfig.projbuild ("Watch power saving").
 * The real build always defines them; these keep the file self-contained. */
#ifndef CONFIG_WATCH_SCREEN_TIMEOUT_S
#define CONFIG_WATCH_SCREEN_TIMEOUT_S 10
#endif
#ifndef CONFIG_WATCH_NOTIFY_SCREEN_TIMEOUT_S
#define CONFIG_WATCH_NOTIFY_SCREEN_TIMEOUT_S 5
#endif
#ifndef CONFIG_WATCH_DEFAULT_BRIGHTNESS
#define CONFIG_WATCH_DEFAULT_BRIGHTNESS 60
#endif
#if defined(CONFIG_WATCH_DARK_SLOW_TICK) && !defined(CONFIG_WATCH_DARK_IDLE_TICK_MS)
#define CONFIG_WATCH_DARK_IDLE_TICK_MS 250
#endif
#if defined(CONFIG_WATCH_PANEL_SLEEP)
#ifndef CONFIG_WATCH_PANEL_SLEEP_AFTER_S
#define CONFIG_WATCH_PANEL_SLEEP_AFTER_S 45
#endif
#ifndef CONFIG_WATCH_PANEL_SLEEP_OUT_MS
#define CONFIG_WATCH_PANEL_SLEEP_OUT_MS 120
#endif
#endif
#if defined(CONFIG_WATCH_IMU_WAKE_ON_MOTION) && !defined(CONFIG_WATCH_IMU_WOM_THRESHOLD_MG)
#define CONFIG_WATCH_IMU_WOM_THRESHOLD_MG 120
#endif

namespace brookesia::screen_wake {

namespace {

constexpr char TAG[] = "screen_wake";

/* Lit time after the last touch before the dim starts. The wearer can change
 * it on the Display page (saved in NVS); this is the first-boot default. */
constexpr uint32_t DEFAULT_IDLE_TIMEOUT_MS = CONFIG_WATCH_SCREEN_TIMEOUT_S * 1000U;
constexpr uint32_t MIN_IDLE_TIMEOUT_MS = 3000;
constexpr uint32_t MAX_IDLE_TIMEOUT_MS = 120000;
/* A notification lights the panel for a glance. Untouched, it goes dark after
 * this instead of the full timeout. */
constexpr uint32_t NOTIFY_IDLE_TIMEOUT_MS = CONFIG_WATCH_NOTIFY_SCREEN_TIMEOUT_S * 1000U;
/* 50 ms is the fastest cadence that still divides the 1 s dark timer group, so
 * the aligned-single-pass property is preserved. It is also the coarsest rate
 * that reliably samples a human tap: at the old 100 ms the press and release of
 * a short tap could both fall between two reads (the touch semaphore is binary,
 * so only the final released state was seen) and a double tap was never
 * recognised. The extra wake cost is one light-sleep cycle per 50 ms, which is
 * still far below the 40 Hz the dark path used before it was aligned. */
constexpr uint32_t MONITOR_PERIOD_MS = 50;

#if defined(CONFIG_WATCH_DARK_SLOW_TICK)
/* Dark tick when nothing is going on. The touch controller's interrupt tells
 * the next tick that a tap happened in between (see touch_irq_hook), and the
 * monitor then drops to MONITOR_PERIOD_MS for a short burst to sample the
 * second tap and any shake properly. Divides the 1 s dark timer group. */
constexpr uint32_t DARK_IDLE_PERIOD_MS = CONFIG_WATCH_DARK_IDLE_TICK_MS;
#else
constexpr uint32_t DARK_IDLE_PERIOD_MS = MONITOR_PERIOD_MS;
#endif
/* How long the fast tick runs after a touch interrupt: long enough for a
 * second tap to land inside DOUBLE_TAP_MS. */
constexpr uint32_t TOUCH_BURST_MS = 1000;
/* After a shake hit: the rest of the shake window plus a margin. */
constexpr uint32_t SHAKE_BURST_MS = 1200;
/* After a wake-on-motion event: the IMU has to be switched back to its normal
 * profile first, so the window is longer. */
constexpr uint32_t MOTION_BURST_MS = 2000;
/* INT edges closer together than this belong to the same touch: the
 * controller pulses INT for every report while a finger is down. */
constexpr int64_t TOUCH_IRQ_BURST_GAP_US = 60000;
constexpr uint32_t DOUBLE_TAP_MS = 700;
/* The lit pair is judged more loosely than the wake pair: a wake is a
 * deliberate gesture the user makes with a dark screen and nothing else
 * happening, while a tap on a running app competes with whatever that app is
 * drawing. 700 ms rejected honest attempts there. */
constexpr uint32_t LIT_DOUBLE_TAP_MS = 900;
/* Sample gap above which a press is treated as a fresh tap even though the last
 * sample was still pressed. The touch read runs every 33 ms, so a held finger
 * never reaches this; a gap this large means the LVGL task was blocked for a
 * whole tap's worth of time and a press/release pair may have gone unseen. */
constexpr uint32_t LIT_TAP_MIN_GAP_MS = 110;
constexpr int DOUBLE_TAP_SLOP_PX = 40;
constexpr int MIN_BRIGHTNESS = 20;

// Shake detection.  The primary signal is gyro rotation (a wrist shake reads
// 150-520 dps).  The accelerometer path is a backup: its fixed low-pass keeps
// a shake near 0.16 g, so it only fires on hard jolts.  A hit is either; three
// hits inside SHAKE_WINDOW_MS wake the screen.
//
// Tuned deliberately high: an ordinary hand movement or a wrist turn must not
// wake the panel. Only a real, violent shake should.
constexpr float SHAKE_JOLT_G = 0.7F;
constexpr float SHAKE_JUMP_G = 0.7F;
// A shake is a rotation: peak angular speed well above a normal wrist turn.
// 350 dps is still inside the 150-520 dps a real shake produces, so it is
// demanding but reachable, unlike sitting at the very top of the range.
constexpr float SHAKE_GYRO_DPS = 350.0F;
constexpr uint32_t SHAKE_WINDOW_MS = 900;
constexpr int SHAKE_HITS_REQUIRED = 3;

// Samples to discard after arming the detector: the reads right after a
// range/ODR change are still settling and score as huge jumps.
constexpr int SHAKE_WARMUP_SAMPLES = 20;

// Anything outside this window is a stale/transitional read, not motion.
constexpr float SHAKE_MIN_PLAUSIBLE_G = 0.2F;
constexpr float SHAKE_MAX_PLAUSIBLE_G = 4.0F;

// Temporary tuning aid: peak values seen while dark. Ten seconds, not one:
// every line is a UART transmit, and a UART wake while dark costs more than
// the information is worth at 1 Hz.
constexpr uint32_t SHAKE_TELEMETRY_MS = 10000;

#if defined(CONFIG_WATCH_POWER_DIAGNOSTICS)
constexpr bool POWER_DIAGNOSTICS = true;
#else
constexpr bool POWER_DIAGNOSTICS = false;
#endif

// Sustained-motion suppression.
//
// Running, typing, or any long task with a moving wrist completes a shake burst
// every few seconds. Each burst woke the panel, idle dimmed it ten seconds
// later, and the next burst immediately woke it again, so the screen was lit
// almost continuously while the activity lasted.
//
// The fix is to recognise the repetition: shake wakes that keep following each
// other inside this window are not someone checking the time, it is their arm
// moving, so the panel is left dark. The first two wakes still happen; the
// third one reveals the activity.
constexpr uint32_t ACTIVITY_WAKE_GAP_MS = 30000;
// Motion that stops for this long is treated as the activity ending, so a real
// shake at a desk or a traffic light wakes the watch again.
constexpr uint32_t ACTIVITY_RELEASE_QUIET_MS = 10000;
// Text after ACTIVITY_WAKE_GAP_MS reads "how many wakes in a row", so define
// what counts as a run. Three within the gap is far more than the two a person
// checking the time produces, and it is reached ~30 s into real movement.
constexpr uint8_t ACTIVITY_RAPID_WAKES = 3;

lv_display_t *s_display = nullptr;
lv_indev_t *s_touch = nullptr;
lv_indev_read_cb_t s_orig_read_cb = nullptr;
lv_timer_t *s_monitor = nullptr;
esp_lcd_panel_handle_t s_panel = nullptr;

bool s_screen_on = false;
/* Extra per-tick work (home button) folded into monitor_cb so the dark idle set
 * has one monitor timer instead of three. */
void (*s_tick_handler)() = nullptr;
/* Pending runtime period change, applied on the LVGL task. 0 means none. */
std::atomic<uint32_t> s_pending_monitor_period{0};
int s_brightness = CONFIG_WATCH_DEFAULT_BRIGHTNESS;
/* The user's level as last saved to NVS; written again only when it changes,
 * and only as the panel goes dark, so dragging a slider is one write. */
int s_saved_brightness = -1;
uint32_t s_idle_timeout_ms = DEFAULT_IDLE_TIMEOUT_MS;
/* Set by a notification wake from dark; any touch clears it. */
bool s_short_wake = false;
/* When the current dim began and how inactive the display was then, so the
 * dim hold lasts DIM_HOLD_MS whatever timeout started it, and a touch during
 * the dim (inactive time going back down) is recognised. */
uint32_t s_dim_start_tick = 0;
uint32_t s_dim_start_inactive = 0;

/* Dark tick state. */
uint32_t s_dark_period_ms = MONITOR_PERIOD_MS;
uint32_t s_burst_until = 0;
bool s_burst_active = false;
/* Touch interrupt bookkeeping. Written by touch_irq_hook (ISR), read by the
 * monitor on the LVGL task. */
std::atomic<uint32_t> s_touch_irq_bursts{0};
int64_t s_touch_irq_last_us = 0;
uint32_t s_touch_irq_seen = 0;
/* Touch starts the interrupt saw since the previous dark read; consumed by
 * wrapped_touch_read. */
uint32_t s_dark_irq_taps = 0;
/* True when the half-pair in s_last_press_tick came from the interrupt, not
 * from a read, so it has no coordinates and an uncertain time. */
bool s_last_press_inferred = false;
bool s_touch_irq_hooked = false;

/* Panel Sleep In state (CONFIG_WATCH_PANEL_SLEEP). */
bool s_panel_asleep = false;
uint32_t s_dark_since_tick = 0;

/* Diagnostic override from set_monitor_period_ms(); 0 = none. */
uint32_t s_period_override_ms = 0;

/* Extra listeners for dark/lit transitions (apps that animate). */
constexpr int MAX_SCREEN_LISTENERS = 4;
void (*s_screen_listeners[MAX_SCREEN_LISTENERS])(bool on) = {};
/* Highest level any consumer may be shown at; 100 means "no cap". Navigation
 * runs a full-screen map for hours, and AMOLED current follows brightness, so
 * it caps this while it is the active app. */
int s_brightness_cap = 100;

int capped_brightness(int level)
{
    return level < s_brightness_cap ? level : s_brightness_cap;
}

// Panel scan-out gated by DISPOFF while dark.  Only touch it on a real change:
// an extra DISPON on an already-lit panel is a stray command on the QSPI bus.
bool s_panel_gated = false;

void set_panel_gated(bool gated)
{
    if (s_panel == nullptr || s_panel_gated == gated) {
        return;
    }
    // esp_lcd_panel_disp_on_off() takes the "on" polarity: false = DISPOFF.
    if (esp_lcd_panel_disp_on_off(s_panel, !gated) != ESP_OK) {
        ESP_LOGW(TAG, "Panel %s failed", gated ? "DISPOFF" : "DISPON");
        return;
    }
    s_panel_gated = gated;
}

uint32_t s_last_press_tick = 0;
lv_coord_t s_last_press_x = 0;
lv_coord_t s_last_press_y = 0;
bool s_was_pressed = false;
/* Fires when two taps land on a lit panel. Detected here rather than through
 * LVGL hit-testing because the gesture widget calls lv_indev_reset() and raises
 * a clickable mask when it starts/ends, which aborts an in-flight object press;
 * a double tap on the app tree is therefore unreliable. The touch read is the
 * one path that already works. */
void (*s_lit_double_tap_handler)() = nullptr;
/* Lit-panel press tracking, independent of the dark wake pair: a tap from
 * before a dim must never pair with one after it. */
uint32_t s_lit_last_press_tick = 0;
lv_coord_t s_lit_last_press_x = 0;
lv_coord_t s_lit_last_press_y = 0;
/* When the last lit-panel touch sample arrived, pressed or not. A large gap
 * means the read timer was starved and a tap may have been missed. */
uint32_t s_lit_sample_tick = 0;
/* The completing press of a lit double tap is swallowed until the finger
 * lifts. The handler runs inside this read, before LVGL processes the press,
 * and may swap the view (stop a timer -> presets); the same press would then
 * land on whatever now sits under the finger and click it on release. */
bool s_lit_swallow = false;

std::atomic<bool> s_keep_awake{false};
std::atomic<bool> s_wake_requested{false};
std::atomic<const char *> s_wake_reason{"double-tap"};
void (*s_gesture_wake_handler)() = nullptr;
void (*s_awake_shake_handler)() = nullptr;
void (*s_screen_state_handler)(bool on) = nullptr;
/* Asked only once the idle timeout has elapsed: may the panel dim now? Lets
 * the system veto the timeout while the user is inside an app, without every
 * app having to hold keep_awake (which NavWatch owns for its own reasons). */
bool (*s_idle_dim_predicate)() = nullptr;

// Previous sample and the hits collected inside the current window.
bool s_have_last_sample = false;
float s_last_x = 0.0F;
float s_last_y = 0.0F;
float s_last_z = 0.0F;
uint32_t s_last_hit_tick = 0;
int s_shake_hits = 0;
int s_warmup_samples = 0;

/* Sustained-activity suppression. See ACTIVITY_WAKE_GAP_MS. The state lives
 * here rather than in the screen-on transition because both the entry (repeated
 * shake wakes while dark) and the release (a quiet timer) are motion events. */
bool s_active_motion = false;
/* Shake wakes that followed the previous one inside the gap. One or two are a
 * user checking the time again; a third in a row is movement, not intent. */
uint8_t s_rapid_wake_count = 0;
/* Last shake wake; 0 means none recorded yet. */
uint32_t s_last_shake_wake_tick = 0;
/* Last motion hit of any kind, used to tell "still moving" from "stopped". */
uint32_t s_last_motion_tick = 0;

/* Counts dark monitor passes so shake can stay at its old 10 Hz cadence while
 * touch samples at 20 Hz. */
uint32_t s_dark_tick_counter = 0;

// Peak values since the last telemetry line (tuning aid while dark).
uint32_t s_telemetry_tick = 0;
float s_telemetry_peak_g = 0.0F;
float s_telemetry_peak_jump = 0.0F;
float s_telemetry_peak_dps = 0.0F;

bool is_gesture_reason(const char *reason)
{
    return reason != nullptr &&
           (strcmp(reason, "double-tap") == 0 || strcmp(reason, "shake") == 0);
}

/* Touch read cadence while dark. The monitor drives the read, so this must be
 * fine enough to sample a human tap; see MONITOR_PERIOD_MS. */
constexpr uint32_t TOUCH_PERIOD_DARK_MS = 50;
constexpr uint32_t TOUCH_PERIOD_LIT_MS = 33;

void set_touch_period(uint32_t period_ms)
{
    if (s_touch == nullptr) {
        return;
    }
    lv_timer_t *read_timer = lv_indev_get_read_timer(s_touch);
    if (read_timer != nullptr) {
        lv_timer_set_period(read_timer, period_ms);
    }
}

/* Timers that are stretched and phase-aligned while dark.  See set_dark_timer()
 * in the header for why: dark idle used to wake the chip ~40 times a second at
 * unrelated phases, and each wake paid the light-sleep restore cost for a few
 * hundred microseconds of work. */
struct DarkTimer {
    lv_timer_t *timer;
    uint32_t lit_period_ms;
    uint32_t dark_period_ms;
};
constexpr int MAX_DARK_TIMERS = 8;
DarkTimer s_dark_timers[MAX_DARK_TIMERS] = {};
int s_dark_timer_count = 0;

/* Resets every idle timer to the same tick, including the touch read timer and
 * implicitly the monitor (LVGL stamps its last_run when this callback returns).
 * Identical phases plus periods that are multiples of the monitor period mean
 * one lv_timer_handler pass serves them all. */
void align_idle_timers()
{
    for (int i = 0; i < s_dark_timer_count; ++i) {
        if (s_dark_timers[i].timer != nullptr) {
            lv_timer_set_period(s_dark_timers[i].timer, s_dark_timers[i].dark_period_ms);
            lv_timer_reset(s_dark_timers[i].timer);
        }
    }
    if (s_touch != nullptr) {
        lv_timer_t *read_timer = lv_indev_get_read_timer(s_touch);
        if (read_timer != nullptr) {
            lv_timer_set_period(read_timer, TOUCH_PERIOD_DARK_MS);
            lv_timer_reset(read_timer);
        }
    }
    /* Include the monitor. Without this it keeps the phase it got at creation,
     * a few ms off the rest, so each pass serves only one group and the chip
     * wakes twice per tick instead of once. */
    if (s_monitor != nullptr) {
        lv_timer_reset(s_monitor);
    }
}

void restore_lit_timers()
{
    for (int i = 0; i < s_dark_timer_count; ++i) {
        if (s_dark_timers[i].timer != nullptr) {
            lv_timer_set_period(s_dark_timers[i].timer, s_dark_timers[i].lit_period_ms);
            lv_timer_reset(s_dark_timers[i].timer);
        }
    }
}

/* ---- persisted settings ------------------------------------------------ */

constexpr char NVS_NAMESPACE[] = "screen_wake";
constexpr char NVS_KEY_BRIGHTNESS[] = "bright";
constexpr char NVS_KEY_TIMEOUT[] = "timeout_ms";

void load_settings()
{
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;  // first boot: keep the Kconfig defaults
    }
    uint8_t brightness = 0;
    if (nvs_get_u8(handle, NVS_KEY_BRIGHTNESS, &brightness) == ESP_OK &&
            brightness >= MIN_BRIGHTNESS && brightness <= 100) {
        s_brightness = brightness;
        s_saved_brightness = brightness;
    }
    uint32_t timeout = 0;
    if (nvs_get_u32(handle, NVS_KEY_TIMEOUT, &timeout) == ESP_OK &&
            timeout >= MIN_IDLE_TIMEOUT_MS && timeout <= MAX_IDLE_TIMEOUT_MS) {
        s_idle_timeout_ms = timeout;
    }
    nvs_close(handle);
}

void save_u32_setting(const char *key, uint32_t value)
{
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (nvs_set_u32(handle, key, value) == ESP_OK) {
        (void)nvs_commit(handle);
    }
    nvs_close(handle);
}

/* Called as the panel goes dark: one flash write per change, never per slider
 * step. */
void save_brightness_if_changed()
{
    if (s_brightness == s_saved_brightness) {
        return;
    }
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (nvs_set_u8(handle, NVS_KEY_BRIGHTNESS, static_cast<uint8_t>(s_brightness)) == ESP_OK &&
            nvs_commit(handle) == ESP_OK) {
        s_saved_brightness = s_brightness;
    }
    nvs_close(handle);
}

/* ---- dark tick ------------------------------------------------------------ */

/* Runs in the touch ISR (the adapter calls it before giving its semaphore).
 * Counts touch starts: INT pulses for every report while a finger is down, so
 * an edge after a quiet gap is a new touch. The dark tick compares the count
 * with what it saw last time to learn that a tap happened between two reads,
 * which is what lets the tick slow down without missing the first tap. */
void IRAM_ATTR touch_irq_hook(esp_lcd_touch_handle_t, void *)
{
    const int64_t now = esp_timer_get_time();
    if (now - s_touch_irq_last_us > TOUCH_IRQ_BURST_GAP_US) {
        s_touch_irq_bursts.fetch_add(1, std::memory_order_relaxed);
    }
    s_touch_irq_last_us = now;
}

void extend_burst(uint32_t now, uint32_t duration_ms)
{
    const uint32_t until = now + duration_ms;
    if (!s_burst_active || static_cast<int32_t>(until - s_burst_until) > 0) {
        s_burst_until = until;
    }
    s_burst_active = true;
}

uint32_t wanted_dark_period()
{
    if (s_period_override_ms != 0) {
        return s_period_override_ms;
    }
    /* Without the interrupt hook a slow tick would miss taps. */
    if (!s_touch_irq_hooked && s_touch != nullptr) {
        return MONITOR_PERIOD_MS;
    }
    return s_burst_active ? MONITOR_PERIOD_MS : DARK_IDLE_PERIOD_MS;
}

void align_idle_timers();

/* Applies the dark tick period. Leaving a burst re-phases the 1 s dark timer
 * group onto the monitor again, so the idle set still runs in one pass. */
void apply_dark_period()
{
    const uint32_t wanted = wanted_dark_period();
    if (wanted == s_dark_period_ms || s_monitor == nullptr) {
        return;
    }
    const bool slowing = wanted > s_dark_period_ms;
    s_dark_period_ms = wanted;
    lv_timer_set_period(s_monitor, wanted);
    if (slowing) {
        align_idle_timers();
    }
}

/* ---- panel Sleep In -------------------------------------------------------- */

void panel_sleep_in()
{
#if defined(CONFIG_WATCH_PANEL_SLEEP)
    if (s_panel_asleep || s_panel == nullptr) {
        return;
    }
    if (bsp_display_panel_sleep(true) == ESP_OK) {
        s_panel_asleep = true;
        ESP_LOGI(TAG, "Panel Sleep In after %u s dark",
                 static_cast<unsigned>(lv_tick_elaps(s_dark_since_tick) / 1000U));
    }
#endif
}

/* Must run before anything is drawn or DISPON is sent. Blocks the LVGL task
 * for the settle time, which is the price of the deeper panel sleep. */
void panel_sleep_out()
{
#if defined(CONFIG_WATCH_PANEL_SLEEP)
    if (!s_panel_asleep) {
        return;
    }
    s_panel_asleep = false;
    if (bsp_display_panel_sleep(false) != ESP_OK) {
        ESP_LOGW(TAG, "Panel Sleep Out failed");
    }
    vTaskDelay(pdMS_TO_TICKS(CONFIG_WATCH_PANEL_SLEEP_OUT_MS));
#endif
}

void notify_screen_listeners(bool on)
{
    for (auto *listener : s_screen_listeners) {
        if (listener != nullptr) {
            listener(on);
        }
    }
}

/* Rendering into a dark panel is wasted work, whatever is on screen: pause the
 * display refresh timer while dark and render once, before lighting, on wake. */
void set_refresh_paused(bool paused)
{
    if (s_display == nullptr) {
        return;
    }
    lv_timer_t *refr = lv_display_get_refr_timer(s_display);
    if (refr == nullptr) {
        return;
    }
    if (paused) {
        lv_timer_pause(refr);
    } else {
        lv_timer_resume(refr);
    }
}

/* Brightness fades.
 *
 * A wake used to jump straight to the user's level and an idle timeout cut the
 * panel to black on the next frame. Both read as a glitch on an AMOLED, where
 * black is truly off. Now a wake rises over WAKE_FADE_MS, and an idle timeout
 * first dims to DIM_PERCENT of the user's level for DIM_HOLD_MS (a touch in that
 * window brings it straight back), then fades out over SLEEP_FADE_MS before the
 * panel is gated.
 *
 * Only the 0x51 brightness register changes, so a fade costs a dozen short QSPI
 * commands and no rendering at all. */
constexpr uint32_t WAKE_FADE_MS = 180;
constexpr uint32_t DIM_FADE_MS = 300;
constexpr uint32_t UNDIM_FADE_MS = 150;
constexpr uint32_t SLEEP_FADE_MS = 220;
constexpr uint32_t DIM_HOLD_MS = 3000;
constexpr int DIM_PERCENT = 35;
constexpr int DIM_FLOOR = 8;
constexpr uint32_t FADE_STEP_MS = 15;

enum class FadeDone : uint8_t { NOTHING, GO_DARK };

lv_timer_t *s_fade_timer = nullptr;
int s_fade_from = 0;
int s_fade_to = 0;
uint32_t s_fade_start = 0;
uint32_t s_fade_ms = 0;
FadeDone s_fade_done = FadeDone::NOTHING;
/* Idle dim stage: lit, but at a reduced level, waiting to go dark. */
bool s_dimmed = false;
bool s_sleep_fading = false;

void set_screen_on_now(bool on, const char *reason);

void stop_fade()
{
    if (s_fade_timer != nullptr) {
        lv_timer_delete(s_fade_timer);
        s_fade_timer = nullptr;
    }
    s_fade_done = FadeDone::NOTHING;
}

void fade_step_cb(lv_timer_t *)
{
    const uint32_t elapsed = lv_tick_elaps(s_fade_start);
    if (elapsed >= s_fade_ms) {
        bsp_display_brightness_set(s_fade_to);
        const FadeDone done = s_fade_done;
        stop_fade();
        if (done == FadeDone::GO_DARK) {
            s_sleep_fading = false;
            set_screen_on_now(false, "idle");
        }
        return;
    }
    /* Ease out: most of the change lands early, which is how a light coming
     * on (or going down) looks natural to the eye. */
    const int32_t t = static_cast<int32_t>((elapsed * 1024U) / s_fade_ms);
    const int32_t inv = 1024 - t;
    const int32_t eased = 1024 - (inv * inv) / 1024;
    const int level = s_fade_from + ((s_fade_to - s_fade_from) * eased) / 1024;
    bsp_display_brightness_set(level);
}

void fade_brightness(int from, int to, uint32_t duration_ms, FadeDone done)
{
    stop_fade();
    if (duration_ms == 0 || from == to) {
        bsp_display_brightness_set(to);
        if (done == FadeDone::GO_DARK) {
            s_sleep_fading = false;
            set_screen_on_now(false, "idle");
        }
        return;
    }
    bsp_display_brightness_set(from);
    s_fade_from = from;
    s_fade_to = to;
    s_fade_ms = duration_ms;
    s_fade_start = lv_tick_get();
    s_fade_done = done;
    s_fade_timer = lv_timer_create(fade_step_cb, FADE_STEP_MS, nullptr);
    if (s_fade_timer == nullptr) {
        bsp_display_brightness_set(to);
        if (done == FadeDone::GO_DARK) {
            s_sleep_fading = false;
            set_screen_on_now(false, "idle");
        }
    }
}

/* Records the user's lit level before anything lowers it. While a cap is active
 * the lit value is the cap, not the user's setting; capturing it would silently
 * lower that setting for good. */
void capture_user_brightness()
{
    const int current = bsp_display_brightness_get();
    if (current >= MIN_BRIGHTNESS && s_brightness_cap >= 100) {
        s_brightness = current;
    }
}

int dim_level()
{
    const int lit = capped_brightness(s_brightness);
    int level = lit * DIM_PERCENT / 100;
    if (level < DIM_FLOOR) {
        level = DIM_FLOOR;
    }
    return level < lit ? level : lit;
}

void begin_dim()
{
    capture_user_brightness();
    s_dimmed = true;
    s_dim_start_tick = lv_tick_get();
    s_dim_start_inactive = lv_display_get_inactive_time(s_display);
    s_sleep_fading = false;
    fade_brightness(bsp_display_brightness_get(), dim_level(), DIM_FADE_MS, FadeDone::NOTHING);
}

void cancel_dim()
{
    if (!s_dimmed) {
        return;
    }
    s_dimmed = false;
    s_sleep_fading = false;
    fade_brightness(bsp_display_brightness_get(), capped_brightness(s_brightness),
                    UNDIM_FADE_MS, FadeDone::NOTHING);
}

void begin_sleep_fade()
{
    s_sleep_fading = true;
    fade_brightness(bsp_display_brightness_get(), 0, SLEEP_FADE_MS, FadeDone::GO_DARK);
}

void set_screen_on_now(bool on, const char *reason)
{
    if (s_screen_on == on) {
        /* A wake request during the idle dim (a notification, a gesture) is a
         * reason to look: restore full brightness and restart the idle clock. */
        if (on && s_dimmed) {
            lv_display_trigger_activity(s_display);
            cancel_dim();
        }
        return;
    }

    if (on) {
        /* A panel in Sleep In has to be woken (and given its settle time)
         * before GRAM is written or DISPON is sent. */
        panel_sleep_out();
        set_refresh_paused(false);
    }

    if (on && is_gesture_reason(reason) && s_gesture_wake_handler != nullptr) {
        // Bring the clock face up before the panel is lit, so a wake from a
        // launcher page or a third-party app never shows that screen.  The
        // panel keeps its last frame while dark, so render the face into GRAM
        // first: otherwise the old screen flashes for a frame on wake.
        s_gesture_wake_handler();
    }
    if (on && s_display != nullptr) {
        /* Rendering was paused while dark, so whatever changed in the
         * meantime (a notification, an app's state) is drawn now, before the
         * panel lights, for every wake reason and not only gestures. */
        lv_refr_now(s_display);
    }

    s_screen_on = on;

    if (on) {
        // DISPOFF retained GRAM, so the face rendered above is already there.
        // Unblank first and only then apply brightness: a lit panel at the
        // previous level would show the very flash the render was meant to hide.
        set_panel_gated(false);
        stop_fade();
        s_dimmed = false;
        s_sleep_fading = false;
        {
            const int lit = capped_brightness(s_brightness);
            fade_brightness(lit / 5, lit, WAKE_FADE_MS, FadeDone::NOTHING);
        }
        lv_display_trigger_activity(s_display);
        set_touch_period(TOUCH_PERIOD_LIT_MS);
        if (s_touch != nullptr) {
            lv_timer_t *read_timer = lv_indev_get_read_timer(s_touch);
            if (read_timer != nullptr) {
                lv_timer_resume(read_timer);
            }
        }
        restore_lit_timers();
        /* Swallow the double-tap wake gesture: the finger that is still down
         * (or the release that follows) must not click whatever is underneath.
         * Only a touch gesture leaves a finger on the glass; doing this for a
         * timer, notification or shake wake ate the first tap of the screen
         * that had just appeared. */
        if (s_touch != nullptr && reason != nullptr && strcmp(reason, "double-tap") == 0) {
            lv_indev_wait_release(s_touch);
        }
        /* A new lit period starts with no half-pair and no swallow: the wake
         * gesture itself is handled by wait_release above. The sample clock is
         * cleared too, so the first read of the new period cannot look like a
         * gap-recovered tap. */
        s_lit_last_press_tick = 0;
        s_lit_sample_tick = 0;
        s_lit_swallow = false;
        s_shake_hits = 0;
        s_have_last_sample = false;
        s_warmup_samples = SHAKE_WARMUP_SAMPLES;
        /* A notification glance gets the short timeout until a touch. */
        s_short_wake = (reason != nullptr && strcmp(reason, "notification") == 0);
        s_burst_active = false;
        s_dark_period_ms = MONITOR_PERIOD_MS;
        if (s_monitor != nullptr) {
            lv_timer_set_period(s_monitor, MONITOR_PERIOD_MS);
        }
        /* The lit profile is the normal one: put the IMU back if it was left
         * in wake-on-motion. */
        if (motion_service::wake_on_motion_armed()) {
            (void)motion_service::disarm_wake_on_motion();
        }
        ESP_LOGI(TAG, "Screen wake: %s", reason);
    } else {
        stop_fade();
        /* A dimmed or fading panel is below the user's level; their level was
         * already captured when the dim began. */
        /* Not at boot: the BSP has just set 100 % and the saved level must
         * not be replaced by it. */
        const bool booting = (reason != nullptr && strcmp(reason, "boot") == 0);
        if (!s_dimmed && !s_sleep_fading && !booting) {
            capture_user_brightness();
        }
        s_dimmed = false;
        s_sleep_fading = false;
        // Darken before gating so the panel never unblanks at full brightness,
        // then stop the scan-out: brightness 0 alone still refreshes GRAM.
        bsp_display_brightness_set(0);
        set_panel_gated(true);
        set_refresh_paused(true);
        save_brightness_if_changed();
        s_short_wake = false;
        s_dark_since_tick = lv_tick_get();
        s_burst_active = false;
        s_last_press_inferred = false;
        s_touch_irq_seen = s_touch_irq_bursts.load();
        s_dark_period_ms = wanted_dark_period();
        if (s_monitor != nullptr) {
            lv_timer_set_period(s_monitor, s_dark_period_ms);
        }
        align_idle_timers();
        /* The touch read timer is paused rather than slowed: its work is done
         * from monitor_cb below, so the tick has one timer and one wake. */
        if (s_touch != nullptr) {
            lv_timer_t *read_timer = lv_indev_get_read_timer(s_touch);
            if (read_timer != nullptr) {
                lv_timer_pause(read_timer);
            }
        }
        s_last_press_tick = 0;
        s_shake_hits = 0;
        s_have_last_sample = false;
        /* The warmup is about settling time after a profile change, so keep
         * it at about two seconds whatever the idle tick: 20 samples at the
         * old 10 Hz, fewer at a slower dark tick. */
        s_warmup_samples = static_cast<int>(
            (SHAKE_WARMUP_SAMPLES * 2U * MONITOR_PERIOD_MS + DARK_IDLE_PERIOD_MS - 1U) /
            DARK_IDLE_PERIOD_MS);
#if defined(CONFIG_WATCH_IMU_WAKE_ON_MOTION)
        if (motion_service::available() && !motion_service::wake_on_motion_armed()) {
            (void)motion_service::arm_wake_on_motion(CONFIG_WATCH_IMU_WOM_THRESHOLD_MG);
        }
#endif
        /* The quiet clock only runs while dark: a lit period is the user
         * looking at something and says nothing about whether the wrist is
         * still moving. Starting it here means the first ~10 s of continuous
         * motion after dimming is measured from this transition. */
        s_last_motion_tick = lv_tick_get();
        s_telemetry_peak_g = 0.0F;
        s_telemetry_peak_jump = 0.0F;
        s_telemetry_peak_dps = 0.0F;
        s_telemetry_tick = lv_tick_get();
        ESP_LOGI(TAG, "Screen off (%s)", reason);
    }

    if (s_screen_state_handler != nullptr) {
        s_screen_state_handler(on);
    }
    notify_screen_listeners(on);
}

/* Pairs dark taps into a wake. `inferred` marks a tap known only from the
 * touch interrupt: it has no position and its time is only known to within one
 * dark tick, so the pair window is widened by that much and the distance check
 * is skipped. At least one tap of a pair must have been seen by a read, so
 * interrupt noise alone can never light the panel. */
void register_dark_tap(uint32_t now, bool inferred, lv_coord_t x, lv_coord_t y)
{
    uint32_t window = DOUBLE_TAP_MS;
    if (inferred || s_last_press_inferred) {
        window += DARK_IDLE_PERIOD_MS;
    }
    bool near = true;
    if (!inferred && !s_last_press_inferred) {
        const lv_coord_t dx = x - s_last_press_x;
        const lv_coord_t dy = y - s_last_press_y;
        near = (dx <= DOUBLE_TAP_SLOP_PX) && (dx >= -DOUBLE_TAP_SLOP_PX) &&
               (dy <= DOUBLE_TAP_SLOP_PX) && (dy >= -DOUBLE_TAP_SLOP_PX);
    }
    const bool both_inferred = inferred && s_last_press_inferred;
    if (s_last_press_tick != 0 && lv_tick_elaps(s_last_press_tick) <= window && near &&
            !both_inferred) {
        s_last_press_tick = 0;
        s_last_press_inferred = false;
        request_wake("double-tap");
        return;
    }
    s_last_press_tick = now;
    s_last_press_inferred = inferred;
    s_last_press_x = x;
    s_last_press_y = y;
}

void wrapped_touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    if (s_orig_read_cb == nullptr || data == nullptr) {
        return;
    }
    s_orig_read_cb(indev, data);

    const bool pressed = (data->state == LV_INDEV_STATE_PRESSED);

    if (s_screen_on) {
        const uint32_t now = lv_tick_get();
        if (pressed) {
            /* Someone is using the watch: a notification glance becomes a
             * normal lit period. */
            s_short_wake = false;
        }
        if (s_lit_swallow) {
            /* Keep reporting released until the finger actually lifts. Forcing
             * one sample is not enough: the next read re-reports PRESSED and
             * LVGL sees a fresh press edge on the new view. */
            if (!pressed) {
                s_lit_swallow = false;
            }
            data->state = LV_INDEV_STATE_RELEASED;
            s_was_pressed = pressed;
            s_lit_sample_tick = now;
            return;
        }
        /* Lit: watch for a deliberate double tap. The first press still reaches
         * the app tree — this only observes it; the completing one is eaten. */
        if (pressed && s_lit_double_tap_handler != nullptr) {
            /* A press starts a tap either when the previous sample was released
             * or when the read timer skipped far longer than its period, which
             * means a whole press and release may have happened unobserved.
             * The second case is what lets a tap survive a blocked LVGL task:
             * without it a single dropped release leaves s_was_pressed stuck
             * true, and every later press is ignored as though the finger never
             * lifted. That is the "it takes three taps" symptom - one lost
             * sample silently swallows the tap after it. */
            const bool new_press = !s_was_pressed ||
                                   (s_lit_sample_tick != 0 &&
                                    lv_tick_elaps(s_lit_sample_tick) > LIT_TAP_MIN_GAP_MS);
            if (new_press) {
                const lv_coord_t dx = data->point.x - s_lit_last_press_x;
                const lv_coord_t dy = data->point.y - s_lit_last_press_y;
                const bool near = (dx <= DOUBLE_TAP_SLOP_PX) && (dx >= -DOUBLE_TAP_SLOP_PX) &&
                                  (dy <= DOUBLE_TAP_SLOP_PX) && (dy >= -DOUBLE_TAP_SLOP_PX);
                if (s_lit_last_press_tick != 0 &&
                        lv_tick_elaps(s_lit_last_press_tick) <= LIT_DOUBLE_TAP_MS && near) {
                    /* Logged so a report of "it needs several taps" can be told
                     * apart from a missed sample: no line here means the pairing
                     * never saw two presses, a line means the app got the
                     * gesture. */
                    ESP_LOGI(TAG, "Lit double tap (%u ms after the first)",
                             static_cast<unsigned>(lv_tick_elaps(s_lit_last_press_tick)));
                    s_lit_last_press_tick = 0;
                    s_lit_swallow = true;
                    data->state = LV_INDEV_STATE_RELEASED;
                    s_lit_double_tap_handler();
                } else {
                    s_lit_last_press_tick = now;
                    s_lit_last_press_x = data->point.x;
                    s_lit_last_press_y = data->point.y;
                }
            }
        }
        s_was_pressed = pressed;
        s_lit_sample_tick = now;
        return;
    }
    s_lit_last_press_tick = 0;
    s_lit_sample_tick = 0;
    s_lit_swallow = false;

    // Dark: consume everything and look for a double-tap.
    const uint32_t now = lv_tick_get();
    uint32_t irq_taps = s_dark_irq_taps;
    s_dark_irq_taps = 0;
    if (pressed && !s_was_pressed) {
        register_dark_tap(now, false, data->point.x, data->point.y);
        // This press is one of the touch starts the interrupt counted.
        if (irq_taps > 0) {
            --irq_taps;
        }
    } else if (!pressed && !s_was_pressed && irq_taps > 0) {
        /* The interrupt saw a touch start, but the finger was already up by
         * the time of this read and was not down at the previous one: a short
         * tap fell entirely between two reads. Count one, without position.
         * The tail of a press this read did see never gets here, because
         * s_was_pressed is true for it. */
        register_dark_tap(now, true, 0, 0);
    }
    s_was_pressed = pressed;

    // Never let a press reach the app tree or the gesture navigation.
    data->state = LV_INDEV_STATE_RELEASED;
}

void check_shake()
{
    // Rotation is the reliable shake signal on this part: the accelerometer's
    // fixed low-pass (CTRL5 = 0x03, which cannot be cleared without freezing
    // the output) flattens a wrist shake to ~0.16 g, while the gyro sees it
    // directly at 1000 Hz.
    // Warmup covers both sensors: reads right after a profile change or a
    // wake/dark transition can carry stale values on either block.
    const bool warming_up = s_warmup_samples > 0;
    if (warming_up) {
        --s_warmup_samples;
    }

    /* One combined read: both range registers, then the accelerometer and
     * gyro blocks together (two I2C transactions instead of four). */
    float accel[3] = {};
    float gyro[3] = {};
    const bool motion_ok = motion_service::read_motion(accel, gyro) == ESP_OK;

    float dps = 0.0F;
    const bool gyro_ok = motion_ok;
    if (gyro_ok) {
        dps = std::sqrt(gyro[0] * gyro[0] + gyro[1] * gyro[1] + gyro[2] * gyro[2]);
    }

    const float x = accel[0];
    const float y = accel[1];
    const float z = accel[2];
    float jolt = 0.0F;
    float jump = 0.0F;
    float magnitude = 0.0F;
    bool accel_hit = false;

    if (motion_ok) {
        magnitude = std::sqrt(x * x + y * y + z * z);
        jolt = std::fabs(magnitude - 1.0F);

        if (magnitude >= SHAKE_MIN_PLAUSIBLE_G && magnitude <= SHAKE_MAX_PLAUSIBLE_G) {
            if (s_have_last_sample) {
                const float dx = x - s_last_x;
                const float dy = y - s_last_y;
                const float dz = z - s_last_z;
                jump = std::sqrt(dx * dx + dy * dy + dz * dz);
            }
            s_last_x = x;
            s_last_y = y;
            s_last_z = z;

            if (!warming_up) {
                accel_hit = (jolt >= SHAKE_JOLT_G) || (jump >= SHAKE_JUMP_G);
            }
            s_have_last_sample = true;
        } else {
            // Stale/transitional read after a profile change.
            s_have_last_sample = false;
        }
    }

    if (jolt > s_telemetry_peak_g) {
        s_telemetry_peak_g = jolt;
    }
    if (jump > s_telemetry_peak_jump) {
        s_telemetry_peak_jump = jump;
    }
    if (dps > s_telemetry_peak_dps) {
        s_telemetry_peak_dps = dps;
    }

    const uint32_t now = lv_tick_get();
    if (POWER_DIAGNOSTICS && lv_tick_elaps(s_telemetry_tick) >= SHAKE_TELEMETRY_MS) {
        s_telemetry_tick = now;
        ESP_LOGI(
            TAG, "%s motion: |a|=%.2f gyro=%.0f dps peak jolt=%.2f jump=%.2f dps=%.0f act=%d",
            s_screen_on ? "Lit" : "Dark", magnitude, dps, s_telemetry_peak_g,
            s_telemetry_peak_jump, s_telemetry_peak_dps, s_active_motion ? 1 : 0
        );
        s_telemetry_peak_g = 0.0F;
        s_telemetry_peak_jump = 0.0F;
        s_telemetry_peak_dps = 0.0F;
    }

    const bool gyro_hit = !warming_up && gyro_ok && (dps >= SHAKE_GYRO_DPS);
    const bool hit = gyro_hit || accel_hit;

    /* Quiet check, before the "no hit" early return: the whole point is to act
     * on the ticks where nothing is shaking. A lit period has no IMU reads of
     * its own, so the dark transition restarts the clock; a stretch of quiet
     * while the user is simply looking at the time cannot end an activity.
     *
     * The same quiet test retires the rapid-wake run. Without it, a runner who
     * stopped and then shook the watch three times in quick succession would be
     * suppressed again by wakes counted while they were still moving. */
    if (!s_screen_on && !hit &&
            lv_tick_elaps(s_last_motion_tick) >= ACTIVITY_RELEASE_QUIET_MS &&
            (s_active_motion || s_rapid_wake_count != 0 || s_last_shake_wake_tick != 0)) {
        const uint32_t quiet_ms = lv_tick_elaps(s_last_motion_tick);
        if (s_active_motion) {
            s_active_motion = false;
            ESP_LOGI(TAG, "Sustained motion ended after %u ms quiet",
                     static_cast<unsigned>(quiet_ms));
        }
        s_last_shake_wake_tick = 0;
        s_rapid_wake_count = 0;
    }

    if (hit && (s_shake_hits > 0) && lv_tick_elaps(s_last_hit_tick) > SHAKE_WINDOW_MS) {
        // The previous hit is stale; start a fresh window.
        s_shake_hits = 0;
    }

    if (!hit) {
        return;
    }

    s_last_hit_tick = now;
    s_last_motion_tick = now;
    ++s_shake_hits;
    if (!s_screen_on) {
        /* Sample the rest of the shake at the fast rate. */
        extend_burst(now, SHAKE_BURST_MS);
    }
    if (POWER_DIAGNOSTICS) {
        ESP_LOGI(
            TAG, "Shake hit %d/%d: jolt=%.2f g jump=%.2f g dps=%.0f", s_shake_hits,
            SHAKE_HITS_REQUIRED, jolt, jump, dps
        );
    }
    if (s_shake_hits >= SHAKE_HITS_REQUIRED) {
        s_shake_hits = 0;
        if (s_screen_on) {
            // Lit panel: an app asked to be told, and must keep the foreground.
            if (s_awake_shake_handler != nullptr) {
                ESP_LOGI(TAG, "Shake while lit");
                s_awake_shake_handler();
            }
        } else if (s_active_motion) {
            // Already recognised as running/typing: keep the panel dark.
            ESP_LOGI(TAG, "Shake ignored: sustained motion");
        } else {
            /* Count the run of rapid shake wakes. Checking the time twice in a
             * row is normal; the third inside the gap is the wrist continuing
             * to move, and from then on the panel stays dark. */
            if (s_last_shake_wake_tick != 0 &&
                    lv_tick_elaps(s_last_shake_wake_tick) <= ACTIVITY_WAKE_GAP_MS) {
                // Saturate at the threshold; nothing reads a larger count.
                if (s_rapid_wake_count < ACTIVITY_RAPID_WAKES) {
                    ++s_rapid_wake_count;
                }
            } else {
                s_rapid_wake_count = 1;
            }
            if (s_rapid_wake_count >= ACTIVITY_RAPID_WAKES) {
                s_active_motion = true;
                ESP_LOGI(TAG, "Sustained motion detected: shake wake suppressed");
            } else {
                s_last_shake_wake_tick = now;
                request_wake("shake");
            }
        }
    }
}

/* Lit-panel idle handling: the timeout, the dim hold and the fade to dark. */
void monitor_lit()
{
    const uint32_t inactive = lv_display_get_inactive_time(s_display);
    const uint32_t timeout = s_short_wake ? NOTIFY_IDLE_TIMEOUT_MS : s_idle_timeout_ms;
    if (s_dimmed) {
        /* A touch (or keep-awake) during the dim brings the panel back; a
         * fade to dark already under way is cancelled the same way. A touch
         * shows up as the inactive time dropping below where it was when the
         * dim began, whatever timeout started the dim. */
        if (s_keep_awake.load() || inactive < s_dim_start_inactive) {
            cancel_dim();
        } else if (!s_sleep_fading && lv_tick_elaps(s_dim_start_tick) >= DIM_HOLD_MS) {
            /* A notification glance is not vetoed by the app predicate: the
             * wearer never touched the watch. */
            if (s_short_wake || s_idle_dim_predicate == nullptr || s_idle_dim_predicate()) {
                begin_sleep_fade();
            } else {
                cancel_dim();
            }
        }
    } else if (!s_keep_awake.load() && inactive >= timeout) {
        // Only consulted once the timeout has passed, so the idle path stays
        // cheap. main.cpp's predicate gives apps a longer timeout of their own.
        if (s_short_wake || s_idle_dim_predicate == nullptr || s_idle_dim_predicate()) {
            begin_dim();
        }
    }
}

void monitor_cb(lv_timer_t *timer)
{
    (void)timer;

    const uint32_t pending_period = s_pending_monitor_period.exchange(0);
    if (pending_period != 0) {
        /* Diagnostic override (power_log): it replaces the dark idle period
         * until the next call. */
        s_period_override_ms = pending_period;
    }

    if (s_wake_requested.exchange(false)) {
        set_screen_on_now(true, s_wake_reason.load());
        return;
    }

    if (s_screen_on) {
        monitor_lit();
        // Shake while lit only matters to apps that registered a handler, so
        // nothing else pays for the IMU reads.
        if (s_awake_shake_handler != nullptr) {
            check_shake();
        }
        if (s_tick_handler != nullptr) {
            s_tick_handler();
        }
        return;
    }

    /* Dark: the whole tick runs here. The touch read and the home poll used to
     * be their own timers; LVGL stamped them a few ms apart inside a pass and
     * the adapter's 10 ms floor turned that gap into a second pass. */
    const uint32_t now = lv_tick_get();

    /* Touch starts the interrupt saw since the last tick. They start a burst
     * of fast ticks, and the read below uses them to notice a tap that began
     * and ended between two reads. */
    const uint32_t bursts = s_touch_irq_bursts.load(std::memory_order_relaxed);
    const uint32_t new_bursts = bursts - s_touch_irq_seen;
    s_touch_irq_seen = bursts;
    if (new_bursts != 0) {
        extend_burst(now, TOUCH_BURST_MS);
    }
    if (s_touch != nullptr) {
        /* Only meaningful when the interrupt hook is installed; otherwise the
         * read works exactly as before. */
        s_dark_irq_taps = s_touch_irq_hooked ? new_bursts : 0;
        lv_indev_read(s_touch);
        s_dark_irq_taps = 0;
    }
    if (s_tick_handler != nullptr) {
        s_tick_handler();
    }

    if (motion_service::available()) {
#if defined(CONFIG_WATCH_IMU_WAKE_ON_MOTION)
        if (motion_service::wake_on_motion_armed()) {
            /* The IMU watches for movement itself; this is a GPIO read, not
             * I2C. Movement switches it back to the shake profile and samples
             * fast for a while. */
            if (motion_service::take_wake_on_motion_event()) {
                (void)motion_service::disarm_wake_on_motion();
                s_have_last_sample = false;
                /* A short settle instead of the usual 20 samples: the shake is
                 * already happening. Untested on the wrist; see the PR. */
                s_warmup_samples = 3;
                extend_burst(now, MOTION_BURST_MS);
                if (POWER_DIAGNOSTICS) {
                    ESP_LOGI(TAG, "Wake-on-motion event");
                }
            }
        } else
#endif
        {
            /* While idle every (slow) tick samples the IMU; during a burst
             * every other 50 ms tick does, which is the old 10 Hz cadence. */
            if (!s_burst_active || (s_dark_tick_counter++ & 1u) == 0u) {
                check_shake();
            }
        }
    }

    // A double-tap found by the read above must wake now, not one tick later.
    if (s_wake_requested.exchange(false)) {
        set_screen_on_now(true, s_wake_reason.load());
        return;
    }

    if (s_burst_active && static_cast<int32_t>(now - s_burst_until) >= 0) {
        s_burst_active = false;
        s_dark_tick_counter = 0;
#if defined(CONFIG_WATCH_IMU_WAKE_ON_MOTION)
        /* Quiet again: hand motion watching back to the IMU. */
        if (motion_service::available() && !motion_service::wake_on_motion_armed()) {
            (void)motion_service::arm_wake_on_motion(CONFIG_WATCH_IMU_WOM_THRESHOLD_MG);
        }
#endif
    }
    apply_dark_period();

#if defined(CONFIG_WATCH_PANEL_SLEEP)
    if (!s_panel_asleep &&
            lv_tick_elaps(s_dark_since_tick) >= CONFIG_WATCH_PANEL_SLEEP_AFTER_S * 1000U) {
        panel_sleep_in();
    }
#endif
}

}  // namespace

esp_err_t start(lv_display_t *display, esp_lcd_panel_handle_t panel)
{
    if (display == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_monitor != nullptr) {
        return ESP_OK;
    }

    s_display = display;
    s_panel = panel;
    load_settings();
    // The firmware registers touch through the LVGL adapter, not through
    // bsp_display_start(), so bsp_display_get_input_dev() stays NULL here.
    for (lv_indev_t *indev = lv_indev_get_next(nullptr); indev != nullptr;
            indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_display(indev) == display) {
            s_touch = indev;
            break;
        }
    }
    if (s_touch == nullptr) {
        ESP_LOGW(TAG, "Touch device unavailable; only shake can wake the screen");
    } else {
        s_orig_read_cb = lv_indev_get_read_cb(s_touch);
        if (s_orig_read_cb == nullptr) {
            ESP_LOGW(TAG, "Touch read callback unavailable");
            s_touch = nullptr;
        } else {
            lv_indev_set_read_cb(s_touch, wrapped_touch_read);
#if defined(CONFIG_WATCH_DARK_SLOW_TICK)
            /* Count touch starts from the controller's interrupt so the dark
             * tick can slow down. Without the hook the dark tick stays at
             * MONITOR_PERIOD_MS, exactly as before. */
            esp_lv_adapter_touch_callbacks_t callbacks = {};
            callbacks.on_interrupt = touch_irq_hook;
            if (esp_lv_adapter_set_touch_callbacks(s_touch, &callbacks) == ESP_OK) {
                s_touch_irq_hooked = true;
            } else {
                ESP_LOGW(TAG, "Touch interrupt hook unavailable; dark tick stays at %u ms",
                         static_cast<unsigned>(MONITOR_PERIOD_MS));
            }
#endif
        }
    }

    if (!motion_service::available()) {
        ESP_LOGW(TAG, "IMU unavailable; shake wake disabled");
    } else {
        // Claim the idle profile now: apps configured the sensor during install.
        motion_service::configure_idle();
    }

    s_screen_on = true;
    s_monitor = lv_timer_create(monitor_cb, MONITOR_PERIOD_MS, nullptr);
    if (s_monitor == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    // Boot straight into the dark state.
    set_screen_on_now(false, "boot");
    return ESP_OK;
}
void set_gesture_wake_handler(void (*handler)())
{
    s_gesture_wake_handler = handler;
}

void set_tick_handler(void (*handler)())
{
    s_tick_handler = handler;
}

void set_monitor_period_ms(uint32_t period_ms)
{
    // Below ~20 ms the worker would burn CPU for no benefit; ignore nonsense.
    if (period_ms >= 20) {
        s_pending_monitor_period.store(period_ms);
    }
}

void set_awake_shake_handler(void (*handler)())
{
    s_awake_shake_handler = handler;
    // First registration arms the detector for a lit screen; the reads right
    // after arming are still settling, so discard them.
    if (handler != nullptr) {
        s_shake_hits = 0;
        s_have_last_sample = false;
        s_warmup_samples = SHAKE_WARMUP_SAMPLES;
    }
}

void set_dark_timer(lv_timer_t *timer, uint32_t lit_period_ms, uint32_t dark_period_ms)
{
    if (timer == nullptr || s_dark_timer_count >= MAX_DARK_TIMERS) {
        return;
    }
    s_dark_timers[s_dark_timer_count++] = {timer, lit_period_ms, dark_period_ms};
    // Registration can happen after the panel is already dark (boot order), so
    // apply the dark period and phase right away when that is the case.
    if (!s_screen_on) {
        lv_timer_set_period(timer, dark_period_ms);
        lv_timer_reset(timer);
    }
}

void set_screen_state_handler(void (*handler)(bool on))
{
    s_screen_state_handler = handler;
}

void set_lit_double_tap_handler(void (*handler)())
{
    s_lit_double_tap_handler = handler;
    /* A handler change is a mode change: the half-pair from the old mode must
     * not complete under the new one. */
    s_lit_last_press_tick = 0;
    s_lit_sample_tick = 0;
}

void set_idle_dim_predicate(bool (*predicate)())
{
    s_idle_dim_predicate = predicate;
}

void set_brightness_cap(int pct)
{
    if (pct < 0) {
        pct = 0;
    } else if (pct > 100) {
        pct = 100;
    }
    const int previous = s_brightness_cap;
    s_brightness_cap = pct;
    if (!s_screen_on) {
        return;
    }
    if (s_dimmed) {
        /* The dim level follows the cap on its own; lifting the cap now must
         * not jump a dimmed panel back to full. */
        if (!s_sleep_fading && bsp_display_brightness_get() > dim_level()) {
            fade_brightness(bsp_display_brightness_get(), dim_level(), UNDIM_FADE_MS,
                            FadeDone::NOTHING);
        }
        return;
    }
    if (s_fade_timer != nullptr) {
        /* A wake or undim fade is still ramping. Stopping it here would leave
         * the panel at whatever partial level it had reached; retarget it to
         * the level the new cap allows instead. */
        fade_brightness(bsp_display_brightness_get(), capped_brightness(s_brightness),
                        UNDIM_FADE_MS, FadeDone::NOTHING);
        return;
    }

    const int current = bsp_display_brightness_get();
    if (pct < current) {
        bsp_display_brightness_set(pct);
    } else if (pct > previous && current <= previous) {
        // Lifting a cap we applied ourselves: go back to the user's level,
        // still honouring whatever cap remains. "<=", not "==": the BSP keeps
        // brightness as 0-255 and its getter floors, so a cap of 12 reads back
        // as 11 and an exact match would leave the panel stuck at the cap.
        bsp_display_brightness_set(capped_brightness(s_brightness));
    }
}

void clear_dark_timer(lv_timer_t *timer)
{
    for (int i = 0; i < s_dark_timer_count; ++i) {
        if (s_dark_timers[i].timer == timer) {
            s_dark_timers[i] = s_dark_timers[--s_dark_timer_count];
            return;
        }
    }
}

void set_user_brightness(int pct)
{
    if (pct < MIN_BRIGHTNESS) {
        pct = MIN_BRIGHTNESS;
    } else if (pct > 100) {
        pct = 100;
    }
    s_brightness = pct;
    if (s_screen_on && !s_dimmed) {
        stop_fade();
        bsp_display_brightness_set(capped_brightness(pct));
    }
    // Saved to NVS when the panel next goes dark.
}

int user_brightness(void)
{
    return s_brightness;
}

void set_idle_timeout_ms(uint32_t timeout_ms)
{
    if (timeout_ms < MIN_IDLE_TIMEOUT_MS) {
        timeout_ms = MIN_IDLE_TIMEOUT_MS;
    } else if (timeout_ms > MAX_IDLE_TIMEOUT_MS) {
        timeout_ms = MAX_IDLE_TIMEOUT_MS;
    }
    if (timeout_ms == s_idle_timeout_ms) {
        return;
    }
    s_idle_timeout_ms = timeout_ms;
    save_u32_setting(NVS_KEY_TIMEOUT, timeout_ms);
}

uint32_t idle_timeout_ms(void)
{
    return s_idle_timeout_ms;
}

void add_screen_state_listener(void (*listener)(bool on))
{
    if (listener == nullptr) {
        return;
    }
    for (auto &slot : s_screen_listeners) {
        if (slot == listener) {
            return;
        }
    }
    for (auto &slot : s_screen_listeners) {
        if (slot == nullptr) {
            slot = listener;
            return;
        }
    }
    ESP_LOGW(TAG, "Screen state listener table full");
}

void remove_screen_state_listener(void (*listener)(bool on))
{
    for (auto &slot : s_screen_listeners) {
        if (slot == listener) {
            slot = nullptr;
        }
    }
}

void set_keep_awake(bool keep_awake)
{
    s_keep_awake.store(keep_awake);
    if (keep_awake) {
        request_wake("keep-awake");
    }
}

bool is_screen_on(void)
{
    return s_screen_on;
}

void request_wake(const char *reason)
{
    s_wake_reason.store(reason != nullptr ? reason : "request");
    s_wake_requested.store(true);
}

}  // namespace brookesia::screen_wake
