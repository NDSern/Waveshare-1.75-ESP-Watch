/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>
#include <ctime>

#include "lvgl.h"
#include "map_tiles.h"
#include "storage_service.h"
#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace esp_brookesia::apps {

// NavWatch: heading-up vector map with graphical turn cues, zero text.
// Map and fallback route come from /sdcard/map.bin and /sdcard/route.bin;
// live route + position arrive over BLE (service 0xFEED, FE01 / FE02).
class NavWatch : public systems::phone::App {
public:
    static NavWatch *requestInstance();
    ~NavWatch() override = default;

protected:
    NavWatch();

    bool run() override;
    bool back() override;
    bool close() override;
    bool pause() override;
    bool resume() override;

private:
    struct TurnEvent {
        float d;
        uint8_t type;
    };

    static void renderTimerCb(lv_timer_t *timer);
    static void replayTimerCb(lv_timer_t *timer);
    static void onAwakeShake();
    static void onPressStart(lv_event_t *event);
    static void onPressEnd(lv_event_t *event);
    static void stopHoldTimerCb(lv_timer_t *timer);

    bool loadMap();
    bool loadSdRoute();
    /** Chooses the tile for the route start before any STATE has arrived. */
    const map_tile_t *pickInitialTile();
    bool loadTileWhileLeased(const map_tile_t *tile);
    bool switchTile(const map_tile_t *tile);
    void reapplyLinkRoute();
    void ensureTileFor(double lat, double lon);
    void rememberPosition(bool force);
    bool loadRememberedPosition(int32_t *lat, int32_t *lon);
    void buildReplayEvents();
    void replayStep();
    void renderFrame();
    void updateClock();
    void stop();
    /** Ends the trip locally and tells the phone (long press / hold). */
    void endNavigation();

    static NavWatch *_instance;

    storage_service_lease_t _lease = {};
    bool _map_ok = false;
    lv_obj_t *_root = nullptr;
    lv_timer_t *_render_timer = nullptr;
    lv_timer_t *_replay_timer = nullptr;
    /** Fires STOP_HOLD_MS after the finger lands, and only while it stays down. */
    lv_timer_t *_stop_hold_timer = nullptr;

    uint32_t _route_gen = 0;
    uint32_t _state_gen = 0;
    uint32_t _turn_gen = 0;
    uint32_t _eta_gen = 0;
    uint32_t _lanes_gen = 0;
    bool _sd_route = false;
    /** Last position from the phone, kept in NVS so a launch with no route still
     * opens the map where the last trip ended instead of a black screen. */
    int32_t _last_lat = 0;
    int32_t _last_lon = 0;
    bool _have_pos = false;
    int64_t _pos_saved_us = 0;
    /** Throttle for the once-per-30 s map heartbeat in renderFrame. */
    int64_t _beat_us = 0;
    /** True once the phone reports arrival (turn type 9, 0 m). Cleared by the
     * next moving state or a new route; it is what lets the screen dim after a
     * trip finishes instead of pinning the map on for ever. */
    bool _arrived = false;
    /** True when /maps/index.txt was read; the single /map.bin remains a fallback. */
    bool _tiles_ok = false;
    /** Name of the tile currently loaded, empty when none. */
    char _tile_name[MAP_TILE_NAME_MAX] = {};
    time_t _last_clock_s = 0;

    TurnEvent _events[512] = {};
    int _event_count = 0;
    float _route_total_m = 0.0F;
    int64_t _replay_start_us = 0;
    int64_t _arrive_until_us = 0;
    uint8_t _replay_seq = 0;

    bool _drawn = false;
    double _last_cx = 0.0;
    double _last_cy = 0.0;
    float _last_heading = 0.0F;
    float _last_zoom = 0.0F;
    bool _last_dim = false;
    bool _last_off = false;
    uint32_t _last_route_n = 0;
    uint8_t _last_turn = 0xFF;
    uint16_t _last_dist = 0xFFFF;
    uint8_t _last_lanes = 0;

    int64_t _frame_report_us = 0;
    int64_t _worst_frame_us = 0;
};

}  // namespace esp_brookesia::apps
