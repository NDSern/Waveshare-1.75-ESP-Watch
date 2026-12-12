/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */
#include "ui_screen_transition.hpp"

#include "screen_wake.hpp"

namespace {

/* Long enough to read as motion, short enough that a tap never feels slow. */
constexpr uint32_t REVEAL_MS = 220;
/* Starting opacity of the veil. Not fully opaque: the first frame already shows
 * a hint of the new screen, which keeps the cut from looking like a blink. */
constexpr lv_opa_t VEIL_START_OPA = 235;

lv_display_t *s_display = nullptr;
lv_obj_t *s_last_screen = nullptr;
lv_obj_t *s_veil = nullptr;

void veil_opa_cb(void *obj, int32_t value)
{
    lv_obj_set_style_bg_opa(static_cast<lv_obj_t *>(obj), static_cast<lv_opa_t>(value), 0);
}

void veil_done_cb(lv_anim_t *)
{
    if (s_veil != nullptr) {
        lv_obj_add_flag(s_veil, LV_OBJ_FLAG_HIDDEN);
    }
}

lv_obj_t *veil()
{
    if (s_veil != nullptr) {
        return s_veil;
    }
    s_veil = lv_obj_create(lv_display_get_layer_top(s_display));
    lv_obj_remove_style_all(s_veil);
    lv_obj_set_size(s_veil, lv_pct(100), lv_pct(100));
    lv_obj_center(s_veil);
    lv_obj_set_style_bg_color(s_veil, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_veil, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(s_veil, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_veil, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_veil, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_add_flag(s_veil, LV_OBJ_FLAG_HIDDEN);
    return s_veil;
}

/* Runs before every refresh, ahead of layout and before the dirty areas are
 * joined, so a veil created here is part of the very frame that first shows the
 * new screen. */
void on_refr_start(lv_event_t *)
{
    lv_obj_t *screen = lv_display_get_screen_active(s_display);
    if (screen == s_last_screen) {
        return;
    }
    const bool first = s_last_screen == nullptr;
    s_last_screen = screen;
    /* A dark panel shows nothing to soften, and the wake path renders the face
     * into GRAM before lighting it; screen_wake fades the brightness there. */
    if (first || screen == nullptr || !brookesia::screen_wake::is_screen_on()) {
        return;
    }

    lv_obj_t *v = veil();
    lv_obj_remove_flag(v, LV_OBJ_FLAG_HIDDEN);
    /* Above anything else on the top layer that was there before, but an
     * overlay raised later (the pairing code) still goes over it. */
    lv_obj_move_foreground(v);

    lv_anim_delete(v, veil_opa_cb);
    veil_opa_cb(v, VEIL_START_OPA);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, v);
    lv_anim_set_exec_cb(&a, veil_opa_cb);
    lv_anim_set_values(&a, VEIL_START_OPA, LV_OPA_TRANSP);
    lv_anim_set_duration(&a, REVEAL_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_completed_cb(&a, veil_done_cb);
    lv_anim_start(&a);
}

}  // namespace

void ui_screen_transition_start(lv_display_t *display)
{
    if (display == nullptr || s_display != nullptr) {
        return;
    }
    s_display = display;
    s_last_screen = lv_display_get_screen_active(display);
    lv_display_add_event_cb(display, on_refr_start, LV_EVENT_REFR_START, nullptr);
}
