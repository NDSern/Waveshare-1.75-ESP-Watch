/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Procedural launcher icon for the Timer app.
 *
 * A stopwatch reads at 112 px where a clock face would be mistaken for the
 * Clock app: the crown, the tilted dial and the sweep hand are the parts that
 * make it distinct, so they are drawn explicitly instead of reusing the clock
 * artwork. Everything is generated at compile time, following the ClockIcon and
 * RecorderIcon pattern, so no image asset or decoder is pulled in.
 */

#include <array>
#include <cstddef>
#include <cstdint>

#include "lvgl.h"

namespace {

constexpr int ICON_SIZE = 112;
constexpr size_t ICON_BYTES = ICON_SIZE * ICON_SIZE * 4;

constexpr bool insideRoundedRectangle(
    int x,
    int y,
    int left,
    int top,
    int right,
    int bottom,
    int radius
)
{
    if (x < left || x > right || y < top || y > bottom) {
        return false;
    }
    const int center_x =
        x < left + radius ? left + radius : (x > right - radius ? right - radius : x);
    const int center_y =
        y < top + radius ? top + radius : (y > bottom - radius ? bottom - radius : y);
    const int delta_x = x - center_x;
    const int delta_y = y - center_y;
    return delta_x * delta_x + delta_y * delta_y <= radius * radius;
}

constexpr bool insideRing(int x, int y, int center_x, int center_y, int outer_radius, int thickness)
{
    const int delta_x = x - center_x;
    const int delta_y = y - center_y;
    const int distance_squared = delta_x * delta_x + delta_y * delta_y;
    const int inner = outer_radius - thickness;
    return distance_squared <= outer_radius * outer_radius &&
           distance_squared >= inner * inner;
}

/* A line segment from (x0,y0) to (x1,y1) with a half-width, used for the
 * pointer. Integer distance test: no anti-aliasing needed at this size. */
constexpr bool insideSegment(
    int x, int y, int x0, int y0, int x1, int y1, int half_width
)
{
    const int dx = x1 - x0;
    const int dy = y1 - y0;
    const int length_squared = dx * dx + dy * dy;
    if (length_squared == 0) {
        return false;
    }
    int t = ((x - x0) * dx + (y - y0) * dy) * 100 / length_squared;
    if (t < 0) {
        t = 0;
    } else if (t > 100) {
        t = 100;
    }
    const int closest_x = x0 + dx * t / 100;
    const int closest_y = y0 + dy * t / 100;
    const int delta_x = x - closest_x;
    const int delta_y = y - closest_y;
    return delta_x * delta_x + delta_y * delta_y <= half_width * half_width;
}

constexpr std::array<uint8_t, ICON_BYTES> makeTimerIcon()
{
    /* Dial centre and radius. The dial sits slightly low in the tile so the
     * crown at the top has room. */
    constexpr int CX = 56;
    constexpr int CY = 62;
    constexpr int DIAL_OUTER = 31;
    constexpr int DIAL_THICKNESS = 4;

    std::array<uint8_t, ICON_BYTES> pixels{};

    for (int y = 0; y < ICON_SIZE; ++y) {
        for (int x = 0; x < ICON_SIZE; ++x) {
            uint8_t red = 0;
            uint8_t green = 0;
            uint8_t blue = 0;
            uint8_t alpha = 0;

            if (insideRoundedRectangle(x, y, 2, 2, 109, 109, 27)) {
                /* Warm amber gradient, distinct from the teal Clock tile and
                 * the pink Recorder tile at a glance. */
                red = static_cast<uint8_t>(108 + (x * 60) / (ICON_SIZE - 1));
                green = static_cast<uint8_t>(62 + (y * 48) / (ICON_SIZE - 1));
                blue = static_cast<uint8_t>(18 + ((x + y) * 22) / (2 * (ICON_SIZE - 1)));
                alpha = 255;

                /* Soft lift behind the dial so the white ring separates. */
                const int glow_x = x - CX;
                const int glow_y = y - CY;
                const int glow_distance = glow_x * glow_x + glow_y * glow_y;
                if (glow_distance <= 42 * 42) {
                    const int glow = (42 * 42 - glow_distance) * 18 / (42 * 42);
                    red = static_cast<uint8_t>(red + ((250 - red) * glow) / 100);
                    green = static_cast<uint8_t>(green + ((246 - green) * glow) / 100);
                    blue = static_cast<uint8_t>(blue + ((232 - blue) * glow) / 100);
                }
            }

            /* Crown: a stem plus a wider crown block, offset right of centre the
             * way a stopwatch button sits. */
            if (insideRoundedRectangle(x, y, 53, 8, 59, 24, 2) ||
                    insideRoundedRectangle(x, y, 46, 4, 66, 13, 4)) {
                red = 250;
                green = 244;
                blue = 230;
                alpha = 255;
            }

            if (insideRing(x, y, CX, CY, DIAL_OUTER, DIAL_THICKNESS)) {
                red = 252;
                green = 248;
                blue = 240;
                alpha = 255;
            }

            /* Hour ticks at 12/3/6/9, just inside the ring. */
            const bool tick_north = insideRoundedRectangle(x, y, CX - 1, CY - 25, CX + 1, CY - 19, 1);
            const bool tick_south = insideRoundedRectangle(x, y, CX - 1, CY + 19, CX + 1, CY + 25, 1);
            const bool tick_west = insideRoundedRectangle(x, y, CX - 25, CY - 1, CX - 19, CY + 1, 1);
            const bool tick_east = insideRoundedRectangle(x, y, CX + 19, CY - 1, CX + 25, CY + 1, 1);
            if (tick_north || tick_south || tick_west || tick_east) {
                red = 250;
                green = 236;
                blue = 206;
                alpha = 255;
            }

            /* Sweep hand: long, pointing up-right, with a short tail. Reads as a
             * timer rather than a clock reading an exact time. */
            if (insideSegment(x, y, CX, CY, CX + 14, CY - 18, 2) ||
                    insideSegment(x, y, CX, CY, CX - 5, CY + 6, 2)) {
                red = 255;
                green = 92;
                blue = 56;
                alpha = 255;
            }

            if (insideRing(x, y, CX, CY, 4, 4)) {
                red = 255;
                green = 255;
                blue = 255;
                alpha = 255;
            }

            const size_t offset = static_cast<size_t>(y * ICON_SIZE + x) * 4;
            pixels[offset + 0] = blue;
            pixels[offset + 1] = green;
            pixels[offset + 2] = red;
            pixels[offset + 3] = alpha;
        }
    }

    return pixels;
}

alignas(4) constexpr auto TIMER_ICON_PIXELS = makeTimerIcon();

} // namespace

extern const lv_image_dsc_t img_app_timer = {
    .header = {
        .magic = LV_IMAGE_HEADER_MAGIC,
        .cf = LV_COLOR_FORMAT_ARGB8888,
        .flags = 0,
        .w = ICON_SIZE,
        .h = ICON_SIZE,
        .stride = ICON_SIZE * 4,
        .reserved_2 = 0,
    },
    .data_size = TIMER_ICON_PIXELS.size(),
    .data = TIMER_ICON_PIXELS.data(),
    .reserved = nullptr,
    .reserved_2 = nullptr,
};
