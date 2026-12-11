/* WatchNav renderer — see renderer.h.
 *
 * Transform: world meters (x east, y north) -> screen px, heading-up:
 *   rx = dx*cos(h) - dy*sin(h);  ry = dx*sin(h) + dy*cos(h)
 *   X = W/2 + rx*s;              Y = H/2 - ry*s
 * (h = travel heading; a point straight ahead always lands above center.)
 */
#include "renderer.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "map_store.h"
#include "nav_layout.h"

#define ZOOM_MID_PX_PER_M 1.0f

static const char *TAG = "renderer";

#define RGB565(r, g, b) ((uint16_t)(((r) >> 3) << 11 | ((g) >> 2) << 5 | ((b) >> 3)))
#define COL_BG          0x0000
/* Streets were 0x3A/0x5A grey: too dark to read outdoors on the AMOLED. */
#define COL_WATER       RGB565(0x0C, 0x22, 0x38)
#define COL_STREET      RGB565(0x4C, 0x4C, 0x4C)
#define COL_STREET_MAJ  RGB565(0x78, 0x78, 0x78)
#define COL_ROUTE_UNDER RGB565(0x00, 0x38, 0x44)
#define COL_ROUTE       RGB565(0x00, 0xE5, 0xFF)
/* Driven part of the route: dim teal, no glow, so the upcoming road is the
 * only bright thing on screen (Mapbox/OsmAnd call this "route eat-up"). */
#define COL_ROUTE_DONE  RGB565(0x00, 0x50, 0x5A)
#define COL_ARROW       0xFFFF
/* Upcoming route while the phone link is stale: grey, so a frozen map does not
 * look like live guidance. */
#define COL_ROUTE_STALE RGB565(0x5A, 0x6E, 0x74)
#define COL_PIN         RGB565(0xFF, 0x3B, 0x30)
#define COL_ARROW_OFF   RGB565(0xFF, 0xB3, 0x00)
#define COL_ARROW_STALE RGB565(0xFF, 0x45, 0x3A)
#define COL_ARROW_STALE_DIM RGB565(0x7A, 0x18, 0x10)

#define CENTER_X (RENDER_W / 2)
#define CENTER_Y (RENDER_H / 2)
#define CLIP_MARGIN 8
#define WATER_MAX_PTS 4096
#define XSECT_MAX 64

/* classes 0-6 = roads, 7 = route underlay, 8 = route bright.
 * Widths are in screen pixels per zoom band, so far-out views stay readable:
 * a fixed 5 px trunk at 0.35 px/m would read as a 14 m wide road and merge
 * with its neighbours. */
#define N_CLASSES 9
#define SPAN_ROWS_MAX 16

typedef struct {
    float px_per_m;                 /* lower bound of the band */
    float widths[N_CLASSES];
    bool hide_service;              /* class 5 */
    bool hide_residential;          /* class 4 */
} lod_band_t;

/* Ascending by px_per_m; the last band whose bound is met wins. */
static const lod_band_t BANDS[] = {
    /* far: below 0.7 px/m */
    {0.0f, {4.0f, 3.0f, 2.5f, 2.0f, 1.5f, 1.5f, 1.5f, 9.0f, 5.0f}, true, true},
    /* mid: 0.7 - 1.5 px/m (the previous fixed widths) */
    {0.7f, {5.0f, 4.0f, 3.0f, 2.5f, 1.5f, 1.5f, 2.0f, 10.0f, 6.0f}, false, false},
    /* near: above 1.5 px/m */
    {1.5f, {7.0f, 6.0f, 5.0f, 4.0f, 3.0f, 2.5f, 3.0f, 12.0f, 7.0f}, false, false},
};
#define N_BANDS ((int)(sizeof(BANDS) / sizeof(BANDS[0])))

typedef struct {
    int8_t dy, half;
} span_row_t;
static span_row_t s_spans[N_CLASSES][SPAN_ROWS_MAX];
static uint8_t s_span_n[N_CLASSES];

static int s_band = -1;
static bool s_hide_service = false;
static bool s_hide_residential = false;
/* Roads actually stroked in the last renderer_draw(). Diagnostic only: lets the
 * app report 'tile loaded but drew nothing' without a screen grab. */
static uint32_t s_last_drawn;

static lv_obj_t *s_canvas;
static uint16_t *s_buf;
static float *s_wx, *s_wy; /* water transform scratch */

