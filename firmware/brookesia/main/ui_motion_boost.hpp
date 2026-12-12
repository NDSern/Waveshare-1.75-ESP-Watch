/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "lvgl.h"

/*
 * Full speed only while something moves.
 *
 * The watch idles at 80 MHz with LVGL's refresh, animation and touch-read timers
 * at 33 ms. That is right for a still clock, but an animation or a drag rendered
 * at 80 MHz and sampled 30 times a second visibly stutters. This raises the CPU
 * to 240 MHz and the three timers to 16 ms only while a redraw is driven by a
 * finger on the glass or by running animations, then drops back ~250 ms after the
 * motion stops. A still screen, a dark panel or a static finger costs nothing.
 *
 * Animations alone (no finger) can hold the boost for at most a few seconds per
 * episode, so a spinner left running does not pin the chip at full speed.
 */
void ui_motion_boost_start(lv_display_t *display);

/* Called on every panel state change; dark drops the boost at once. */
void ui_motion_boost_set_screen_on(bool on);
