/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

#include "navwatch_link.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "navwatch_link";

#define ROUTE_BUF_CAP (64 * 1024)
#define ROUTE_MAX_PTS 8192

static SemaphoreHandle_t s_route_lock;
static uint8_t *s_upload;   /* reassembly of the upload in progress */
static uint32_t s_acc_len;
static uint8_t *s_route;    /* last accepted route (raw WRT1 bytes) */
static uint32_t s_route_len;
static uint32_t s_route_gen;

static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_state[NAVWATCH_STATE_LEN];
static int64_t s_state_t;
static uint32_t s_state_gen;

static portMUX_TYPE s_turn_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_turn[NAVWATCH_TURN_NAME_MAX + 1];
static uint32_t s_turn_gen;

static portMUX_TYPE s_eta_mux = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_eta_epoch;
static uint32_t s_eta_gen;

static portMUX_TYPE s_lanes_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_lanes[NAVWATCH_LANES_MAX * 4];
static uint8_t s_lanes_count;
static uint32_t s_lanes_gen;

/* Watch-side "stop navigation" gesture. Set on the LVGL task from the long
 * press, consumed by the BLE poll so the phone hears about it. A flag rather
 * than a direct notify because the UI must never call GATT functions. */
static portMUX_TYPE s_stop_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_stop_requested;

bool navwatch_link_init(void)
{
    if (s_route_lock != NULL) {
        return true;
    }
    s_upload = heap_caps_malloc(ROUTE_BUF_CAP, MALLOC_CAP_SPIRAM);
    s_route = heap_caps_malloc(ROUTE_BUF_CAP, MALLOC_CAP_SPIRAM);
    s_route_lock = xSemaphoreCreateMutex();
    if (s_upload == NULL || s_route == NULL || s_route_lock == NULL) {
        ESP_LOGE(TAG, "buffer alloc failed; route upload disabled");
        heap_caps_free(s_upload);
        heap_caps_free(s_route);
        if (s_route_lock != NULL) {
            vSemaphoreDelete(s_route_lock);
        }
        s_upload = s_route = NULL;
        s_route_lock = NULL;
        return false;
    }
    return true;
}

void navwatch_link_reset_upload(void)
{
    if (s_route_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_route_lock, portMAX_DELAY);
    s_acc_len = 0;
    xSemaphoreGive(s_route_lock);
}

static int route_chunk_locked(const uint8_t *data, size_t len)
{
    /* A chunk starting with the magic begins a new upload (also covers a
     * reassembled prepare-write arriving as one full value). */
    if (len >= 4 && memcmp(data, "WRT1", 4) == 0) {
        s_acc_len = 0;
    }
    if (s_acc_len + len > ROUTE_BUF_CAP) {
        ESP_LOGW(TAG, "route upload too big (>64 KB)");
        s_acc_len = 0;
        return NAVWATCH_ROUTE_TOO_BIG;
    }
    memcpy(s_upload + s_acc_len, data, len);
    s_acc_len += len;

    if (s_acc_len < 8) {
        return NAVWATCH_ROUTE_PENDING;
    }
    if (memcmp(s_upload, "WRT1", 4) != 0) {
        ESP_LOGW(TAG, "route upload bad magic");
        s_acc_len = 0;
        return NAVWATCH_ROUTE_MALFORMED;
    }
    uint32_t n;
    memcpy(&n, s_upload + 4, 4);
    if (n < 2 || n > ROUTE_MAX_PTS) {
        ESP_LOGW(TAG, "route upload bad count %lu", (unsigned long)n);
        s_acc_len = 0;
        return NAVWATCH_ROUTE_MALFORMED;
    }
    const uint32_t expect = 8 + n * 8;
    if (s_acc_len < expect) {
        return NAVWATCH_ROUTE_PENDING;
    }
    if (s_acc_len > expect) {
        ESP_LOGW(TAG, "route upload length mismatch");
        s_acc_len = 0;
        return NAVWATCH_ROUTE_MALFORMED;
    }
    memcpy(s_route, s_upload, s_acc_len);
    s_route_len = s_acc_len;
    s_acc_len = 0;
    ++s_route_gen;
    /* A new route means a new manoeuvre list and a new arrival estimate: drop
     * the stale street name and ETA. */
    portENTER_CRITICAL(&s_turn_mux);
    s_turn[0] = '\0';
    ++s_turn_gen;
    portEXIT_CRITICAL(&s_turn_mux);
    portENTER_CRITICAL(&s_eta_mux);
    s_eta_epoch = 0;
    ++s_eta_gen;
    portEXIT_CRITICAL(&s_eta_mux);
    portENTER_CRITICAL(&s_lanes_mux);
    s_lanes_count = 0;
    ++s_lanes_gen;
    portEXIT_CRITICAL(&s_lanes_mux);
    ESP_LOGI(TAG, "route accepted: %lu points", (unsigned long)n);
    return NAVWATCH_ROUTE_OK;
}

int navwatch_link_route_chunk(const uint8_t *data, size_t len)
{
    if (s_route_lock == NULL || data == NULL || len == 0) {
        return NAVWATCH_ROUTE_MALFORMED;
    }
    xSemaphoreTake(s_route_lock, portMAX_DELAY);
    const int result = route_chunk_locked(data, len);
    xSemaphoreGive(s_route_lock);
    return result;
}

int navwatch_link_route_read(size_t offset, uint8_t *out, size_t cap)
{
    if (s_route_lock == NULL) {
        return offset == 0 ? 0 : -1;
    }
    xSemaphoreTake(s_route_lock, portMAX_DELAY);
    int result = -1;
    if (offset <= s_route_len) {
        size_t n = s_route_len - offset;
        if (n > cap) {
            n = cap;
        }
        memcpy(out, s_route + offset, n);
        result = (int)n;
    }
    xSemaphoreGive(s_route_lock);
    return result;
}