static void rebuild_spans(const float *widths)
{
    for (int c = 0; c < N_CLASSES; c++) {
        float r = widths[c] / 2.0f;
        int rmax = (int)ceilf(r);
        uint8_t n = 0;
        for (int dy = -rmax; dy <= rmax && n < SPAN_ROWS_MAX; dy++) {
            float v = r * r - (float)(dy * dy);
            int half = v > 0 ? (int)floorf(sqrtf(v) + 0.5f) : 0;
            s_spans[c][n].dy = (int8_t)dy;
            s_spans[c][n].half = (int8_t)half;
            n++;
        }
        s_span_n[c] = n;
    }
}

/* Picks the band for this zoom. Hysteresis: entering a band needs 10 % past its
 * edge, leaving needs 10 % back, so a zoom hovering on a boundary cannot
 * rebuild the span table (and flicker road widths) every frame. */
static void select_band(float px_per_m)
{
    int want = 0;
    for (int i = 0; i < N_BANDS; i++) {
        if (px_per_m >= BANDS[i].px_per_m) {
            want = i;
        }
    }
    if (s_band >= 0 && want != s_band) {
        if (want > s_band) {
            if (px_per_m < BANDS[want].px_per_m * 1.1f) {
                want = s_band;
            }
        } else {
            if (px_per_m >= BANDS[s_band].px_per_m * 0.9f) {
                want = s_band;
            }
        }
    }
    if (want == s_band) {
        return;
    }
    s_band = want;
    rebuild_spans(BANDS[want].widths);
    s_hide_service = BANDS[want].hide_service;
    s_hide_residential = BANDS[want].hide_residential;
    ESP_LOGI(TAG, "LOD band %d at %.2f px/m", want, px_per_m);
}

void renderer_init(lv_obj_t *parent)
{
    /* Buffers outlive the app's screen: allocate once, recreate only the
     * canvas each time the app opens. */
    if (!s_buf) {
        s_buf = heap_caps_malloc(RENDER_W * RENDER_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    }
    if (!s_wx) {
        s_wx = heap_caps_malloc(WATER_MAX_PTS * sizeof(float), MALLOC_CAP_SPIRAM);
    }
    if (!s_wy) {
        s_wy = heap_caps_malloc(WATER_MAX_PTS * sizeof(float), MALLOC_CAP_SPIRAM);
    }
    if (!s_buf || !s_wx || !s_wy) {
        ESP_LOGE(TAG, "PSRAM alloc failed");
        s_canvas = NULL;
        return;
    }
    if (s_band < 0) {
        select_band(ZOOM_MID_PX_PER_M);
    }
    s_canvas = lv_canvas_create(parent);
    lv_canvas_set_buffer(s_canvas, s_buf, RENDER_W, RENDER_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_center(s_canvas);
    memset(s_buf, 0, RENDER_W * RENDER_H * sizeof(uint16_t));
}

static inline void stamp(int x, int y, int cls, uint16_t col)
{
    for (uint8_t i = 0; i < s_span_n[cls]; i++) {
        int yy = y + s_spans[cls][i].dy;
        if (yy < 0 || yy >= RENDER_H) {
            continue;
        }
        int half = s_spans[cls][i].half;
        int x0 = x - half, x1 = x + half;
        if (x1 < 0 || x0 >= RENDER_W) {
            continue;
        }
        if (x0 < 0) x0 = 0;
        if (x1 >= RENDER_W) x1 = RENDER_W - 1;
        uint16_t *row = s_buf + yy * RENDER_W;
        for (int xx = x0; xx <= x1; xx++) {
            row[xx] = col;
        }
    }
}

/* Liang-Barsky clip against expanded canvas rect; false = fully outside */
static bool clip_seg(float *x0, float *y0, float *x1, float *y1)
{
    const float xmin = -CLIP_MARGIN, ymin = -CLIP_MARGIN;
    const float xmax = RENDER_W + CLIP_MARGIN, ymax = RENDER_H + CLIP_MARGIN;
    float dx = *x1 - *x0, dy = *y1 - *y0;
    float t0 = 0.0f, t1 = 1.0f;
    const float p[4] = {-dx, dx, -dy, dy};
    const float q[4] = {*x0 - xmin, xmax - *x0, *y0 - ymin, ymax - *y0};
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0.0f) {
            if (q[i] < 0.0f) return false;
        } else {
            float t = q[i] / p[i];
            if (p[i] < 0.0f) {
                if (t > t1) return false;
                if (t > t0) t0 = t;
            } else {
                if (t < t0) return false;
                if (t < t1) t1 = t;
            }
        }
    }
    float ax = *x0, ay = *y0;
    *x0 = ax + t0 * dx;
    *y0 = ay + t0 * dy;
    *x1 = ax + t1 * dx;
    *y1 = ay + t1 * dy;
    return true;
}

