/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

/* NavWatch BLE link buffers.
 *
 * The BLE host task feeds route chunks and state packets in; the NavWatch app
 * (LVGL task) takes them out.  Kept free of LVGL so the BLE component can
 * depend on it without pulling in the UI.
 *
 * ROUTE upload: "WRT1" + uint32 count + count * (int32 lat, int32 lon) µdeg.
 * STATE packet: 17-byte packed nav_state_t (see NavWatch nav_model.h).
 * TURN packet: [gen u8][len u8][name UTF-8, <= NAVWATCH_TURN_NAME_MAX bytes].
 * ETA packet: 8-byte int64 LE UTC arrival epoch seconds; 0 = no ETA.
 * LANES packet: [gen u8][count u8][count x (u16 indications, u16 highlight)].
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAVWATCH_STATE_LEN 17
#define NAVWATCH_TURN_NAME_MAX 64
#define NAVWATCH_TURN_LEN (2 + NAVWATCH_TURN_NAME_MAX)
#define NAVWATCH_ETA_LEN 8
#define NAVWATCH_LANES_MAX 8
#define NAVWATCH_LANES_LEN (2 + NAVWATCH_LANES_MAX * 4)

/* Route chunk results; >= 0 values are notified to the central. */
#define NAVWATCH_ROUTE_PENDING   (-1)
#define NAVWATCH_ROUTE_OK        0
#define NAVWATCH_ROUTE_MALFORMED 1
#define NAVWATCH_ROUTE_TOO_BIG   2

/* Allocates the PSRAM buffers. Safe to call repeatedly. */
bool navwatch_link_init(void);

/* ---- producer side (BLE host task) ---- */
int navwatch_link_route_chunk(const uint8_t *data, size_t len);
/* Copies up to cap bytes of the last accepted route from offset; returns count,
 * or -1 when offset is past the end. */
int navwatch_link_route_read(size_t offset, uint8_t *out, size_t cap);
size_t navwatch_link_route_len(void);
void navwatch_link_reset_upload(void);
bool navwatch_link_push_state(const uint8_t *data, size_t len, int64_t now_us);

/* ---- next-turn street name ---- */
/* data: [gen u8][len u8][name...]. Empty len clears the name. */
bool navwatch_link_push_turn(const uint8_t *data, size_t len);

/* 8-byte int64 LE UTC arrival epoch. 0 clears it. */
bool navwatch_link_push_eta(const uint8_t *data, size_t len);

/* LANES packet. count = 0 clears the strip. */
bool navwatch_link_push_lanes(const uint8_t *data, size_t len);

/* ---- consumer side (LVGL task) ---- */
/* Calls fn(points, count) under the route lock if a route newer than
 * *seen_gen was accepted; updates *seen_gen. */
bool navwatch_link_take_route(uint32_t *seen_gen, void (*fn)(const int32_t *pts, uint32_t n));
/* Copies the newest state if newer than *seen_gen. */
bool navwatch_link_take_state(uint32_t *seen_gen, uint8_t out[NAVWATCH_STATE_LEN], int64_t *t_us);
/* Copies the newest turn name (NUL-terminated) if newer than *seen_gen.
 * Returns false when nothing new. */
bool navwatch_link_take_turn(uint32_t *seen_gen, char out[NAVWATCH_TURN_NAME_MAX + 1]);
/* Copies the newest arrival epoch if newer than *seen_gen. */
bool navwatch_link_take_eta(uint32_t *seen_gen, int64_t *arrival_epoch);
/* Copies the newest lanes into out (raw count*4 bytes) and *count; *count is 0
 * when the strip was cleared. */
bool navwatch_link_take_lanes(uint32_t *seen_gen, uint8_t *out, uint8_t *count);
/* True once any state arrived over BLE (canned replay stands down). */
bool navwatch_link_has_streamed(void);

/* ---- watch-side stop gesture ---- */
/* Called from the LVGL task when the user long-presses to end navigation. The
 * BLE poll forwards it to the phone as NAV_CONTROL (0xFE0E). */
void navwatch_link_request_stop(void);
/* Consumes a pending stop request. BLE host task only. */
bool navwatch_link_take_stop(void);

#ifdef __cplusplus
}
#endif