size_t navwatch_link_route_len(void)
{
    return s_route_len;
}

bool navwatch_link_push_state(const uint8_t *data, size_t len, int64_t now_us)
{
    if (data == NULL || len != NAVWATCH_STATE_LEN) {
        return false;
    }
    portENTER_CRITICAL(&s_state_mux);
    memcpy(s_state, data, NAVWATCH_STATE_LEN);
    s_state_t = now_us;
    ++s_state_gen;
    portEXIT_CRITICAL(&s_state_mux);
    return true;
}

bool navwatch_link_push_turn(const uint8_t *data, size_t len)
{
    if (data == NULL || len < 2) {
        return false;
    }
    uint8_t n = data[1];
    if (n > NAVWATCH_TURN_NAME_MAX || len < (size_t)(2 + n)) {
        return false;
    }
    portENTER_CRITICAL(&s_turn_mux);
    memcpy(s_turn, data + 2, n);
    s_turn[n] = '\0';
    ++s_turn_gen;
    portEXIT_CRITICAL(&s_turn_mux);
    return true;
}

bool navwatch_link_push_eta(const uint8_t *data, size_t len)
{
    if (data == NULL || len != NAVWATCH_ETA_LEN) {
        return false;
    }
    int64_t epoch;
    memcpy(&epoch, data, sizeof(epoch));
    portENTER_CRITICAL(&s_eta_mux);
    s_eta_epoch = epoch;
    ++s_eta_gen;
    portEXIT_CRITICAL(&s_eta_mux);
    return true;
}

bool navwatch_link_push_lanes(const uint8_t *data, size_t len)
{
    if (data == NULL || len < 2) {
        return false;
    }
    const uint8_t count = data[1];
    if (count > NAVWATCH_LANES_MAX || len < (size_t)(2 + count * 4)) {
        return false;
    }
    portENTER_CRITICAL(&s_lanes_mux);
    memcpy(s_lanes, data + 2, (size_t)count * 4);
    s_lanes_count = count;
    ++s_lanes_gen;
    portEXIT_CRITICAL(&s_lanes_mux);
    return true;
}

bool navwatch_link_take_route(uint32_t *seen_gen, void (*fn)(const int32_t *pts, uint32_t n))
{
    if (s_route_lock == NULL || seen_gen == NULL || fn == NULL) {
        return false;
    }
    xSemaphoreTake(s_route_lock, portMAX_DELAY);
    bool taken = false;
    if (s_route_gen != *seen_gen && s_route_len >= 8) {
        uint32_t n;
        memcpy(&n, s_route + 4, 4);
        fn((const int32_t *)(s_route + 8), n);
        *seen_gen = s_route_gen;
        taken = true;
    }
    xSemaphoreGive(s_route_lock);
    return taken;
}

bool navwatch_link_take_state(uint32_t *seen_gen, uint8_t out[NAVWATCH_STATE_LEN], int64_t *t_us)
{
    bool taken = false;
    portENTER_CRITICAL(&s_state_mux);
    if (s_state_gen != *seen_gen) {
        memcpy(out, s_state, NAVWATCH_STATE_LEN);
        *t_us = s_state_t;
        *seen_gen = s_state_gen;
        taken = true;
    }
    portEXIT_CRITICAL(&s_state_mux);
    return taken;
}

bool navwatch_link_take_turn(uint32_t *seen_gen, char out[NAVWATCH_TURN_NAME_MAX + 1])
{
    bool taken = false;
    portENTER_CRITICAL(&s_turn_mux);
    if (s_turn_gen != *seen_gen) {
        memcpy(out, s_turn, NAVWATCH_TURN_NAME_MAX + 1);
        *seen_gen = s_turn_gen;
        taken = true;
    }
    portEXIT_CRITICAL(&s_turn_mux);
    return taken;
}

bool navwatch_link_take_eta(uint32_t *seen_gen, int64_t *arrival_epoch)
{
    if (arrival_epoch == NULL) {
        return false;
    }
    bool taken = false;
    portENTER_CRITICAL(&s_eta_mux);
    if (s_eta_gen != *seen_gen) {
        *arrival_epoch = s_eta_epoch;
        *seen_gen = s_eta_gen;
        taken = true;
    }
    portEXIT_CRITICAL(&s_eta_mux);
    return taken;
}

bool navwatch_link_take_lanes(uint32_t *seen_gen, uint8_t *out, uint8_t *count)
{
    if (out == NULL || count == NULL) {
        return false;
    }
    bool taken = false;
    portENTER_CRITICAL(&s_lanes_mux);
    if (s_lanes_gen != *seen_gen) {
        memcpy(out, s_lanes, sizeof(s_lanes));
        *count = s_lanes_count;
        *seen_gen = s_lanes_gen;
        taken = true;
    }
    portEXIT_CRITICAL(&s_lanes_mux);
    return taken;
}

bool navwatch_link_has_streamed(void)
{
    return s_state_gen != 0;
}

void navwatch_link_request_stop(void)
{
    portENTER_CRITICAL(&s_stop_mux);
    s_stop_requested = true;
    portEXIT_CRITICAL(&s_stop_mux);
}

bool navwatch_link_take_stop(void)
{
    bool requested = false;
    portENTER_CRITICAL(&s_stop_mux);
    requested = s_stop_requested;
    s_stop_requested = false;
    portEXIT_CRITICAL(&s_stop_mux);
    return requested;
}
