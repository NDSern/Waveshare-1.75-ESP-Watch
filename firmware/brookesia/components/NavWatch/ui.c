/* WatchNav turn banner + clock.
 *
 * Geometry on the map canvas (renderer_draw_turn_arrow) supplies the turn
 * arrow; this file owns the text layer:
 *  - distance to the next turn ("250 m" / "1.2 km")
 *  - the name of the street to turn onto (Vietnamese-capable font)
 *  - current time, bottom-centre
 *  - edge distance arc, roundabout ring, arrive pulse (unchanged)
 * Street names never appear on the map itself.
 */

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "nav_layout.h"
#include "nav_model.h"
#include "renderer.h"
#include "ui.h"

LV_FONT_DECLARE(font_nav_name_24);

#define TURN_LOOKAHEAD_M 300

#define CLOCK_Y 400

/* Arrival time sits between the position arrow (anchor 336, wings to 351) and
 * the clock at 400. Shown only for ETA_REVEAL_MS after a shake. */
#define ETA_Y 364
#define ETA_REVEAL_MS 8000

#define COL_ACCENT   0x27C1A8
#define COL_SECONDARY 0x8E8E93
#define COL_TRACK    0x10202A

/* Edge distance arc. Its stroke grows inward from the arc's own box, so the
 * band it occupies is [NAV_RING_DIAMETER/2 - NAV_RING_STROKE, NAV_RING_DIAMETER/2]
 * = 214..224 px from screen centre. That leaves 5 px of clear road to the
 * battery ring, which lives on the LVGL system layer at 464 px / 3 px stroke
 * (229..232), and 5 px to the roundabout ring, whose top edge reaches 209.
 * Changing either number eats that margin. */
#define NAV_RING_DIAMETER 448
#define NAV_RING_STROKE   10
#define COL_EDGE_TRACK    0x0A1A22
#define COL_EDGE_VALUE    0x33EAFF

/* Lanes replace the street name only close to the junction, and need more
 * warning at speed than the 300 m arrow cue (15 s at 100 km/h is 417 m). */
#define LANES_CUE_MIN_M 300
#define LANES_CUE_SPEED_S 15

static lv_obj_t *s_ring;     /* roundabout circle */
static lv_obj_t *s_arc;      /* edge distance indicator */
static lv_obj_t *s_dot;      /* arrive pulse */
static lv_obj_t *s_dist;     /* distance text */
static lv_obj_t *s_name;     /* street name */
static lv_obj_t *s_clock;    /* current time */
static lv_obj_t *s_eta;      /* arrival time, revealed by a shake */

static char s_turn_name[NAVWATCH_UI_NAME_MAX + 1];
static int64_t s_eta_epoch;
static uint32_t s_eta_shown_tick;
static bool s_eta_visible;

/* Lane strip: raw wire entries, shown in place of the street name. */
static uint8_t s_lanes[NAVWATCH_UI_LANES_MAX * 4];
static uint8_t s_lane_count;
static bool s_lanes_shown;

