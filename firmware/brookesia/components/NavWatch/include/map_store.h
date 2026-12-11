/* WatchNav map store — WMAP v1 parser, meter-plane polylines in PSRAM.
 * Wire format mirrors tools/formats.py (single source of truth). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t cls;
    uint16_t n;
    float *x; /* meters east of origin */
    float *y; /* meters north of origin */
    float min_x, max_x, min_y, max_y; /* world bbox for view culling */
} map_polyline_t;

typedef struct {
    uint16_t n;
    float *x;
    float *y;
} map_polygon_t;

/* Parse WMAP file; converts microdegrees to local meter plane at origin.
 * Returns false on any format/IO error (logs reason). Frees prior data. */
bool map_store_load(const char *path);
void map_store_free(void);

uint32_t map_store_road_count(void);
const map_polyline_t *map_store_roads(void);
uint32_t map_store_water_count(void);
const map_polygon_t *map_store_water(void);
double map_store_origin_lat(void);
double map_store_origin_lon(void);

#ifdef __cplusplus
}
#endif