static void thick_line(float x0, float y0, float x1, float y1, int cls, uint16_t col)
{
    if (!clip_seg(&x0, &y0, &x1, &y1)) {
        return;
    }
    int ix0 = (int)lroundf(x0), iy0 = (int)lroundf(y0);
    int ix1 = (int)lroundf(x1), iy1 = (int)lroundf(y1);
    int dx = abs(ix1 - ix0), sx = ix0 < ix1 ? 1 : -1;
    int dy = -abs(iy1 - iy0), sy = iy0 < iy1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        stamp(ix0, iy0, cls, col);
        if (ix0 == ix1 && iy0 == iy1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; ix0 += sx; }
        if (e2 <= dx) { err += dx; iy0 += sy; }
    }
}

/* ---- free-width primitives (cue glyphs, pin, marker ring) ---- */
typedef struct {
    uint8_t n;
    span_row_t row[SPAN_ROWS_MAX];
} brush_t;

static void make_brush(float width, brush_t *b)
{
    float r = width / 2.0f;
    if (r < 0.5f) r = 0.5f;
    int rmax = (int)ceilf(r);
    if (rmax > SPAN_ROWS_MAX / 2 - 1) rmax = SPAN_ROWS_MAX / 2 - 1;
    b->n = 0;
    for (int dy = -rmax; dy <= rmax; dy++) {
        float v = r * r - (float)(dy * dy);
        b->row[b->n].dy = (int8_t)dy;
        b->row[b->n].half = (int8_t)(v > 0 ? (int)floorf(sqrtf(v) + 0.5f) : 0);
        b->n++;
    }
}

static inline void hspan(int y, int x0, int x1, uint16_t col)
{
    if (y < 0 || y >= RENDER_H || x1 < 0 || x0 >= RENDER_W) return;
    if (x0 < 0) x0 = 0;
    if (x1 >= RENDER_W) x1 = RENDER_W - 1;
    uint16_t *row = s_buf + y * RENDER_W;
    for (int x = x0; x <= x1; x++) row[x] = col;
}

static void line_w(float x0, float y0, float x1, float y1, float width, uint16_t col)
{
    if (!clip_seg(&x0, &y0, &x1, &y1)) return;
    brush_t b;
    make_brush(width, &b);
    int ix0 = (int)lroundf(x0), iy0 = (int)lroundf(y0);
    int ix1 = (int)lroundf(x1), iy1 = (int)lroundf(y1);
    int dx = abs(ix1 - ix0), sx = ix0 < ix1 ? 1 : -1;
    int dy = -abs(iy1 - iy0), sy = iy0 < iy1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        for (uint8_t i = 0; i < b.n; i++) {
            hspan(iy0 + b.row[i].dy, ix0 - b.row[i].half, ix0 + b.row[i].half, col);
        }
        if (ix0 == ix1 && iy0 == iy1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; ix0 += sx; }
        if (e2 <= dx) { err += dx; iy0 += sy; }
    }
}

static void fill_circle(float cx, float cy, float r, uint16_t col)
{
    for (int y = (int)floorf(cy - r); y <= (int)ceilf(cy + r); y++) {
        float dy = (float)y + 0.5f - cy;
        float v = r * r - dy * dy;
        if (v < 0) continue;
        float h = sqrtf(v);
        hspan(y, (int)ceilf(cx - h - 0.5f), (int)floorf(cx + h - 0.5f), col);
    }
}

/* Arc, degrees clockwise from 12 o'clock, a0 -> a1. */
static void arc_w(float cx, float cy, float r, float a0, float a1, float width, uint16_t col)
{
    const float step = 6.0f;
    float pa = a0 * (float)M_PI / 180.0f;
    float px = cx + r * sinf(pa), py = cy - r * cosf(pa);
    for (float a = a0 + step;; a += step) {
        if (a > a1) a = a1;
        float ar = a * (float)M_PI / 180.0f;
        float qx = cx + r * sinf(ar), qy = cy - r * cosf(ar);
        line_w(px, py, qx, qy, width, col);
        px = qx;
        py = qy;
        if (a >= a1) break;
    }
}

