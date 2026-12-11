/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

#include "map_tiles.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char TAG[] = "map_tiles";
#define DIR_MAX 64

/* Index lines are short; a longer line is a malformed file, not a long name. */
#define LINE_MAX 128

static char s_dir[DIR_MAX];
/* Allocated in PSRAM: 128 tiles is ~8 KB, and keeping that in internal RAM
 * starves the app installer (AIChats failed with ESP_ERR_NO_MEM when this was a
 * static array). */
static map_tile_t *s_tiles;
static int s_capacity;
static int s_count;

static bool ensure_storage(void)
{
    if (s_tiles != NULL) {
        return true;
    }
    s_tiles = (map_tile_t *)heap_caps_calloc(
        MAP_TILE_MAX, sizeof(map_tile_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_tiles == NULL) {
        // Small boards without PSRAM still get a usable, smaller table.
        s_tiles = (map_tile_t *)heap_caps_calloc(
            MAP_TILE_MAX / 4, sizeof(map_tile_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        s_capacity = MAP_TILE_MAX / 4;
    } else {
        s_capacity = MAP_TILE_MAX;
    }
    return s_tiles != NULL;
}

bool map_tiles_init(const char *dir)
{
    s_count = 0;
    s_dir[0] = '\0';
    if (dir == NULL || !ensure_storage()) {
        return false;
    }
    snprintf(s_dir, sizeof(s_dir), "%s", dir);

    char index_path[DIR_MAX + 16];
    snprintf(index_path, sizeof(index_path), "%s/index.txt", s_dir);
    FILE *fh = fopen(index_path, "r");
    if (fh == NULL) {
        ESP_LOGI(TAG, "no %s; using a single map file", index_path);
        s_dir[0] = '\0';
        return false;
    }

    char line[LINE_MAX];
    while (s_count < s_capacity && fgets(line, sizeof(line), fh) != NULL) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') {
            continue;
        }
        map_tile_t tile;
        memset(&tile, 0, sizeof(tile));
        unsigned roads = 0;
        /* The name cannot contain a comma, so a plain scan is enough. The 6th
         * field is optional so a hand-written or older index still loads. */
        const int got = sscanf(line, "%31[^,],%lf,%lf,%lf,%lf,%u",
                               tile.name, &tile.min_lat, &tile.min_lon,
                               &tile.max_lat, &tile.max_lon, &roads);
        if (got != 5 && got != 6) {
            ESP_LOGW(TAG, "skipping malformed index line");
            continue;
        }
        tile.roads = roads;
        if (tile.min_lat >= tile.max_lat || tile.min_lon >= tile.max_lon) {
            ESP_LOGW(TAG, "skipping inverted tile %s", tile.name);
            continue;
        }
        s_tiles[s_count++] = tile;
    }
    fclose(fh);

    ESP_LOGI(TAG, "%d map tile(s) indexed from %s", s_count, index_path);
    if (s_count == 0) {
        s_dir[0] = '\0';
        return false;
    }
    return true;
}

int map_tiles_count(void) { return s_count; }

const map_tile_t *map_tiles_at(int index)
{
    if (index < 0 || index >= s_count) {
        return NULL;
    }
    return &s_tiles[index];
}

const map_tile_t *map_tiles_default(uint32_t max_roads)
{
    if (s_count == 0) {
        return NULL;
    }
    const map_tile_t *best = NULL;
    for (int i = 0; i < s_count; ++i) {
        if (s_tiles[i].roads > max_roads) {
            continue;
        }
        if (best == NULL || s_tiles[i].roads > best->roads) {
            best = &s_tiles[i];
        }
    }
    /* Nothing under the cap (or an index without counts): still show a map. */
    return best != NULL ? best : &s_tiles[0];
}

bool map_tile_contains(const map_tile_t *tile, double lat, double lon)
{
    if (tile == NULL) {
        return false;
    }
    return lat >= tile->min_lat && lat <= tile->max_lat &&
           lon >= tile->min_lon && lon <= tile->max_lon;
}

const map_tile_t *map_tiles_pick(double lat, double lon)
{
    if (s_count == 0) {
        return NULL;
    }
    for (int i = 0; i < s_count; ++i) {
        if (map_tile_contains(&s_tiles[i], lat, lon)) {
            return &s_tiles[i];
        }
    }
    /* Outside every tile: take the nearest centre so the user still sees a map
     * rather than a blank screen at the edge of coverage. Degrees are fine as a
     * distance proxy here; this only has to rank, not measure. */
    const map_tile_t *best = NULL;
    double best_d2 = 0.0;
    for (int i = 0; i < s_count; ++i) {
        const double cy = (s_tiles[i].min_lat + s_tiles[i].max_lat) / 2;
        const double cx = (s_tiles[i].min_lon + s_tiles[i].max_lon) / 2;
        const double d2 = (lat - cy) * (lat - cy) + (lon - cx) * (lon - cx);
        if (best == NULL || d2 < best_d2) {
            best = &s_tiles[i];
            best_d2 = d2;
        }
    }
    return best;
}

bool map_tiles_path(const map_tile_t *tile, char *out, size_t cap)
{
    if (tile == NULL || out == NULL || s_dir[0] == '\0') {
        return false;
    }
    const int written = snprintf(out, cap, "%s/%s.bin", s_dir, tile->name);
    return written > 0 && (size_t)written < cap;
}