/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Procedural launcher icon for the watch face.
 *
 * Same approach as Recorder/RecorderIcon.cpp: the pixels are computed at compile
 * time from shapes, so there is no binary asset to keep in sync and no external
 * image tool in the build. Everything below is constexpr and lands in .rodata.
 */

#include <array>
#include <cstddef>
#include <cstdint>

#include "lvgl.h"

namespace {

constexpr int ICON_SIZE = 112;
constexpr size_t ICON_BYTES = ICON_SIZE * ICON_SIZE * 4;

/* Rounded-square tile, matching the other launcher icons. */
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

constexpr bool insideCircle(int x, int y, int center_x, int center_y, int radius)
{
    const int delta_x = x - center_x;
    const int delta_y = y - center_y;
    return delta_x * delta_x + delta_y * delta_y <= radius * radius;
}

/* An annulus: outside the inner radius, inside the outer one. */
constexpr bool insideRing(int x, int y, int center_x, int center_y,
                          int outer_radius, int thickness)
{
    const int delta_x = x - center_x;
    const int delta_y = y - center_y;
    const int distance_squared = delta_x * delta_x + delta_y * delta_y;
    const int inner = outer_radius - thickness;
    return distance_squared <= outer_radius * outer_radius &&
           distance_squared >= inner * inner;
}

/* Axis-aligned bar, used for the hour and minute hands. Not rotated: at 112 px
 * a diagonal hand would need anti-aliasing to stay clean, and a crisp pair of
 * hands at 10:10 reads as a clock just as well. */
constexpr bool insideBar(int x, int y, int left, int top, int right, int bottom,
                         int radius)
{
    return insideRoundedRectangle(x, y, left, top, right, bottom, radius);
}

constexpr std::array<uint8_t, ICON_BYTES> makeClockIcon()
{
    /* Dial centre. The tile is inset 2 px, so its own centre is 55.5; 56 keeps
     * the ring symmetric. */
    constexpr int CX = 56;
    constexpr int CY = 56;
    constexpr int DIAL_OUTER = 33;
    constexpr int DIAL_THICKNESS = 4;

    std::array<uint8_t, ICON_BYTES> pixels{};

    for (int y = 0; y < ICON_SIZE; ++y) {
        for (int x = 0; x < ICON_SIZE; ++x) {
            uint8_t red = 0;
            uint8_t green = 0;
            uint8_t blue = 0;
            uint8_t alpha = 0;

            if (insideRoundedRectangle(x, y, 2, 2, 109, 109, 27)) {
                /* Teal gradient toward the face accent (0x27C1A8), darker in the
                 * top-left so the white dial has contrast behind it. */
                red = static_cast<uint8_t>(18 + (x * 30) / (ICON_SIZE - 1));
                green = static_cast<uint8_t>(96 + (y * 62) / (ICON_SIZE - 1));
                blue = static_cast<uint8_t>(104 + ((x + y) * 46) / (2 * (ICON_SIZE - 1)));
                alpha = 255;

                /* Soft radial lift behind the dial, so the ring is not fighting
                 * the gradient right where the hands are. */
                const int glow_x = x - CX;
                const int glow_y = y - CY;
                const int glow_distance = glow_x * glow_x + glow_y * glow_y;
                if (glow_distance <= 46 * 46) {
                    const int glow = (46 * 46 - glow_distance) * 20 / (46 * 46);
                    red = static_cast<uint8_t>(red + ((255 - red) * glow) / 100);
                    green = static_cast<uint8_t>(green + ((255 - green) * glow) / 100);
                    blue = static_cast<uint8_t>(blue + ((255 - blue) * glow) / 100);
                }
            }

            /* Dial ring. */
            if (insideRing(x, y, CX, CY, DIAL_OUTER, DIAL_THICKNESS)) {
                red = 250;
                green = 252;
                blue = 255;
                alpha = 255;
            }

            /* Four hour ticks at 12/3/6/9, sitting just inside the ring. */
            const bool tick_north = insideBar(x, y, CX - 1, CY - 26, CX + 1, CY - 20, 1);
            const bool tick_south = insideBar(x, y, CX - 1, CY + 20, CX + 1, CY + 26, 1);
            const bool tick_west = insideBar(x, y, CX - 26, CY - 1, CX - 20, CY + 1, 1);
            const bool tick_east = insideBar(x, y, CX + 20, CY - 1, CX + 26, CY + 1, 1);
            if (tick_north || tick_south || tick_west || tick_east) {
                red = 214;
                green = 236;
                blue = 235;
                alpha = 255;
            }

            /* Hands at roughly 10:10: hour hand up-left, minute hand up-right.
             * Drawn as small stepped bars so they stay crisp without AA. */
            const bool hour_hand =
                insideBar(x, y, CX - 15, CY - 3, CX - 2, CY + 1, 2) ||
                insideBar(x, y, CX - 18, CY - 7, CX - 13, CY + 1, 2);
            const bool minute_hand =
                insideBar(x, y, CX + 1, CY - 3, CX + 15, CY + 1, 2) ||
                insideBar(x, y, CX + 13, CY - 16, CX + 17, CY - 1, 2);
            if (hour_hand || minute_hand) {
                red = 255;
                green = 255;
                blue = 255;
                alpha = 255;
            }

            /* Centre cap. */
            if (insideCircle(x, y, CX, CY, 5)) {
                red = 255;
                green = 255;
                blue = 255;
                alpha = 255;
            }
            if (insideCircle(x, y, CX, CY, 2)) {
                red = 30;
                green = 150;
                blue = 135;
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

alignas(4) constexpr auto CLOCK_ICON_PIXELS = makeClockIcon();

} // namespace

extern const lv_image_dsc_t img_app_clock = {
    .header = {
        .magic = LV_IMAGE_HEADER_MAGIC,
        .cf = LV_COLOR_FORMAT_ARGB8888,
        .flags = 0,
        .w = ICON_SIZE,
        .h = ICON_SIZE,
        .stride = ICON_SIZE * 4,
        .reserved_2 = 0,
    },
    .data_size = CLOCK_ICON_PIXELS.size(),
    .data = CLOCK_ICON_PIXELS.data(),
    .reserved = nullptr,
    .reserved_2 = nullptr,
};