static void show(lv_obj_t *o, bool on)
{
    if (o == NULL) {
        return;
    }
    if (on) {
        lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}

static void dot_anim_cb(void *var, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

void ui_init(lv_obj_t *scr)
{
    s_turn_name[0] = '\0';
    s_eta_epoch = 0;
    s_eta_shown_tick = 0;
    s_eta_visible = false;

    /* roundabout ring (gap at bottom), paired with straight turn arrow */
    s_ring = lv_arc_create(scr);
    lv_obj_set_pos(s_ring, NAV_CX - NAV_ARROW_BOX / 2, NAV_ARROW_TOP);
    lv_obj_set_size(s_ring, NAV_ARROW_BOX, NAV_ARROW_BOX);
    lv_arc_set_bg_angles(s_ring, 0, 300);
    lv_arc_set_rotation(s_ring, 120);
    lv_arc_set_value(s_ring, 100);
    lv_obj_remove_style(s_ring, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_ring, 7, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_ring, 7, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_ring, lv_color_hex(COL_TRACK), LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_ring, lv_color_hex(0x00E5FF), LV_PART_INDICATOR);
    show(s_ring, false);

    /* Distance and street name sit on the canvas cap strip, which is drawn
     * dark enough for them to read without their own backdrop. */
    s_dist = lv_label_create(scr);
    lv_label_set_text_static(s_dist, "");
    lv_obj_set_style_text_font(s_dist, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_dist, lv_color_white(), 0);
    lv_obj_align(s_dist, LV_ALIGN_TOP_MID, 0, NAV_DIST_Y);
    show(s_dist, false);

    s_name = lv_label_create(scr);
    lv_label_set_text_static(s_name, "");
    lv_label_set_long_mode(s_name, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_name, 320);
    lv_obj_set_style_text_align(s_name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_name, &font_nav_name_24, 0);
    lv_obj_set_style_text_color(s_name, lv_color_hex(COL_ACCENT), 0);
    lv_obj_align(s_name, LV_ALIGN_TOP_MID, 0, NAV_NAME_Y);
    show(s_name, false);

    /* edge distance arc: fills clockwise from top as turn approaches.
     * Sits inside the battery ring on the system layer; see NAV_RING_* above. */
    s_arc = lv_arc_create(scr);
    lv_obj_set_size(s_arc, NAV_RING_DIAMETER, NAV_RING_DIAMETER);
    lv_obj_center(s_arc);
    lv_arc_set_bg_angles(s_arc, 0, 360);
    lv_arc_set_rotation(s_arc, 270);
    lv_arc_set_value(s_arc, 0);
    lv_obj_remove_style(s_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_arc, NAV_RING_STROKE, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc, NAV_RING_STROKE, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_EDGE_TRACK), LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_EDGE_VALUE), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_arc, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_arc, LV_OPA_COVER, LV_PART_INDICATOR);
    /* Only the strokes may paint: a theme background on the main part would fill
     * a 448 px disc over the map. */
    lv_obj_set_style_bg_opa(s_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_opa(s_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    show(s_arc, false);

    /* clock: always visible while navigating */
    s_clock = lv_label_create(scr);
    lv_label_set_text_static(s_clock, "");
    lv_obj_set_style_text_font(s_clock, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_clock, lv_color_hex(COL_SECONDARY), 0);
    lv_obj_align(s_clock, LV_ALIGN_TOP_MID, 0, CLOCK_Y);
    show(s_clock, false);

    /* arrival time: hidden until a shake asks for it */
    s_eta = lv_label_create(scr);
    lv_label_set_text_static(s_eta, "");
    lv_obj_set_style_text_font(s_eta, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_eta, lv_color_hex(COL_ACCENT), 0);
    lv_obj_align(s_eta, LV_ALIGN_TOP_MID, 0, ETA_Y);
    show(s_eta, false);

    /* arrive dot with infinite opa pulse */
    s_dot = lv_obj_create(scr);
    lv_obj_set_size(s_dot, 26, 26);
    lv_obj_center(s_dot);
    lv_obj_set_style_radius(s_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_dot, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_dot, 0, 0);
    lv_obj_remove_flag(s_dot, LV_OBJ_FLAG_SCROLLABLE);
    show(s_dot, false);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_dot);
    lv_anim_set_exec_cb(&a, dot_anim_cb);
    lv_anim_set_values(&a, 60, 255);
    lv_anim_set_duration(&a, 800);
    lv_anim_set_reverse_duration(&a, 800);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}

void ui_set_turn_name(const char *name)
{
    const char *text = (name != NULL) ? name : "";
    if (strcmp(text, s_turn_name) == 0) {
        return;
    }
    strncpy(s_turn_name, text, NAVWATCH_UI_NAME_MAX);
    s_turn_name[NAVWATCH_UI_NAME_MAX] = '\0';
    if (s_name != NULL) {
        lv_label_set_text(s_name, s_turn_name);
    }
}

void ui_set_clock(int hour, int minute, bool valid)
{
    if (s_clock == NULL) {
        return;
    }
    if (!valid) {
        show(s_clock, false);
        return;
    }
    lv_label_set_text_fmt(s_clock, "%02d:%02d", hour, minute);
    show(s_clock, true);
}

void ui_set_eta(int64_t arrival_epoch)
{
    s_eta_epoch = (arrival_epoch > 0) ? arrival_epoch : 0;
    if (s_eta_epoch == 0) {
        // No estimate: a shake must not reveal an empty label.
        s_eta_visible = false;
        show(s_eta, false);
    }
}

void ui_reveal_eta(void)
{
    if (s_eta_epoch <= 0) {
        return;
    }
    // An arrival time already in the past is stale information.
    if (s_eta_epoch <= (int64_t)time(NULL)) {
        return;
    }
    s_eta_shown_tick = lv_tick_get();
    s_eta_visible = true;
}

void ui_set_lanes(const uint8_t *lanes, uint8_t count)
{
    if (lanes == NULL || count == 0 || count > NAVWATCH_UI_LANES_MAX) {
        s_lane_count = 0;
        s_lanes_shown = false;
        return;
    }
    memcpy(s_lanes, lanes, (size_t)count * 4);
    s_lane_count = count;
    s_lanes_shown = false;  /* re-evaluated on the next tick */
}

/* Lanes are worth the space only when a manoeuvre is close and there is more
 * than one lane to choose between. */
static bool lanes_should_show(uint8_t turn_type, uint16_t dist)
{
    if (s_lane_count < 2 || s_lane_count > 6) {
        return false;
    }
    if (turn_type < 1 || turn_type > 8 || dist == 0xFFFF) {
        return false;
    }
    /* At least one lane has to be highlighted, or the strip says nothing. */
    bool any_hi = false;
    for (uint8_t i = 0; i < s_lane_count; i++) {
        if ((s_lanes[i * 4 + 2] | (s_lanes[i * 4 + 3] << 8)) != 0) {
            any_hi = true;
            break;
        }
    }
    if (!any_hi) {
        return false;
    }
    const uint16_t speed_kmh = (uint16_t)(nav_model_speed_mps() * 3.6f);
    /* 15 s at the current speed, in metres: km/h / 3.6 * 15. */
    const uint32_t cue_m = (uint32_t)speed_kmh * LANES_CUE_SPEED_S * 1000u / 3600u;
    const uint32_t window = cue_m > LANES_CUE_MIN_M ? cue_m : LANES_CUE_MIN_M;
    return dist <= window;
}

static void refresh_eta_label(void)
{
    if (!s_eta_visible) {
        show(s_eta, false);
        return;
    }
    if (lv_tick_elaps(s_eta_shown_tick) >= ETA_REVEAL_MS) {
        s_eta_visible = false;
        show(s_eta, false);
        return;
    }
    struct tm arrival = {};
    const time_t epoch = (time_t)s_eta_epoch;
    localtime_r(&epoch, &arrival);
    lv_label_set_text_fmt(s_eta, "arrive %02d:%02d", arrival.tm_hour, arrival.tm_min);
    show(s_eta, true);
}

static void format_distance(char *out, size_t cap, uint16_t dist)
{
    if (dist >= 950) {
        /* 950 m and up reads better in kilometres. */
        const unsigned km10 = ((unsigned)dist + 50u) / 100u;   /* tenths of a km */
        snprintf(out, cap, "%u.%u km", km10 / 10u, km10 % 10u);
    } else {
        /* Round to 10 m so the number does not jitter on every packet. */
        const unsigned m = ((unsigned)dist + 5u) / 10u * 10u;
        snprintf(out, cap, "%u m", m);
    }
}

void ui_tick(void)
{
    refresh_eta_label();

    if (!nav_model_has_state()) {
        show(s_ring, false);
        show(s_arc, false);
        show(s_dot, false);
        show(s_dist, false);
        show(s_name, false);
        return;
    }

    const uint8_t tt = nav_model_turn_type();
    const uint16_t dist = nav_model_turn_dist();
    const bool arrive = (tt == 9);

    if (arrive) {
        show(s_ring, false);
        show(s_arc, false);
        show(s_dist, false);
        show(s_name, false);
        show(s_dot, true);
        return;
    }
    show(s_dot, false);
    show(s_ring, false);

    const bool cue = dist != 0xFFFF && dist < TURN_LOOKAHEAD_M;
    const bool arrow = cue && tt >= 1 && tt <= 8;
    if (arrow) {
        if (tt == 8) {
            show(s_ring, true);
        }
        lv_arc_set_value(s_arc, (int32_t)(TURN_LOOKAHEAD_M - dist) * 100 / TURN_LOOKAHEAD_M);
        show(s_arc, true);
    } else {
        show(s_arc, false);
    }

    /* Distance once a manoeuvre is pending, plus its street name. A manoeuvre
     * further out than the cue window still gets its distance, so the driver
     * sees "1.2 km, turn right onto X" early. The turn arrow itself is painted
     * into the canvas by renderer_draw_hud(). */
    const bool pending = dist != 0xFFFF && tt >= 1 && tt <= 8;
    if (pending) {
        char buf[16];
        format_distance(buf, sizeof(buf), dist);
        lv_label_set_text(s_dist, buf);
        show(s_dist, true);
        /* Lanes take the street-name row while close to the junction; the name
         * was read on earlier glances and the lanes matter more now. */
        s_lanes_shown = lanes_should_show(tt, dist);
        show(s_name, !s_lanes_shown && s_turn_name[0] != '\0');
    } else {
        show(s_dist, false);
        show(s_name, false);
        s_lanes_shown = false;
    }
}

bool ui_lanes_active(void) { return s_lanes_shown; }
const uint8_t *ui_lanes_data(void) { return s_lanes; }
uint8_t ui_lanes_count(void) { return s_lanes_shown ? s_lane_count : 0; }
