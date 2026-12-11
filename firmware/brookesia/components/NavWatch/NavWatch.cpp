/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

#include "NavWatch.hpp"

#include <cmath>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>

#include "esp_brookesia.hpp"
#include "esp_heap_caps.h"
#include "esp_lib_utils.h"
#include "esp_timer.h"
#include "nvs.h"
#include "app_router.h"
#include "navwatch_link.h"
#include "screen_wake.hpp"
#include "time_service.hpp"

extern "C" {
#include "map_store.h"
#include "map_tiles.h"
#include "nav_model.h"
#include "renderer.h"
#include "ui.h"
}

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:NavWatch"

LV_IMG_DECLARE(img_app_navwatch);

namespace esp_brookesia::apps {

namespace {

constexpr char APP_NAME[] = "NavWatch";
constexpr char MAP_PATH[] = STORAGE_SERVICE_MOUNT_POINT "/map.bin";
constexpr char ROUTE_PATH[] = STORAGE_SERVICE_MOUNT_POINT "/route.bin";
/* Tiled maps: <dir>/index.txt lists every tile and its bbox.
 * /map.bin stays as a fallback for a card with no tiles folder. */
constexpr char TILES_DIR[] = STORAGE_SERVICE_MOUNT_POINT "/maps";
constexpr uint32_t RENDER_PERIOD_MS = 33;
/* While the panel is dark nothing is painted, so the frame timer only needs to
 * keep draining STATE/turn/lanes and to stay inside the 30 s freshness window.
 * At 33 ms it woke the chip 30 times a second for no visible work -- nearly
 * double the clock face's wake rate, and the map can sit open all day. */
constexpr uint32_t RENDER_PERIOD_DARK_MS = 500;
/* Full-screen map at full brightness is the most expensive thing this watch
 * does. 70% is still comfortably readable and takes a real bite out of it. */
constexpr int NAV_BRIGHTNESS_CAP = 70;
constexpr uint32_t REPLAY_PERIOD_MS = 1000;
/** Deliberate hold on the map before navigation ends; a brush must not stop it. */
constexpr uint32_t STOP_HOLD_MS = 3000;
constexpr float REPLAY_SPEED_MS = 25.0F / 3.6F;
constexpr float LOOKAHEAD_M = 300.0F;
constexpr int64_t ARRIVE_HOLD_US = 3000000;
constexpr float PI_F = 3.14159265F;
/* Position memory: a launch with no route still has to show a map. Written at
 * most every five minutes and on app exit, so flash wear stays irrelevant. */
constexpr char POS_NS[] = "navwatch";
constexpr int64_t POS_SAVE_US = 300LL * 1000 * 1000;
/* Where the map opens when there is no route and no remembered trip. Buổi /
 * Thuỵ Khuê in Tây Hồ, Hanoi: the densest 400 m of streets in the district
 * (317 road vertices), so the first frame is visibly a map. The district centre
 * is on the lake shore and rendered almost black at the preview zoom. */
constexpr double HOME_LAT = 21.0470;
constexpr double HOME_LON = 105.8090;

int classify_turn(float deg)
{
    const float mag = std::fabs(deg);
    if (mag < 25.0F) {
        return 0;
    }
    if (mag > 160.0F) {
        return 7;
    }
    if (mag > 120.0F) {
        return deg > 0 ? 6 : 3;
    }
    if (mag > 55.0F) {
        return deg > 0 ? 5 : 2;
    }
    return deg > 0 ? 4 : 1;
}

void meters_to_microdeg(float mx, float my, int32_t *lat, int32_t *lon)
{
    const double lat0 = map_store_origin_lat();
    const double lon0 = map_store_origin_lon();
    *lat = static_cast<int32_t>(std::lround((lat0 + my / 110540.0) * 1e6));
    *lon = static_cast<int32_t>(
        std::lround((lon0 + mx / (111320.0 * std::cos(lat0 * M_PI / 180.0))) * 1e6)
    );
}

uint16_t heading_cdeg(float dx, float dy)
{
    float hdg = std::atan2(dx, dy) * 180.0F / PI_F;
    if (hdg < 0) {
        hdg += 360.0F;
    }
    return static_cast<uint16_t>(std::lround(hdg * 100.0F) % 36000);
}

void apply_link_route(const int32_t *pts, uint32_t n)
{
    nav_model_set_route(pts, n);
}

}  // namespace

NavWatch *NavWatch::_instance = nullptr;

NavWatch *NavWatch::requestInstance()
{
    if (_instance == nullptr) {
        _instance = new NavWatch();
    }
    return _instance;
}

NavWatch::NavWatch()
    : App(APP_NAME, &img_app_navwatch, true, false, false)
{
}

bool NavWatch::loadMap()
{
    if (_map_ok) {
        return true;
    }
    if (storage_service_acquire(&_lease) != ESP_OK) {
        ESP_UTILS_LOGW("SD card unavailable; NavWatch needs map.bin");
        return false;
    }
    // Tiles are preferred: one small file per area, swapped as the user moves.
    // A card with only /map.bin still works, so nothing has to be migrated.
    _tiles_ok = map_tiles_init(TILES_DIR);
    if (_tiles_ok) {
        const map_tile_t *tile = pickInitialTile();
        if (tile != nullptr && loadTileWhileLeased(tile)) {
            _map_ok = true;
        } else {
            ESP_UTILS_LOGW("Initial tile load failed; trying the single map");
            _map_ok = map_store_load(MAP_PATH);
        }
    } else {
        _map_ok = map_store_load(MAP_PATH);
    }
    if (_map_ok) {
        nav_model_init();
        _sd_route = loadSdRoute();
    }
    storage_service_release(&_lease);
    return _map_ok;
}

/* Before any state arrives the only position hint is the route start, which is
 * where the tile should come from. */
/* Upper bound for the first-launch tile. Keeps the parsed map within the PSRAM
 * the app actually has free; see map_tiles_default(). */
constexpr uint32_t DEFAULT_TILE_MAX_ROADS = 20000;

const map_tile_t *NavWatch::pickInitialTile()
{
    if (!_tiles_ok) {
        return nullptr;
    }
    uint8_t hdr[16];
    if (navwatch_link_route_read(0, hdr, sizeof(hdr)) == static_cast<int>(sizeof(hdr)) &&
        memcmp(hdr, "WRT1", 4) == 0) {
        int32_t lat = 0;
        int32_t lon = 0;
        memcpy(&lat, hdr + 8, sizeof(lat));
        memcpy(&lon, hdr + 12, sizeof(lon));
        const map_tile_t *tile = map_tiles_pick(lat / 1e6, lon / 1e6);
        if (tile != nullptr) {
            return tile;
        }
    }
    /* No route: open where the last trip ended. Returning nullptr here used to
     * leave the app with no tile at all -- it fell back to a single /map.bin,
     * which a tiles-only card does not have, so NavWatch launched to a black
     * screen. The map is the point of the app even before guidance starts. */
    int32_t lat = 0;
    int32_t lon = 0;
    if (loadRememberedPosition(&lat, &lon)) {
        const map_tile_t *tile = map_tiles_pick(lat / 1e6, lon / 1e6);
        if (tile != nullptr) {
            ESP_UTILS_LOGI("No route; opening at the last known position");
            return tile;
        }
    }
    ESP_UTILS_LOGI("No route and no saved position; opening the Hanoi default");
    const map_tile_t *home = map_tiles_pick(HOME_LAT, HOME_LON);
    if (home != nullptr) {
        return home;
    }
    return map_tiles_default(DEFAULT_TILE_MAX_ROADS);
}

void NavWatch::rememberPosition(bool force)
{
    if (!_have_pos) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (!force && _pos_saved_us != 0 && (now - _pos_saved_us) < POS_SAVE_US) {
        return;
    }
    nvs_handle_t handle;
    if (nvs_open(POS_NS, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    const int32_t pos[2] = {_last_lat, _last_lon};
    if (nvs_set_blob(handle, "pos", pos, sizeof(pos)) == ESP_OK) {
        (void)nvs_commit(handle);
        _pos_saved_us = now;
    }
    nvs_close(handle);
}

bool NavWatch::loadRememberedPosition(int32_t *lat, int32_t *lon)
{
    if (lat == nullptr || lon == nullptr) {
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open(POS_NS, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    int32_t pos[2] = {};
    size_t len = sizeof(pos);
    const bool ok = nvs_get_blob(handle, "pos", pos, &len) == ESP_OK &&
                    len == sizeof(pos);
    nvs_close(handle);
    if (!ok) {
        return false;
    }
    *lat = pos[0];
    *lon = pos[1];
    return true;
}

bool NavWatch::loadTileWhileLeased(const map_tile_t *tile)
{
    char path[128];
    if (!map_tiles_path(tile, path, sizeof(path))) {
        return false;
    }
    if (!map_store_load(path)) {
        ESP_UTILS_LOGW("cannot load tile %s", path);
        return false;
    }
    snprintf(_tile_name, sizeof(_tile_name), "%s", tile->name);
    _tiles_ok = true;
    return true;
}

/* Swaps the loaded tile. Everything derived from the old origin is invalidated:
 * route points and camera history are in metres relative to it. */
bool NavWatch::switchTile(const map_tile_t *tile)
{
    if (tile == nullptr) {
        return false;
    }
    const bool need_lease = !_lease.active;
    if (need_lease && storage_service_acquire(&_lease) != ESP_OK) {
        return false;
    }
    const bool ok = loadTileWhileLeased(tile);
    if (need_lease) {
        storage_service_release(&_lease);
    }
    if (!ok) {
        return false;
    }
    ESP_UTILS_LOGI("Map tile -> %s", tile->name);
    nav_model_init();
    // The SD route was projected against the previous origin; drop it rather
    // than draw it thousands of kilometres away.
    _sd_route = false;
    reapplyLinkRoute();
    _drawn = false;
    return true;
}

/* Re-projects the BLE route against the new tile origin. The raw WRT1 bytes are
 * still held by navwatch_link, so the trip survives a tile swap. */
void NavWatch::reapplyLinkRoute()
{
    const size_t len = navwatch_link_route_len();
    if (len < 16) {
        return;
    }
    auto *raw = static_cast<uint8_t *>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM));
    if (raw == nullptr) {
        ESP_UTILS_LOGW("no PSRAM to re-apply the route after a tile switch");
        return;
    }
    if (navwatch_link_route_read(0, raw, len) == static_cast<int>(len) &&
        memcmp(raw, "WRT1", 4) == 0) {
        uint32_t n = 0;
        memcpy(&n, raw + 4, sizeof(n));
        if (n >= 2 && len >= 8 + static_cast<size_t>(n) * 8) {
            nav_model_set_route(reinterpret_cast<const int32_t *>(raw + 8), n);
        }
    }
    heap_caps_free(raw);
}

/* Called once per render with the newest position: picks the tile that owns it.
 * A small margin stops jitter at a boundary from thrashing between two files. */
void NavWatch::ensureTileFor(double lat, double lon)
{
    if (!_tiles_ok) {
        return;
    }
    const map_tile_t *current = nullptr;
    for (int i = 0; i < map_tiles_count(); ++i) {
        const map_tile_t *tile = map_tiles_at(i);
        if (tile != nullptr && strcmp(tile->name, _tile_name) == 0) {
            current = tile;
            break;
        }
    }
    if (current != nullptr) {
        constexpr double MARGIN_DEG = 0.0005;  // ~55 m
        if (lat >= current->min_lat - MARGIN_DEG && lat <= current->max_lat + MARGIN_DEG &&
            lon >= current->min_lon - MARGIN_DEG && lon <= current->max_lon + MARGIN_DEG) {
            return;
        }
    }
    const map_tile_t *next = map_tiles_pick(lat, lon);
    if (next != nullptr && strcmp(next->name, _tile_name) != 0) {
        switchTile(next);
    }
}

bool NavWatch::loadSdRoute()
{
    FILE *fh = fopen(ROUTE_PATH, "rb");
    if (fh == nullptr) {
        ESP_UTILS_LOGW("No route.bin on SD; waiting for a BLE route");
        return false;
    }
    uint8_t hdr[8];
    uint32_t n = 0;
    bool ok = fread(hdr, 1, sizeof(hdr), fh) == sizeof(hdr) && memcmp(hdr, "WRT1", 4) == 0;
    if (ok) {
        memcpy(&n, hdr + 4, 4);
        ok = n >= 2 && n <= 8192;
    }
    int32_t *pts = nullptr;
    if (ok) {
        pts = static_cast<int32_t *>(heap_caps_malloc(n * 8, MALLOC_CAP_SPIRAM));
        ok = pts != nullptr && fread(pts, 8, n, fh) == n;
    }
    fclose(fh);
    if (ok) {
        nav_model_set_route(pts, n);
    } else {
        ESP_UTILS_LOGW("route.bin is malformed");
    }
    heap_caps_free(pts);
    return ok && nav_model_has_route();
}

void NavWatch::buildReplayEvents()
{
    const float *x = nav_model_route_x();
    const float *y = nav_model_route_y();
    const uint32_t n = nav_model_route_n();
    _event_count = 0;
    _route_total_m = 0.0F;
    if (n < 2) {
        return;
    }
    float cum = 0.0F;
    for (uint32_t i = 1; i + 1 < n; i++) {
        cum += std::hypot(x[i] - x[i - 1], y[i] - y[i - 1]);
        const float b_in = std::atan2(x[i] - x[i - 1], y[i] - y[i - 1]);
        const float b_out = std::atan2(x[i + 1] - x[i], y[i + 1] - y[i]);
        const float d = std::fmod(b_out - b_in + 3.0F * PI_F, 2.0F * PI_F) - PI_F;
        const int tt = classify_turn(d * 180.0F / PI_F);
        if (tt != 0 && _event_count < 512) {
            _events[_event_count].d = cum;
            _events[_event_count].type = static_cast<uint8_t>(tt);
            _event_count++;
        }
    }
    _route_total_m = cum + std::hypot(x[n - 1] - x[n - 2], y[n - 1] - y[n - 2]);
    _replay_start_us = esp_timer_get_time();
    _arrive_until_us = 0;
}

void NavWatch::replayStep()
{
    // Canned SD replay; BLE-driven motion takes over once states stream in.
    if (!_sd_route || navwatch_link_has_streamed() || !nav_model_has_route()) {
        return;
    }
    // A dark panel shows nothing, so advancing the replay only burns CPU. The
    // position resumes from the clock when the screen is lit again.
    if (!brookesia::screen_wake::is_screen_on()) {
        return;
    }
    const float *x = nav_model_route_x();
    const float *y = nav_model_route_y();
    const uint32_t n = nav_model_route_n();
    const int64_t now = esp_timer_get_time();

    nav_state_t st = {};
    if (_arrive_until_us != 0) {
        if (now < _arrive_until_us) {
            return;
        }
        buildReplayEvents();  // restart from the beginning
    }

    const float d = static_cast<float>(now - _replay_start_us) / 1e6F * REPLAY_SPEED_MS;
    if (d >= _route_total_m) {
        int32_t lat = 0;
        int32_t lon = 0;
        meters_to_microdeg(x[n - 1], y[n - 1], &lat, &lon);
        st.lat = lat;
        st.lon = lon;
        st.heading_cdeg = heading_cdeg(x[n - 1] - x[n - 2], y[n - 1] - y[n - 2]);
        st.turn_type = 9;
        st.turn_dist_m = 0;
        st.seq = _replay_seq++;
        nav_model_push_state(&st, now);
        _arrive_until_us = now + ARRIVE_HOLD_US;
        return;
    }

    uint32_t seg = 0;
    float seg_off = 0.0F;
    float seglen = std::hypot(x[1] - x[0], y[1] - y[0]);
    while (seg < n - 2 && seg_off + seglen < d) {
        seg_off += seglen;
        seg++;
        seglen = std::hypot(x[seg + 1] - x[seg], y[seg + 1] - y[seg]);
    }
    float t = seglen > 0 ? (d - seg_off) / seglen : 0.0F;
    if (t > 1.0F) {
        t = 1.0F;
    }
    const float mx = x[seg] + (x[seg + 1] - x[seg]) * t;
    const float my = y[seg] + (y[seg + 1] - y[seg]) * t;

    uint8_t tt = 0;
    uint16_t td = 0xFFFF;
    if (d >= _route_total_m - 4.0F) {
        tt = 9;
        td = 0;
    } else {
        for (int i = 0; i < _event_count; i++) {
            if (_events[i].d > d + 1.0F) {
                if (_events[i].d - d <= LOOKAHEAD_M) {
                    tt = _events[i].type;
                    td = static_cast<uint16_t>(std::lround(_events[i].d - d));
                }
                break;
            }
        }
    }

    int32_t lat = 0;
    int32_t lon = 0;
    meters_to_microdeg(mx, my, &lat, &lon);
    st.lat = lat;
    st.lon = lon;
    st.heading_cdeg = heading_cdeg(x[seg + 1] - x[seg], y[seg + 1] - y[seg]);
    st.speed_kmh_x10 = 250;
    st.turn_type = tt;
    st.turn_dist_m = td;
    st.seq = _replay_seq++;
    nav_model_push_state(&st, now);
}

void NavWatch::renderFrame()
{
    const int64_t frame_start_us = esp_timer_get_time();

    // Pull anything the BLE host task delivered since the last frame.
    if (navwatch_link_take_route(&_route_gen, apply_link_route)) {
        _drawn = false;
        // A new route starts a new trip even if the previous one had arrived.
        _arrived = false;
    }
    uint8_t raw[NAVWATCH_STATE_LEN];
    int64_t t_us = 0;
    nav_state_t newest = {};
    bool have_state = false;
    while (navwatch_link_take_state(&_state_gen, raw, &t_us)) {
        nav_state_t st;
        memcpy(&st, raw, sizeof(st));
        nav_model_push_state(&st, t_us);
        newest = st;
        have_state = true;
    }
    if (have_state) {
        // The tile that owns this position may not be the loaded one; swapping
        // here also re-projects the route against the new origin.
        ensureTileFor(newest.lat / 1e6, newest.lon / 1e6);
    }
    char name[NAVWATCH_TURN_NAME_MAX + 1];
    if (navwatch_link_take_turn(&_turn_gen, name)) {
        ui_set_turn_name(name);
    }
    int64_t eta_epoch = 0;
    if (navwatch_link_take_eta(&_eta_gen, &eta_epoch)) {
        ui_set_eta(eta_epoch);
    }
    uint8_t lane_bytes[NAVWATCH_LANES_MAX * 4] = {};
    uint8_t lane_count = 0;
    if (navwatch_link_take_lanes(&_lanes_gen, lane_bytes, &lane_count)) {
        ui_set_lanes(lane_bytes, lane_count);
    }

    const int64_t now = esp_timer_get_time();
    if (have_state) {
        // Arrival is the one thing that ends a live trip on its own; anything
        // else keeps it alive even if the phone goes quiet for a while.
        _arrived = (newest.turn_type == 9 && newest.turn_dist_m == 0);
        _last_lat = newest.lat;
        _last_lon = newest.lon;
        _have_pos = true;
        rememberPosition(false);  // throttled to once every five minutes
    }
    // A live trip must never dim the panel: the guidance is the reason the
    // watch is being worn. This deliberately does not depend on how recently
    // STATE arrived -- a phone that pauses its stream mid-route (or a route
    // replayed from the SD card, which sends no STATE at all) still gets a lit
    // map. The trip ends at arrival, or when the app is left, which releases
    // the lock in pause()/stop().
    const bool have_turn = nav_model_turn_dist() != 0xFFFF &&
                           nav_model_turn_type() >= 1 && nav_model_turn_type() <= 9;
    const bool navigating = !_arrived &&
                            (nav_model_has_route() || have_turn || ui_lanes_active());
    brookesia::screen_wake::set_keep_awake(navigating);
    // Nothing to paint while the panel is off. The queues above already ran, so
    // the model and the tile are current for the moment it lights again.
    if (!brookesia::screen_wake::is_screen_on()) {
        _drawn = false;
        return;
    }
    view_t v = {};
    nav_model_tick(now, &v);
    const bool stale = nav_model_stale();
    const bool dim = stale && ((now / 500000) % 2 == 0);
    const bool off = nav_model_offroute();
    const uint32_t rn = nav_model_route_n();
    const uint8_t tt = nav_model_turn_type();
    const uint16_t dist = nav_model_turn_dist();

    // Decide labels and the lane strip before the redraw: the strip is painted
    // into the canvas cap, in place of the street-name label.
    ui_tick();
    const bool lanes_on = ui_lanes_active();
    const uint8_t lanes_ct = lanes_on ? ui_lanes_count() : 0;

    const bool same = _drawn && rn == _last_route_n && dim == _last_dim && off == _last_off &&
                      tt == _last_turn && dist == _last_dist && v.cx_m == _last_cx &&
                      v.cy_m == _last_cy && v.heading_rad == _last_heading &&
                      v.px_per_m == _last_zoom && lanes_ct == _last_lanes;
    if (!same) {
        renderer_draw(&v);
        if (nav_model_has_route()) {
            uint32_t prog_seg = 0xFFFFFFFFu;
            float prog_t = 0.0f;
            nav_model_progress(&prog_seg, &prog_t);
            renderer_draw_overlay(&v, nav_model_route_x(), nav_model_route_y(), rn, off, stale,
                                  dim, prog_seg, prog_t);
        }
        // Cap strip and turn arrow go on top of the map, so they must be part
        // of the redraw (the cap dims whatever is under it).
        const bool show_arrow = tt >= 1 && tt <= 8 && dist != 0xFFFF && dist < 300;
        renderer_draw_hud(show_arrow ? (tt == 8 ? 0 : tt) : -1);
        if (lanes_on) {
            renderer_draw_lanes(ui_lanes_data(), lanes_ct);
        }
        _last_cx = v.cx_m;
        _last_cy = v.cy_m;
        _last_heading = v.heading_rad;
        _last_zoom = v.px_per_m;
        _last_dim = dim;
        _last_off = off;
        _last_route_n = rn;
        _last_turn = tt;
        _last_dist = dist;
        _last_lanes = lanes_ct;
        _drawn = true;
    }
    if (now - _beat_us >= 30000000) {
        _beat_us = now;
        ESP_UTILS_LOGI("beat tile=%s roads=%lu drawn=%lu view=%.0f,%.0f zoom=%.2f",
                       _tile_name[0] != '\0' ? _tile_name : "-",
                       static_cast<unsigned long>(map_store_road_count()),
                       static_cast<unsigned long>(renderer_last_drawn()),
                       v.cx_m, v.cy_m, v.px_per_m);
    }
    updateClock();

    // Far zoom pulls several times more road into view, and the render only
    // happens on change. Log the worst frame every 10 s, and only when it went
    // over the 33 ms budget, so this is quiet unless there is a real problem.
    const int64_t elapsed_us = esp_timer_get_time() - frame_start_us;
    if (elapsed_us > _worst_frame_us) {
        _worst_frame_us = elapsed_us;
    }
    if (now - _frame_report_us >= 10 * 1000000) {
        if (_worst_frame_us >= 33000) {
            ESP_UTILS_LOGW("Slow NavWatch frame: %lld us (zoom %.2f px/m)",
                           static_cast<long long>(_worst_frame_us), v.px_per_m);
        }
        _worst_frame_us = 0;
        _frame_report_us = now;
    }
}

void NavWatch::updateClock()
{
    // Refresh once a minute: the label only changes on the minute boundary.
    const time_t now = time(nullptr);
    if (now == _last_clock_s) {
        return;
    }
    _last_clock_s = now;

    if (!brookesia::time_service::is_time_valid()) {
        ui_set_clock(0, 0, false);
        return;
    }
    struct tm local = {};
    localtime_r(&now, &local);
    ui_set_clock(local.tm_hour, local.tm_min, true);
}

void NavWatch::renderTimerCb(lv_timer_t *timer)
{
    auto *self = static_cast<NavWatch *>(lv_timer_get_user_data(timer));
    if (self != nullptr) {
        self->renderFrame();
    }
}

void NavWatch::replayTimerCb(lv_timer_t *timer)
{
    auto *self = static_cast<NavWatch *>(lv_timer_get_user_data(timer));
    if (self != nullptr) {
        self->replayStep();
    }
}

void NavWatch::onAwakeShake()
{
    // A shake while navigating must only reveal the arrival time: it must not
    // leave the app or re-show the clock face.
    ui_reveal_eta();
}

/* Ends the trip locally and tells the phone. Shared by the hold timer and any
 * future gesture, so the sequence exists once. */
void NavWatch::endNavigation()
{
    navwatch_link_request_stop();
    // Clear the banner now; the phone's confirmation is not needed for the
    // local display to stop, and waiting would look like the gesture failed.
    ui_set_turn_name("");
    ui_set_lanes(nullptr, 0);
    ui_set_eta(0);
    _drawn = false;
    // Leaving the map is the point of the gesture: a blank map is not useful.
    app_router_home();
}

/* Long press anywhere on the map ends the trip. The hold time is timed here
 * rather than through LVGL's long-press event: that one is a single global
 * indev setting shared with every other app, so stretching it to 3 s would
 * change their gestures too. */
void NavWatch::onPressStart(lv_event_t *event)
{
    auto *self = static_cast<NavWatch *>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    if (self->_stop_hold_timer == nullptr) {
        self->_stop_hold_timer = lv_timer_create(stopHoldTimerCb, STOP_HOLD_MS, self);
    }
    // One shot per hold, but keep the timer allocated: with auto_delete on,
    // LVGL frees it after the first run and the next hold would use a dangling
    // pointer. Cancelling is a pause + reset instead.
    lv_timer_set_repeat_count(self->_stop_hold_timer, 1);
    lv_timer_set_auto_delete(self->_stop_hold_timer, false);
    lv_timer_reset(self->_stop_hold_timer);
    lv_timer_resume(self->_stop_hold_timer);
}

void NavWatch::onPressEnd(lv_event_t *event)
{
    auto *self = static_cast<NavWatch *>(lv_event_get_user_data(event));
    if (self == nullptr || self->_stop_hold_timer == nullptr) {
        return;
    }
    // Finger lifted (or slid off): the hold did not last.
    lv_timer_pause(self->_stop_hold_timer);
    lv_timer_reset(self->_stop_hold_timer);
}

void NavWatch::stopHoldTimerCb(lv_timer_t *timer)
{
    auto *self = static_cast<NavWatch *>(lv_timer_get_user_data(timer));
    if (self != nullptr) {
        ESP_UTILS_LOGI("Stop hold reached; ending navigation");
        self->endNavigation();
    }
}

bool NavWatch::run()
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    _root = lv_obj_create(screen);
    lv_obj_remove_style_all(_root);
    lv_obj_set_size(_root, RENDER_W, RENDER_H);
    lv_obj_center(_root);
    lv_obj_remove_flag(_root, LV_OBJ_FLAG_SCROLLABLE);
    // A 3 s deliberate hold ends the trip; a plain tap must stay inert so a
    // stray touch on the map never stops guidance. Pressing starts a one-shot
    // timer, releasing cancels it: the global long-press time is shared with
    // every other app, so it cannot be stretched just for this screen.
    lv_obj_add_flag(_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(_root, onPressStart, LV_EVENT_PRESSED, this);
    lv_obj_add_event_cb(_root, onPressEnd, LV_EVENT_RELEASED, this);
    lv_obj_add_event_cb(_root, onPressEnd, LV_EVENT_PRESS_LOST, this);

    // The panel is held awake by renderFrame only while STATE data is fresh; see
    // NAV_KEEP_AWAKE_US. A stale map must not pin the display on forever.
    brookesia::screen_wake::set_keep_awake(false);

    if (!loadMap()) {
        // No map data: the road background cannot be drawn, but the guidance
        // itself must not depend on it. The turn arrow, distance, street name
        // and ETA all come from STATE over BLE, and a watch that silently shows
        // a dim ring while the phone is sending a turn looks broken. Fall
        // through with an empty map instead of returning here.
        ESP_UTILS_LOGW("No map.bin; rendering guidance over a blank background");
        nav_model_init();
    }

    renderer_init(_root);
    ui_init(_root);
    brookesia::screen_wake::set_awake_shake_handler(onAwakeShake);
    /* With no route loaded, point the preview camera at the Hanoi default so
     * the first frame is a real place instead of the loaded tile's centre. */
    if (!nav_model_has_route()) {
        const double lat0 = map_store_origin_lat();
        const double lon0 = map_store_origin_lon();
        const double kx = 111320.0 * std::cos(lat0 * 3.14159265358979 / 180.0);
        nav_model_set_preview(static_cast<float>((HOME_LON - lon0) * kx),
                              static_cast<float>((HOME_LAT - lat0) * 110540.0));
    }
    // Re-apply any BLE route that arrived while the app was closed.
    _route_gen = 0;
    navwatch_link_take_route(&_route_gen, apply_link_route);
    if (_sd_route && !navwatch_link_has_streamed()) {
        buildReplayEvents();
    }
    _drawn = false;
    renderFrame();

    _render_timer = lv_timer_create(renderTimerCb, RENDER_PERIOD_MS, this);
    _replay_timer = lv_timer_create(replayTimerCb, REPLAY_PERIOD_MS, this);
    ESP_UTILS_CHECK_FALSE_RETURN(
        _render_timer != nullptr && _replay_timer != nullptr, false, "Create NavWatch timers failed"
    );
    // Dark idle: stretch the frame timer to 2 Hz. stop() unregisters it before
    // deleting, or the dark-timer table would keep a dangling pointer.
    brookesia::screen_wake::set_dark_timer(_render_timer, RENDER_PERIOD_MS, RENDER_PERIOD_DARK_MS);
    brookesia::screen_wake::set_brightness_cap(NAV_BRIGHTNESS_CAP);
    return true;
}

void NavWatch::stop()
{
    rememberPosition(true);
    if (_render_timer != nullptr) {
        // Unregister first: the table holds raw pointers.
        brookesia::screen_wake::clear_dark_timer(_render_timer);
        lv_timer_delete(_render_timer);
        _render_timer = nullptr;
    }
    if (_replay_timer != nullptr) {
        lv_timer_delete(_replay_timer);
        _replay_timer = nullptr;
    }
    if (_stop_hold_timer != nullptr) {
        lv_timer_delete(_stop_hold_timer);
        _stop_hold_timer = nullptr;
    }
    brookesia::screen_wake::set_keep_awake(false);
    brookesia::screen_wake::set_brightness_cap(100);
    // Never leave a handler pointing at a torn-down UI.
    brookesia::screen_wake::set_awake_shake_handler(nullptr);
    // The core deletes the app screen (and the canvas with it).
    _root = nullptr;
}

bool NavWatch::back()
{
    return notifyCoreClosed();
}

bool NavWatch::close()
{
    stop();
    return true;
}

bool NavWatch::pause()
{
    rememberPosition(true);
    if (_render_timer != nullptr) {
        lv_timer_pause(_render_timer);
    }
    // Leaving navigation hands brightness back to the system setting.
    brookesia::screen_wake::set_brightness_cap(100);
    brookesia::screen_wake::set_keep_awake(false);
    brookesia::screen_wake::set_awake_shake_handler(nullptr);
    return true;
}

bool NavWatch::resume()
{
    if (_render_timer != nullptr) {
        _drawn = false;
        lv_timer_resume(_render_timer);
    }
    brookesia::screen_wake::set_brightness_cap(NAV_BRIGHTNESS_CAP);
    brookesia::screen_wake::set_keep_awake(false);
    brookesia::screen_wake::set_awake_shake_handler(onAwakeShake);
    return true;
}

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, NavWatch, APP_NAME, []() {
    return std::shared_ptr<NavWatch>(NavWatch::requestInstance(), [](NavWatch *) {});
})

}  // namespace esp_brookesia::apps
