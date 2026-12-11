/* WatchNav map store — see map_store.h. All allocations in PSRAM. */
#include "map_store.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "map_store";

#define M_PER_DEG_LAT 110540.0
#define M_PER_DEG_LON 111320.0
#define MAX_FILE_BYTES (4 * 1024 * 1024)

static map_polyline_t *s_roads;
static map_polygon_t *s_water;
static uint32_t s_nroads, s_nwater;
static double s_lat0, s_lon0;

void map_store_free(void)
{
    for (uint32_t i = 0; i < s_nroads; i++) {
        free(s_roads[i].x);
        free(s_roads[i].y);
    }
    for (uint32_t i = 0; i < s_nwater; i++) {
        free(s_water[i].x);
        free(s_water[i].y);
    }
    free(s_roads);
    free(s_water);
    s_roads = NULL;
    s_water = NULL;
    s_nroads = s_nwater = 0;
}

/* bounded cursor over the file image */
typedef struct {
    const uint8_t *p;
    size_t left;
} rd_t;

static bool rd_take(rd_t *r, void *dst, size_t n)
{
    if (r->left < n) {
        return false;
    }
    memcpy(dst, r->p, n);
    r->p += n;
    r->left -= n;
    return true;
}

static bool rd_point(rd_t *r, double kx, double ky, float *x, float *y)
{
    int32_t lat, lon;
    if (!rd_take(r, &lat, 4) || !rd_take(r, &lon, 4)) {
        return false;
    }
    *x = (float)((lon / 1e6 - s_lon0) * kx);
    *y = (float)((lat / 1e6 - s_lat0) * ky);
    return true;
}

bool map_store_load(const char *path)
{
    map_store_free();

    FILE *fh = fopen(path, "rb");
    if (!fh) {
        ESP_LOGE(TAG, "cannot open %s", path);
        return false;
    }
    fseek(fh, 0, SEEK_END);
    long sz = ftell(fh);
    fseek(fh, 0, SEEK_SET);
    if (sz < 22 || sz > MAX_FILE_BYTES) {
        ESP_LOGE(TAG, "bad file size %ld", sz);
        fclose(fh);
        return false;
    }
    uint8_t *img = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM);
    if (!img || fread(img, 1, (size_t)sz, fh) != (size_t)sz) {
        ESP_LOGE(TAG, "read failed");
        free(img);
        fclose(fh);
        return false;
    }
    fclose(fh);

    rd_t r = {img, (size_t)sz};
    uint8_t magic[4], ver, rsv;
    int32_t olat, olon;
    uint32_t nroads, nwater;
    if (!rd_take(&r, magic, 4) || memcmp(magic, "WMAP", 4) != 0 ||
        !rd_take(&r, &ver, 1) || ver != 1 || !rd_take(&r, &rsv, 1) ||
        !rd_take(&r, &olat, 4) || !rd_take(&r, &olon, 4) ||
        !rd_take(&r, &nroads, 4) || !rd_take(&r, &nwater, 4)) {
        ESP_LOGE(TAG, "bad header");
        free(img);
        return false;
    }
    if (nroads > 100000 || nwater > 10000) {
        ESP_LOGE(TAG, "absurd counts %lu/%lu", (unsigned long)nroads, (unsigned long)nwater);
        free(img);
        return false;
    }
    s_lat0 = olat / 1e6;
    s_lon0 = olon / 1e6;
    const double kx = M_PER_DEG_LON * cos(s_lat0 * M_PI / 180.0);
    const double ky = M_PER_DEG_LAT;

    s_roads = heap_caps_calloc(nroads ? nroads : 1, sizeof(map_polyline_t), MALLOC_CAP_SPIRAM);
    s_water = heap_caps_calloc(nwater ? nwater : 1, sizeof(map_polygon_t), MALLOC_CAP_SPIRAM);
    if (!s_roads || !s_water) {
        goto oom;
    }
    s_nroads = nroads;
    s_nwater = nwater;

    for (uint32_t i = 0; i < nroads; i++) {
        map_polyline_t *pl = &s_roads[i];
        uint16_t n;
        if (!rd_take(&r, &pl->cls, 1) || !rd_take(&r, &n, 2) || n < 2) {
            ESP_LOGE(TAG, "bad road header @%u", (unsigned)i);
            goto bad;
        }
        pl->n = n;
        pl->x = heap_caps_malloc(n * sizeof(float), MALLOC_CAP_SPIRAM);
        pl->y = heap_caps_malloc(n * sizeof(float), MALLOC_CAP_SPIRAM);
        if (!pl->x || !pl->y) {
            goto oom;
        }
        pl->min_x = pl->min_y = 1e9f;
        pl->max_x = pl->max_y = -1e9f;
        for (uint16_t j = 0; j < n; j++) {
            if (!rd_point(&r, kx, ky, &pl->x[j], &pl->y[j])) {
                goto bad;
            }
            if (pl->x[j] < pl->min_x) pl->min_x = pl->x[j];
            if (pl->x[j] > pl->max_x) pl->max_x = pl->x[j];
            if (pl->y[j] < pl->min_y) pl->min_y = pl->y[j];
            if (pl->y[j] > pl->max_y) pl->max_y = pl->y[j];
        }
    }
    for (uint32_t i = 0; i < nwater; i++) {
        map_polygon_t *pg = &s_water[i];
        uint16_t n;
        if (!rd_take(&r, &n, 2) || n < 3) {
            ESP_LOGE(TAG, "bad water header @%u", (unsigned)i);
            goto bad;
        }
        pg->n = n;
        pg->x = heap_caps_malloc(n * sizeof(float), MALLOC_CAP_SPIRAM);
        pg->y = heap_caps_malloc(n * sizeof(float), MALLOC_CAP_SPIRAM);
        if (!pg->x || !pg->y) {
            goto oom;
        }
        for (uint16_t j = 0; j < n; j++) {
            if (!rd_point(&r, kx, ky, &pg->x[j], &pg->y[j])) {
                goto bad;
            }
        }
    }
    if (r.left != 0) {
        ESP_LOGE(TAG, "%u trailing bytes", (unsigned)r.left);
        goto bad;
    }
    free(img);
    ESP_LOGI(TAG, "loaded %lu roads / %lu water, origin %.6f %.6f",
             (unsigned long)nroads, (unsigned long)nwater, s_lat0, s_lon0);
    return true;

oom:
    ESP_LOGE(TAG, "out of PSRAM");
bad:
    free(img);
    map_store_free();
    return false;
}

uint32_t map_store_road_count(void) { return s_nroads; }
const map_polyline_t *map_store_roads(void) { return s_roads; }
uint32_t map_store_water_count(void) { return s_nwater; }
const map_polygon_t *map_store_water(void) { return s_water; }
double map_store_origin_lat(void) { return s_lat0; }
double map_store_origin_lon(void) { return s_lon0; }
