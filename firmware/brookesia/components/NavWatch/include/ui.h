/* WatchNav text layer: turn banner (distance + street name), clock, and the
 * edge distance arc / arrive pulse. Overlays on top of the map canvas. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAVWATCH_UI_NAME_MAX 64
#define NAVWATCH_UI_LANES_MAX 8

void ui_init(lv_obj_t *scr);
void ui_tick(void); /* call under display lock, once per render frame */

/* Next-turn street name from the companion; NULL or "" clears it. */
void ui_set_turn_name(const char *name);

/* Current local time, bottom of the screen. valid=false hides it. */
void ui_set_clock(int hour, int minute, bool valid);

/* Arrival clock time from the phone. 0 (or a past epoch) hides it. */
void ui_set_eta(int64_t arrival_epoch);

/* Called on a shake while NavWatch is open: shows the arrival time for
 * ETA_REVEAL_MS. Does nothing when no usable ETA has arrived. */
void ui_reveal_eta(void);

/* Lane guidance for the upcoming manoeuvre (raw {u16,u16} entries).
 * count 0 clears it. Shown in place of the street name when the manoeuvre is
 * close enough and at least one lane is highlighted. */
void ui_set_lanes(const uint8_t *lanes, uint8_t count);

/* True while the lane strip is occupying the name row, and the entries to
 * draw. The renderer paints them into the canvas cap. */
bool ui_lanes_active(void);
const uint8_t *ui_lanes_data(void);
uint8_t ui_lanes_count(void);

#ifdef __cplusplus
}
#endif