typedef struct {
    float ch, sh, s;
    float ay;
    double cx, cy;
} xform_t;

static inline void xf(const xform_t *t, float x, float y, float *X, float *Y)
{
    float dx = (float)(x - t->cx), dy = (float)(y - t->cy);
    float rx = dx * t->ch - dy * t->sh;
    float ry = dx * t->sh + dy * t->ch;
    *X = CENTER_X + rx * t->s;
    *Y = t->ay - ry * t->s;
}

static void draw_water(const xform_t *t, const map_polygon_t *pg)
{
    if (pg->n > WATER_MAX_PTS) {
        return;
    }
    float ymin = 1e9f, ymax = -1e9f;
    for (uint16_t i = 0; i < pg->n; i++) {
        xf(t, pg->x[i], pg->y[i], &s_wx[i], &s_wy[i]);
        if (s_wy[i] < ymin) ymin = s_wy[i];
        if (s_wy[i] > ymax) ymax = s_wy[i];
    }
    int y0 = (int)fmaxf(0.0f, floorf(ymin));
    int y1 = (int)fminf((float)(RENDER_H - 1), ceilf(ymax));
    float xs[XSECT_MAX];
    for (int y = y0; y <= y1; y++) {
        int nx = 0;
        float fy = (float)y + 0.5f;
        for (uint16_t i = 0; i < pg->n; i++) {
            uint16_t j = (i + 1) % pg->n;
            float ay = s_wy[i], by = s_wy[j];
            if ((ay <= fy && by > fy) || (by <= fy && ay > fy)) {
                if (nx < XSECT_MAX) {
                    xs[nx++] = s_wx[i] + (fy - ay) * (s_wx[j] - s_wx[i]) / (by - ay);
                }
            }
        }
        /* insertion sort (few crossings) */
        for (int i = 1; i < nx; i++) {
            float v = xs[i];
            int j = i - 1;
            while (j >= 0 && xs[j] > v) { xs[j + 1] = xs[j]; j--; }
            xs[j + 1] = v;
        }
        uint16_t *row = s_buf + y * RENDER_W;
        for (int k = 0; k + 1 < nx; k += 2) {
            int xa = (int)ceilf(xs[k]), xb = (int)floorf(xs[k + 1]);
            if (xa < 0) xa = 0;
            if (xb >= RENDER_W) xb = RENDER_W - 1;
            for (int x = xa; x <= xb; x++) {
                row[x] = COL_WATER;
            }
        }
    }
}

/* ---------------------------------------------------------------- cap ---- */

