/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "lvgl.h"

/*
 * Soft cut between screens.
 *
 * Brookesia switches screens with a plain lv_screen_load(): opening an app,
 * going back to the launcher or returning to the clock replaced the whole frame
 * at once. Its own screen-load animations are not usable here, because the core
 * deletes an app's screen straight after loading the next one, and LVGL keeps
 * drawing the previous screen until such an animation ends.
 *
 * Instead, whenever the active screen changes while the panel is lit, a black
 * veil is laid over the new screen on the top layer before its first frame is
 * rendered and faded away. On the AMOLED that reads as the new screen rising out
 * of black. The veil is not clickable and lives on lv_layer_top(), so it never
 * touches the screens Brookesia owns and touches pass straight through it.
 */
void ui_screen_transition_start(lv_display_t *display);
