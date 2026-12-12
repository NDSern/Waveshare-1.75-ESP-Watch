/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Screen wake manager.
 *
 * Keeps the AMOLED dark until the user double-taps or shakes the watch, and
 * turns it dark again after a period without touch.
 *
 * "Dark" is two steps: brightness 0 on the panel's brightness register, then
 * DISPOFF (0x28).  Brightness alone only rewrites 0x51; the CO5300 keeps
 * scanning its GRAM at 60 Hz and driving the panel, which is why the panel was
 * never actually free of charge.  DISPOFF stops the scan-out.  GRAM is retained,
 * DISPON (0x29) restores the last frame instantly, and the CST9217 is a separate
 * chip on its own reset (GPIO40), so touch stays fully operative while dark.
 *
 * Lighting and darkening are faded on the brightness register: a wake rises
 * over a fraction of a second, and an idle timeout first dims the panel for a
 * few seconds (a touch brings it back) before fading it out and gating it.
 *
 * Sleep In is used only after a longer dark spell (CONFIG_WATCH_PANEL_SLEEP):
 * the first glances after the screen goes dark stay instant on DISPOFF, and a
 * wake after Sleep In sends Sleep Out alone, with a short settle time, rather
 * than the BSP's full init sequence (which carries 1200 ms of delays and writes
 * brightness 0xFF). Deep Standby is still not used.
 *
 * While dark the monitor ticks slowly (CONFIG_WATCH_DARK_SLOW_TICK) and the
 * touch controller's interrupt tells it that a tap happened in between; it then
 * samples fast for about a second to catch the second tap. Rendering is paused
 * while dark and done once, before the panel lights, on every wake.
 *
 * While dark the touch read callback is wrapped: presses are consumed for
 * double-tap detection and reported as released downwards, so the app tree and
 * the gesture navigation never receive them.
 *
 * Shake waking is switched off while sustained wrist motion is recognised
 * (running, typing, a long session at the keyboard). The first two shake wakes
 * still happen; a third within thirty seconds marks the activity and the panel
 * stays dark until the wrist has been still for ten seconds.
 */

#pragma once

#include <esp_err.h>
#include <esp_lcd_types.h>

#include "lvgl.h"

