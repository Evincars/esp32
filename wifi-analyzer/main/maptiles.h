#pragma once

#include <cstddef>
#include <cstdint>

#include "net_https.h"

/* Slippy-map raster tiles (256 px, Web Mercator) for the flight radar.
   Tiles are downloaded as PNG, kept in a PSRAM LRU (and on the SD card under
   /sdcard/tiles/ when one is mounted, so a view seen once loads offline and the
   tile servers are not asked twice), decoded with lodepng and blitted into an
   RGB565 frame. Same approach as OWLOS-FLIGHT-RADAR (MIT): OSM-style tiles
   fetched at runtime, persisted, decoded on the device. */

typedef enum {
    MAP_STYLE_DARK,  /* OSM tiles dimmed and desaturated - matches the dark UI, default */
    MAP_STYLE_LIGHT, /* OSM tiles mostly grey and lightened */
    MAP_STYLE_OSM,   /* OpenStreetMap standard colours */
    MAP_STYLE_NONE,  /* no tiles: radar rings on a plain background, zero downloads */
    MAP_STYLE_COUNT,
} map_style_t;

#define MAP_TILE 256
#define MAP_ZOOM_MIN 5
#define MAP_ZOOM_MAX 16 /* ~1.5 m per pixel, same as the web dashboard */

const char *maptiles_style_name(int style);
/* Required credit line to show over the map ("" for MAP_STYLE_NONE). */
const char *maptiles_attribution(int style);
/* URL template with {z}/{x}/{y} for the browser ("" for none). */
const char *maptiles_url_template(int style);

/* Web Mercator: world pixel coordinates at zoom z (256 px tiles) and back. */
void map_world_px(double lat, double lon, int z, double *x, double *y);
void map_latlon(double x, double y, int z, double *lat, double *lon);
/* Ground metres per pixel at latitude `lat`. */
double map_m_per_px(double lat, int z);

/* Renders a w x h RGB565 frame whose top-left corner is world pixel (ox, oy) at
   zoom z. Missing tiles are fetched over `conn` when allow_download (blocking,
   a few hundred ms each); tiles that fail are painted with `bg`. Returns how
   many tiles are still missing (0 = complete). Call from one task only. */
int maptiles_render(https_conn_t *conn, uint16_t *dst, int w, int h, double ox, double oy, int z, int style,
                    uint16_t bg, bool allow_download);

/* PSRAM cache usage / reset (e.g. to free memory). */
size_t maptiles_cache_bytes(void);
int maptiles_cache_count(void);
void maptiles_cache_clear(void);
/* Seconds until tile downloads are allowed again after a 403/429 (0 = now). */
int maptiles_backoff_s(void);

static inline uint16_t map_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