/* Scale an RGB565 pixel by num/den, per channel. */
static inline uint16_t dim565(uint16_t c, int num, int den)
{
    int r = (c >> 11) & 0x1F;
    int g = (c >> 5) & 0x3F;
    int b = c & 0x1F;
    r = r * num / den;
    g = g * num / den;
    b = b * num / den;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* Darken the cap strip so text and arrows read over bright road lines. Drawn
 * into the canvas (not as an LVGL object) so the arrow can sit on top of it
 * while the map stays faintly visible underneath. */
static void draw_cap(void)
{
    const int full = NAV_CAP_BOTTOM_Y;
    const int y_end = full + NAV_CAP_FADE_ROWS;
    for (int y = 0; y < y_end && y < RENDER_H; y++) {
        int num, den;
        if (y < full) {
            num = 102;   /* 40 % brightness */
            den = 255;
        } else {
            /* Linear fade back to full brightness. */
            const int step = y - full + 1;
            num = 102 + (255 - 102) * step / (NAV_CAP_FADE_ROWS > 0 ? NAV_CAP_FADE_ROWS : 1);
            den = 255;
        }
        uint16_t *row = s_buf + y * RENDER_W;
        for (int x = 0; x < RENDER_W; x++) {
            row[x] = dim565(row[x], num, den);
        }
    }
}

void renderer_draw(const view_t *v)
{
    if (!s_canvas) {
        return;
    }
    s_last_drawn = 0;
    select_band(v->px_per_m);
    xform_t t = {
        .ch = cosf(v->heading_rad), .sh = sinf(v->heading_rad),
        .s = v->px_per_m, .ay = v->anchor_y, .cx = v->cx_m, .cy = v->cy_m,
    };
    memset(s_buf, 0, RENDER_W * RENDER_H * sizeof(uint16_t));

    const map_polygon_t *water = map_store_water();
    for (uint32_t i = 0; i < map_store_water_count(); i++) {
        draw_water(&t, &water[i]);
    }

    /* view circle AABB in world meters (rotation-invariant) + line margin.
     * The user's position sits at anchor_y, not the canvas centre, so the
     * far edge is whichever side reaches furthest. */
    const float farthest = fmaxf(v->anchor_y, (float)RENDER_H - v->anchor_y);
    const float R = (fmaxf((float)CENTER_X, farthest) + CLIP_MARGIN + 4) / v->px_per_m;
    const float vx0 = (float)(v->cx_m - R), vx1 = (float)(v->cx_m + R);
    const float vy0 = (float)(v->cy_m - R), vy1 = (float)(v->cy_m + R);

    const map_polyline_t *roads = map_store_roads();
    for (uint32_t i = 0; i < map_store_road_count(); i++) {
        const map_polyline_t *pl = &roads[i];
        /* Far out, minor classes turn the map into mush: residential streets
         * are ~4.3 m wide there, so parallel ones merge. */
        if ((s_hide_service && pl->cls == 5) || (s_hide_residential && pl->cls == 4)) {
            continue;
        }
        if (pl->max_x < vx0 || pl->min_x > vx1 || pl->max_y < vy0 || pl->min_y > vy1) {
            continue;
        }
        uint16_t col = pl->cls <= 2 ? COL_STREET_MAJ : COL_STREET;
        int cls = pl->cls < 7 ? pl->cls : 4;
        s_last_drawn++;
        float px = 0, py = 0;
        xf(&t, pl->x[0], pl->y[0], &px, &py);
        for (uint16_t j = 1; j < pl->n; j++) {
            float qx, qy;
            xf(&t, pl->x[j], pl->y[j], &qx, &qy);
            thick_line(px, py, qx, qy, cls, col);
            px = qx;
            py = qy;
        }
    }
    lv_obj_invalidate(s_canvas);
}

static void fill_tri(float x0, float y0, float x1, float y1, float x2, float y2, uint16_t col)
{
    float ymin = fminf(y0, fminf(y1, y2)), ymax = fmaxf(y0, fmaxf(y1, y2));
    int ya = (int)fmaxf(0.0f, floorf(ymin)), yb = (int)fminf((float)(RENDER_H - 1), ceilf(ymax));
    const float px[3] = {x0, x1, x2}, py[3] = {y0, y1, y2};
    for (int y = ya; y <= yb; y++) {
        float fy = (float)y + 0.5f;
        float xa = 1e9f, xb = -1e9f;
        for (int i = 0; i < 3; i++) {
            int j = (i + 1) % 3;
            if ((py[i] <= fy && py[j] > fy) || (py[j] <= fy && py[i] > fy)) {
                float x = px[i] + (fy - py[i]) * (px[j] - px[i]) / (py[j] - py[i]);
                if (x < xa) xa = x;
                if (x > xb) xb = x;
            }
        }
        if (xa > xb) continue;
        int a = (int)ceilf(xa), b = (int)floorf(xb);
        if (a < 0) a = 0;
        if (b >= RENDER_W) b = RENDER_W - 1;
        uint16_t *row = s_buf + y * RENDER_W;
        for (int x = a; x <= b; x++) row[x] = col;
    }
}

void renderer_draw_overlay(const view_t *v, const float *route_x, const float *route_y,
                           uint32_t route_n, bool offroute, bool stale, bool dim_phase,
                           uint32_t progress_seg, float progress_t)
{
    if (!s_canvas) {
        return;
    }
    xform_t t = {
        .ch = cosf(v->heading_rad), .sh = sinf(v->heading_rad),
        .s = v->px_per_m, .ay = v->anchor_y, .cx = v->cx_m, .cy = v->cy_m,
    };
    if (route_n >= 2 && route_x && route_y) {
        const bool have_progress = progress_seg < route_n - 1;
        /* Absolutely positioned progress point (segment + t), so the split
         * between driven and upcoming road does not depend on the current
         * packet arriving between route points. */
        float sx = 0.0f, sy = 0.0f;
        if (have_progress) {
            sx = route_x[progress_seg] +
                 (route_x[progress_seg + 1] - route_x[progress_seg]) * progress_t;
            sy = route_y[progress_seg] +
                 (route_y[progress_seg + 1] - route_y[progress_seg]) * progress_t;
        }

        const float farthest = fmaxf(v->anchor_y, (float)RENDER_H - v->anchor_y);
        const float R = (fmaxf((float)CENTER_X, farthest) + CLIP_MARGIN + 8) / v->px_per_m;
        const float vx0 = (float)(v->cx_m - R), vx1 = (float)(v->cx_m + R);
        const float vy0 = (float)(v->cy_m - R), vy1 = (float)(v->cy_m + R);

        for (uint32_t j = 1; j < route_n; j++) {
            float ax = route_x[j - 1], ay = route_y[j - 1];
            float bx = route_x[j], by = route_y[j];
            if (fmaxf(ax, bx) < vx0 || fminf(ax, bx) > vx1 ||
                fmaxf(ay, by) < vy0 || fminf(ay, by) > vy1) {
                continue;
            }

            /* Split this segment at the progress point if it falls inside. */
            const bool splits = have_progress && (j - 1) == progress_seg;
            const float last_x = splits ? sx : bx;
            const float last_y = splits ? sy : by;

            /* Driven part: same width as the bright core, no underlay, dim. */
            if (have_progress && (j - 1) <= progress_seg) {
                float X0, Y0, X1, Y1;
                xf(&t, ax, ay, &X0, &Y0);
                xf(&t, last_x, last_y, &X1, &Y1);
                thick_line(X0, Y0, X1, Y1, 8, COL_ROUTE_DONE);
            }

            /* Upcoming part: underlay + bright. */
            if (!have_progress || j - 1 >= progress_seg) {
                const float ux = splits ? sx : ax;
                const float uy = splits ? sy : ay;
                float X0, Y0, X1, Y1;
                xf(&t, ux, uy, &X0, &Y0);
                xf(&t, bx, by, &X1, &Y1);
                thick_line(X0, Y0, X1, Y1, 7, COL_ROUTE_UNDER);
                thick_line(X0, Y0, X1, Y1, 8, stale ? COL_ROUTE_STALE : COL_ROUTE);
            }
        }
    }
    /* position arrow: drawn at the view anchor (the driver's own position),
     * pointing up (heading-up view). Dart shape ~1.7x the old triangle so it
     * reads at a glance. */
    uint16_t acol = offroute ? COL_ARROW_OFF : COL_ARROW;
    if (stale) {
        acol = dim_phase ? COL_ARROW_STALE_DIM : COL_ARROW_STALE;
    }
    const float py = v->anchor_y;

    /* Destination pin at the end of the route. Once it is under the puck
     * (arriving) it would be hidden, so it becomes a ring around the puck. */
    bool dest_ring = false;
    if (route_n >= 2 && route_x && route_y) {
        float DX, DY;
        xf(&t, route_x[route_n - 1], route_y[route_n - 1], &DX, &DY);
        const float ddx = DX - CENTER_X, ddy = DY - py;
        if (ddx * ddx + ddy * ddy < 32.0f * 32.0f) {
            dest_ring = true;
        } else if (DX > -20 && DX < RENDER_W + 20 && DY > NAV_CAP_BOTTOM_Y && DY < RENDER_H + 20) {
            fill_circle(DX, DY, 13.0f, COL_ARROW);
            fill_circle(DX, DY, 9.0f, COL_PIN);
            fill_circle(DX, DY, 3.5f, COL_ARROW);
        }
    }

    /* Dart, with a dark halo drawn first so the white puck stays readable
     * where it sits on the bright route core. */
    for (int pass = 0; pass < 2; pass++) {
        const float k = pass == 0 ? 1.32f : 1.0f;
        const float oy = pass == 0 ? 1.5f : 0.0f;
        const uint16_t col = pass == 0 ? COL_BG : acol;
        const float ax = CENTER_X, ay = py + oy - 23.0f * k;          /* apex */
        const float rx = CENTER_X + 16.0f * k, ry = py + oy + 15.0f * k; /* right wing */
        const float nx = CENTER_X, ny = py + oy + 7.0f * k;            /* tail notch */
        const float lx = CENTER_X - 16.0f * k, ly = py + oy + 15.0f * k; /* left wing */
        fill_tri(ax, ay, rx, ry, nx, ny, col);
        fill_tri(ax, ay, nx, ny, lx, ly, col);
    }
    if (dest_ring) {
        arc_w(CENTER_X, py, 34.0f, 0.0f, 360.0f, 9.0f, COL_ARROW);
        arc_w(CENTER_X, py, 34.0f, 0.0f, 360.0f, 5.0f, COL_PIN);
    } else if (offroute && !stale) {
        /* Off route: a broken amber ring reads as "searching / rerouting"
         * without needing a per-frame animation. */
        for (int q = 0; q < 4; q++) {
            const float a = q * 90.0f + 15.0f;
            arc_w(CENTER_X, py, 36.0f, a, a + 55.0f, 5.0f, COL_ARROW_OFF);
        }
    }
    lv_obj_invalidate(s_canvas);
}

/* ------------------------------------------------------------- lanes ---- */

/* Wire bits (see companion-app LaneBits). */
#define LN_STRAIGHT     0x0002
#define LN_SLIGHT_LEFT  0x0004
#define LN_LEFT         0x0008
#define LN_SHARP_LEFT   0x0010
#define LN_SLIGHT_RIGHT 0x0020
#define LN_RIGHT        0x0040
#define LN_SHARP_RIGHT  0x0080
#define LN_UTURN        0x0100

#define LANES_SHOWN_MAX 6
#define LANES_ROW_Y 118
#define LANES_CELL_MIN 44
#define LANES_CELL_MAX 52
#define COL_LANE_DIM   RGB565(0x5A, 0x5A, 0x5A)
#define COL_LANE_OTHER RGB565(0x33, 0x33, 0x33)
#define COL_LANE_HI    0xFFFF

static void draw_lane_arrow(float cx, float cy, int bit, uint16_t col)
{
    /* Stem, then a head rotated to the direction. Angles are the same set the
     * turn arrow uses: straight up = 0, left = -90, right = +90. */
    const float stem_len = 9.0f;
    thick_line(cx, cy + stem_len, cx, cy - stem_len * 0.35f, 4, col);

    float deg;
    switch (bit) {
        case LN_STRAIGHT:     deg = 0.0f;    break;
        case LN_SLIGHT_LEFT:  deg = -30.0f;  break;
        case LN_LEFT:         deg = -90.0f;  break;
        case LN_SHARP_LEFT:   deg = -140.0f; break;
        case LN_SLIGHT_RIGHT: deg = 30.0f;   break;
        case LN_RIGHT:        deg = 90.0f;   break;
        case LN_SHARP_RIGHT:  deg = 140.0f;  break;
        case LN_UTURN:        deg = 180.0f;  break;
        default:              deg = 0.0f;    break;
    }
    const float th = deg * (float)M_PI / 180.0f;
    const float c = cosf(th), s = sinf(th);
    const float base[3][2] = {{0.0f, -14.0f}, {-6.0f, -4.0f}, {6.0f, -4.0f}};
    float p[3][2];
    for (int i = 0; i < 3; i++) {
        const float dx = base[i][0], dy = base[i][1];
        p[i][0] = cx + dx * c - dy * s;
        p[i][1] = cy + dx * s + dy * c;
    }
    fill_tri(p[0][0], p[0][1], p[1][0], p[1][1], p[2][0], p[2][1], col);
}

void renderer_draw_lanes(const uint8_t *lanes, uint8_t count)
{
    if (!s_canvas || lanes == NULL || count == 0 || count > LANES_SHOWN_MAX) {
        return;
    }
    /* Google's 2024 Android Auto lane refresh was specifically more spacing:
     * cramped lanes made drivers look too long. */
    int cell = 250 / count;
    if (cell > LANES_CELL_MAX) cell = LANES_CELL_MAX;
    if (cell < LANES_CELL_MIN) cell = LANES_CELL_MIN;
    const int total = cell * count;
    const float x0 = (float)NAV_CX - total / 2.0f + cell / 2.0f;
    const float cy = (float)LANES_ROW_Y;

    for (int i = 0; i < count; i++) {
        const uint16_t ind = (uint16_t)(lanes[i * 4] | (lanes[i * 4 + 1] << 8));
        const uint16_t hi = (uint16_t)(lanes[i * 4 + 2] | (lanes[i * 4 + 3] << 8));
        const float cx = x0 + cell * i;

        bool drew_any = false;
        /* Draw the highlighted direction last so it lands on top. */
        static const uint16_t ORDER[8] = {
            LN_STRAIGHT, LN_SLIGHT_LEFT, LN_LEFT, LN_SHARP_LEFT,
            LN_SLIGHT_RIGHT, LN_RIGHT, LN_SHARP_RIGHT, LN_UTURN,
        };
        for (int pass = 0; pass < 2; pass++) {
            for (int k = 0; k < 8; k++) {
                const uint16_t bit = ORDER[k];
                if ((ind & bit) == 0) {
                    continue;
                }
                const bool is_hi = (hi & bit) != 0;
                if ((pass == 1) != is_hi) {
                    continue;
                }
                const uint16_t col = is_hi ? COL_LANE_HI
                                           : ((hi != 0) ? COL_LANE_DIM : COL_LANE_OTHER);
                draw_lane_arrow(cx, cy, bit, col);
                drew_any = true;
            }
        }
        if (!drew_any) {
            /* Lane with no usable indication: an upright grey arrow. */
            draw_lane_arrow(cx, cy, LN_STRAIGHT, COL_LANE_OTHER);
        }
    }
    lv_obj_invalidate(s_canvas);
}

void renderer_draw_hud(int turn_type)
{
    if (!s_canvas) {
        return;
    }
    draw_cap();
    if (turn_type >= 0 && turn_type <= 7) {
        renderer_draw_turn_arrow(turn_type);
    }
    lv_obj_invalidate(s_canvas);
}

static void arrow_head(float ex, float ey, float dx, float dy, float len, float half,
                       uint16_t col)
{
    const float nx = -dy, ny = dx;
    fill_tri(ex + dx * len, ey + dy * len, ex + nx * half, ey + ny * half,
             ex - nx * half, ey - ny * half, col);
}

/* Maneuver glyph in the NAV_ARROW_BOX at the top of the cap: a stem from the
 * bottom of the box that bends into the turn and ends in a filled head -- the
 * shape every commercial nav banner uses -- instead of a bare arrowhead whose
 * rotation alone had to say "slight" vs "sharp". */
void renderer_draw_turn_arrow(int turn_type)
{
    if (!s_canvas || turn_type < 0 || turn_type > 7) {
        return;
    }
    const float k = NAV_ARROW_BOX / 64.0f;     /* glyph designed on a 64 px box */
    const float bx = (float)NAV_CX;
    const float by = (float)NAV_ARROW_TOP + NAV_ARROW_BOX / 2.0f;
    const float w = 8.0f * k;
    const uint16_t col = COL_ARROW;

    if (turn_type == 7) { /* U-turn: up on the right, over the top, down on the left */
        line_w(bx + 11 * k, by + 26 * k, bx + 11 * k, by - 6 * k, w, col);
        arc_w(bx, by - 6 * k, 11.0f * k, 270.0f, 450.0f, w, col);
        line_w(bx - 11 * k, by - 6 * k, bx - 11 * k, by + 6 * k, w, col);
        arrow_head(bx - 11 * k, by + 6 * k, 0.0f, 1.0f, 15.0f * k, 12.0f * k, col);
    } else {
        /* index = turn_type: straight, slight/normal/sharp left, then right */
        static const float ANG[7] = {0, -40, -90, -135, 40, 90, 135};
        static const float PIVOT_Y[7] = {6, 2, 2, -10, 2, 2, -10};
        const float a = ANG[turn_type] * (float)M_PI / 180.0f;
        const float dx = sinf(a), dy = -cosf(a);
        const float pvx = bx - dx * 8.0f * k, pvy = by + PIVOT_Y[turn_type] * k;
        line_w(pvx, by + 28 * k, pvx, pvy, w, col);
        const float ex = pvx + dx * 15.0f * k, ey = pvy + dy * 15.0f * k;
        line_w(pvx, pvy, ex, ey, w, col);
        arrow_head(ex, ey, dx, dy, 15.0f * k, 12.0f * k, col);
    }
    lv_obj_invalidate(s_canvas);
}

uint32_t renderer_last_drawn(void)
{
    return s_last_drawn;
}