namespace brookesia::screen_wake {

// Installs the touch wrapper and the idle/shake monitor, then goes dark.
// The clock face must already be the active screen.  `panel` is driven with
// DISPOFF/DISPON while the screen goes dark and lights again; pass NULL to fall
// back to brightness-only blanking.
esp_err_t start(lv_display_t *display, esp_lcd_panel_handle_t panel);

// Skips the idle timeout while true (for apps that need the screen lit).
void set_keep_awake(bool keep_awake);

// The wearer's brightness, 20-100. Applies now (within any cap) and is saved
// to NVS the next time the panel goes dark, so a slider drag is one flash
// write. Use this instead of bsp_display_brightness_set() for user settings.
void set_user_brightness(int pct);
int user_brightness(void);

// Lit time after the last touch before the dim starts, on the clock face.
// Saved to NVS. Apps get a longer timeout through the idle predicate.
void set_idle_timeout_ms(uint32_t timeout_ms);
uint32_t idle_timeout_ms(void);

// Extra dark/lit listeners, called after the screen state handler, on the LVGL
// task. For apps that animate and should stop while nobody can see them.
// Up to four; adding the same function twice is a no-op.
void add_screen_state_listener(void (*listener)(bool on));
void remove_screen_state_listener(void (*listener)(bool on));

// Runs before a double-tap or shake wake lights the panel, on the LVGL task.
// Use it to make the clock face the visible screen for every gesture wake.
// Calls triggered by set_keep_awake() are not routed here.
//
// Note: shake wakes are suppressed while sustained wrist motion is detected
// (repeated shake bursts, e.g. while running or typing) so the panel stays
// dark instead of waking every few seconds. Double-tap and every other wake
// reason are unaffected; ten seconds of stillness restores shake waking.
void set_gesture_wake_handler(void (*handler)());

// Runs when a shake is detected while the panel is already lit, on the LVGL
// task. Only called if registered, and only while the screen is on. This is
// deliberately separate from the gesture wake path: a shake during navigation
// must not re-show the clock face.
void set_awake_shake_handler(void (*handler)());

// Runs on every dark/lit transition, on the LVGL task, after the panel and the
// idle timers have been updated. `on` is true when the panel has just lit.
// Used to park pollers that are pointless while dark (the gesture detector's
// 20 ms touch poll, which also reads I2C).
void set_screen_state_handler(void (*handler)(bool on));

// Runs when two taps land on a lit panel: two press edges within 700 ms and
// 40 px of each other. Detected from the touch read rather than through LVGL
// object hit-testing, because the gesture widget calls lv_indev_reset() and
// raises a clickable mask when a gesture starts, which aborts an in-flight
// object press and makes a double tap on the app tree unreliable.
//
// Only fires while the panel is lit and only if registered. Pass nullptr to
// stop listening; the half-pair from an earlier tap is dropped either way, so a
// tap from one mode cannot complete a pair under the next.
void set_lit_double_tap_handler(void (*handler)());

// Decides whether the idle timeout may darken the panel. Called on the LVGL
// task, only when the timeout has already elapsed, and only if keep_awake is
// false. Return false to stay lit (it is asked again on later ticks). main.cpp
// uses it to give apps a longer timeout than the clock face. It is not asked
// after a notification wake the wearer has not touched. A null predicate means
// the timeout always applies.
void set_idle_dim_predicate(bool (*predicate)());

bool is_screen_on(void);

// Registers a timer to be stretched and phase-aligned while the panel is dark.
//
// Scattered polls are what keeps the chip from staying asleep: three
// independent 100 ms timers plus the BLE polls woke it ~40 times a second at
// phases that never coincided, so every wake paid the light-sleep entry/exit
// cost for almost no work (CPU busy 1%, 34% of uptime awake). Slowing these
// timers while dark and resetting them together makes LVGL service them in one
// pass, so the chip sleeps once per tick instead of once per timer.
//
// `dark_period_ms` should be a multiple of the monitor period so the
// timers keep landing on the same tick. The lit period is restored on wake.
void set_dark_timer(lv_timer_t *timer, uint32_t lit_period_ms, uint32_t dark_period_ms);

// Unregisters a timer added with set_dark_timer(). Call before deleting the
// timer: the table holds raw pointers, so a deleted entry would be a
// use-after-free on the next screen transition.
void clear_dark_timer(lv_timer_t *timer);

// Ceiling for the panel brightness while this is set, 0-100 (100 = no cap).
// Applies on every wake and immediately if the screen is lit. Consumers that
// cover the screen with bright content for long stretches (navigation) use it
// to stop a full-brightness map from eating the pack. The user's own setting
// is preserved; it is not overwritten by the capped value.
void set_brightness_cap(int pct);

// Asks for a wake, from any context. Applied by the monitor on the LVGL task.
void request_wake(const char *reason);

// Work that should ride along with the monitor tick instead of owning a timer.
//
// While dark, three dark timers (monitor, touch read, home button) were stamped
// a few ms apart by sequential execution inside one lv_timer_handler pass. The
// adapter's task_min_delay_ms floor then scheduled that few-ms gap as a second
// pass, so the dark group woke the chip twice per tick (~20/s) instead of once
// (~10/s). At the old 5 ms floor that second window was also too short for the
// 8 ms idle gate, so it could not even sleep; at 10 ms it sleeps but still costs
// a full wake. Folding the extra polls into the monitor tick keeps one timer per
// period, which is the part alignment cannot fix.
void set_tick_handler(void (*handler)());

// Diagnostic: change the dark tick cadence at runtime. Applied on the next
// monitor pass, so it is safe to call from any task. Product builds keep the
// compiled period; this exists to separate awake current from sleep current.
void set_monitor_period_ms(uint32_t period_ms);

}  // namespace brookesia::screen_wake
