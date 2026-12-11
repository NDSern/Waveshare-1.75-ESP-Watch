/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

/* Offline map tile index.
 *
 * The SD card holds one small WMAP file per area plus an index.txt next to
 * them. The whole country will not fit in RAM, so the watch keeps a single tile
 * loaded and swaps when the current position leaves it.
 *
 * index.txt format, one tile per line (blank lines and '#' comments ignored):
 *     name,min_lat,min_lon,max_lat,max_lon
 *
 * The name is the file name without ".bin"; it lives in the same folder as the
 * index, so a tile can be added or removed without reflashing.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAP_TILE_NAME_MAX 32
/* Country-sized grids need more than a couple of hundred tiles: Vietnam at
 * ~20 km is over a thousand populated tiles even after the empty ones are
 * pruned, and the loader stops silently at capacity (map_tiles.c:67). 2048
 * entries is 128 KB, and the table lives in PSRAM, so this costs nothing that
 * matters. */
#define MAP_TILE_MAX 2048

typedef struct {
    char name[MAP_TILE_NAME_MAX];
    double min_lat;
    double min_lon;
    double max_lat;
    double max_lon;
    /* Road count from the optional 6th index column. 0 when the index predates
     * it; used only to choose a sensible first tile. */
    uint32_t roads;
} map_tile_t;

/* Reads <dir>/index.txt. False when the folder or index is missing, in which
 * case the caller keeps using a single /map.bin as before. */
bool map_tiles_init(const char *dir);

int map_tiles_count(void);

const map_tile_t *map_tiles_at(int index);

/* Tile with the most roads, ignoring anything above max_roads: the fallback
 * when there is no route and no saved position, so the app opens on real
 * streets instead of open sea. The cap exists because a 60k-road city tile
 * needs ~6.7 MB of PSRAM once parsed (file image + per-road arrays + structs),
 * which is more than the ~7 MB that is free in practice. A mid-size town
 * demonstrates the map without risking an out-of-memory load. */
const map_tile_t *map_tiles_default(uint32_t max_roads);

/* Tile containing the point, else the one with the nearest centre. NULL when
 * the index is empty. */
const map_tile_t *map_tiles_pick(double lat, double lon);

/* True when the tile's own bbox contains the point (no nearest fallback). */
bool map_tile_contains(const map_tile_t *tile, double lat, double lon);

/* Writes <dir>/<name>.bin into out. False when it would not fit. */
bool map_tiles_path(const map_tile_t *tile, char *out, size_t cap);

#ifdef __cplusplus
}
#endif