/* NavWatch screen layout, shared by the UI and the camera.
 *
 * The top cap (arrow + distance + street name or lanes) covers this strip of
 * the canvas. The camera frames road only for the clear area below FRAME_TOP_Y,
 * so the zoom and the layout cannot drift apart.
 *
 *   24 .. 80   turn arrow (56 px box)
 *   82 .. 108  distance text
 *  112 .. 146  street name or lane strip
 *  150         cap bottom (150..162 gradient to full brightness)
 *  162 .. 336  framed road ahead  (ANCHOR_Y - FRAME_TOP_Y = 174 px)
 *  336         position arrow anchor
 *  364         arrival time (shake reveal only)
 *  400         clock
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define NAV_CX 233

/* Turn arrow box. */
#define NAV_ARROW_BOX 56
#define NAV_ARROW_TOP 24

/* Cap: rows above this are dimmed; the road is framed from here down. */
#define NAV_CAP_BOTTOM_Y 150
#define NAV_CAP_FADE_ROWS 12

/* Text rows inside the cap. */
#define NAV_DIST_Y 82
#define NAV_NAME_Y 112

/* Position anchor: the driver's own point on screen. */
#define NAV_ANCHOR_Y 336

/* Clear pixels of road ahead of the puck. */
#define NAV_AHEAD_PX (NAV_ANCHOR_Y - (NAV_CAP_BOTTOM_Y + NAV_CAP_FADE_ROWS))

#ifdef __cplusplus
}
#endif
