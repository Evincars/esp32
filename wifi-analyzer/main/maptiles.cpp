#include "maptiles.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "sdcard.h"

/* lodepng ships with LVGL (CONFIG_LV_USE_LODEPNG); only its C API is wanted,
   its C++ wrapper would pull <vector> into an extern "C" block */
#define LODEPNG_NO_COMPILE_CPP
#include "libs/lodepng/lodepng.h"

static const char *TAG = "maptiles";

/* ---------------- styles ---------------- */
/* One tile source for every style: the dark and light looks are colour filters
   applied while blitting, so a tile is downloaded (and cached) only once.
   (CARTO's free basemaps used to be the obvious dark source, but they now
   answer every keyless request with an "API key required" watermark tile.) */

#define SRC_URL "https://tile.openstreetmap.org/{z}/{x}/{y}.png"
#define SRC_KEY "osm"
#define SRC_CREDIT "(c) OpenStreetMap contributors"

typedef struct {
    const char *name, *credit;
} style_t;

static const style_t STYLES[MAP_STYLE_COUNT] = {
    {"Dark", SRC_CREDIT},
    {"Light", SRC_CREDIT},
    {"OSM", SRC_CREDIT},
    {"None", ""},
};

const char *maptiles_style_name(int s)
{
    return s >= 0 && s < MAP_STYLE_COUNT ? STYLES[s].name : "?";
}
const char *maptiles_attribution(int s)
{
    return s >= 0 && s < MAP_STYLE_COUNT ? STYLES[s].credit : "";
}
const char *maptiles_url_template(int s)
{
    return s >= 0 && s < MAP_STYLE_NONE ? SRC_URL : "";
}

/* ---------------- projection ---------------- */

void map_world_px(double lat, double lon, int z, double *x, double *y)
{
    if (lat > 85.0511) lat = 85.0511;
    if (lat < -85.0511) lat = -85.0511;
    double n = (double)MAP_TILE * (double)(1u << z);
    double phi = lat * M_PI / 180.0;
    *x = (lon + 180.0) / 360.0 * n;
    *y = (1.0 - log(tan(phi) + 1.0 / cos(phi)) / M_PI) / 2.0 * n;
}

void map_latlon(double x, double y, int z, double *lat, double *lon)
{
    double n = (double)MAP_TILE * (double)(1u << z);
    *lon = x / n * 360.0 - 180.0;
    *lat = atan(sinh(M_PI * (1.0 - 2.0 * y / n))) * 180.0 / M_PI;
}

double map_m_per_px(double lat, int z)
{
    return 156543.03392 * cos(lat * M_PI / 180.0) / (double)(1u << z);
}

/* ---------------- PSRAM LRU of PNG bytes ---------------- */

#define CACHE_N 64
#define CACHE_MAX_BYTES (1536 * 1024)
#define PSRAM_HEADROOM (1024 * 1024) /* never cache into the last MB of PSRAM */
#define TILE_MAX_BYTES (192 * 1024)

typedef struct {
    uint64_t key; /* 0 = free */
    uint8_t *png;
    uint32_t len;
    uint32_t stamp;
} entry_t;

/* failed tiles: don't ask again for a minute */
#define FAIL_N 16
typedef struct {
    uint64_t key;
    int64_t until_us;
} fail_t;

/* ~2 KB of tables: kept in PSRAM, internal RAM is the scarce one here */
typedef struct {
    entry_t cache[CACHE_N];
    fail_t fail[FAIL_N];
    uint8_t dark_lut[256]; /* luminance curve of the dark style */
} tables_t;
static tables_t *T;
static size_t s_cache_bytes;
static uint32_t s_stamp;
static int s_fail_next;

static bool tables_ready(void)
{
    if (T) return true;
    auto *t = (tables_t *)heap_caps_calloc(1, sizeof(tables_t), MALLOC_CAP_SPIRAM);
    if (!t) return false;
    /* dark: cubic curve keeps land, roads and water apart (OSM land #f2efe9 ->
       ~84, white roads -> 100, water #aad3df -> ~53, black text -> 10) */
    for (int i = 0; i < 256; i++) {
        double v = i / 255.0;
        t->dark_lut[i] = (uint8_t)(10 + 90 * v * v * v + 0.5);
    }
    T = t;
    return true;
}

/* 403/429 from a tile server: back off 60 s, doubling to 30 min (like OWLOS) */
static int64_t s_backoff_until_us;
static int s_backoff_s;

static uint64_t make_key(int z, int x, int y)
{
    return 1ull << 63 | (uint64_t)z << 48 | (uint64_t)(uint32_t)x << 24 | (uint32_t)y;
}

static entry_t *cache_find(uint64_t key)
{
    for (auto &e : T->cache)
        if (e.key == key) {
            e.stamp = ++s_stamp;
            return &e;
        }
    return nullptr;
}

static void cache_drop(entry_t &e)
{
    free(e.png);
    s_cache_bytes -= e.len;
    e = {};
}

static entry_t *cache_oldest(void)
{
    entry_t *o = nullptr;
    for (auto &e : T->cache)
        if (e.key && (!o || e.stamp < o->stamp)) o = &e;
    return o;
}

/* Takes ownership of png (frees it if it can't be kept). */
static entry_t *cache_put(uint64_t key, uint8_t *png, uint32_t len)
{
    while (s_cache_bytes + len > CACHE_MAX_BYTES ||
           heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < PSRAM_HEADROOM) {
        entry_t *o = cache_oldest();
        if (!o) break;
        cache_drop(*o);
    }
    entry_t *slot = nullptr;
    for (auto &e : T->cache)
        if (!e.key) {
            slot = &e;
            break;
        }
    if (!slot) {
        slot = cache_oldest();
        if (slot) cache_drop(*slot);
    }
    if (!slot || heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < PSRAM_HEADROOM / 2) {
        free(png);
        return nullptr;
    }
    slot->key = key;
    slot->png = png;
    slot->len = len;
    slot->stamp = ++s_stamp;
    s_cache_bytes += len;
    return slot;
}

size_t maptiles_cache_bytes(void)
{
    return s_cache_bytes;
}

int maptiles_cache_count(void)
{
    int n = 0;
    if (!T) return 0;
    for (auto &e : T->cache) n += e.key != 0;
    return n;
}

void maptiles_cache_clear(void)
{
    if (!T) return;
    for (auto &e : T->cache)
        if (e.key) cache_drop(e);
    s_cache_bytes = 0;
}

int maptiles_backoff_s(void)
{
    int64_t left = s_backoff_until_us - esp_timer_get_time();
    return left > 0 ? (int)(left / 1000000) + 1 : 0;
}

static bool failed_recently(uint64_t key)
{
    int64_t now = esp_timer_get_time();
    for (auto &f : T->fail)
        if (f.key == key && f.until_us > now) return true;
    return false;
}

static void mark_failed(uint64_t key)
{
    T->fail[s_fail_next].key = key;
    T->fail[s_fail_next].until_us = esp_timer_get_time() + 60 * 1000000LL;
    s_fail_next = (s_fail_next + 1) % FAIL_N;
}

/* ---------------- SD card cache ---------------- */

static bool sd_ready(void)
{
    sd_status_t st;
    sdcard_status(&st);
    return st.mounted && !sdcard_busy();
}

static void sd_path(char *out, size_t n, int z, int x, int y)
{
    snprintf(out, n, SDCARD_MOUNT "/tiles/" SRC_KEY "/%d/%d/%d.png", z, x, y);
}

static void mkdirs_for(const char *path)
{
    char tmp[96];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = 0;
    for (char *p = tmp + strlen(SDCARD_MOUNT) + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(tmp, 0777); /* EEXIST is fine */
        *p = '/';
    }
}

/* Card I/O goes through the shared internal DMA buffer (see sdcard.h). */
static uint8_t *sd_read(const char *path, uint32_t *len_out)
{
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 64 || st.st_size > TILE_MAX_BYTES) return nullptr;
    if (!sdcard_io_lock(200)) return nullptr;
    uint8_t *out = nullptr;
    FILE *f = fopen(path, "rb");
    size_t iosz = 0;
    auto *io = (uint8_t *)sdcard_io_buf(&iosz);
    if (f && io) {
        out = (uint8_t *)heap_caps_malloc(st.st_size, MALLOC_CAP_SPIRAM);
        size_t got = 0;
        while (out && got < (size_t)st.st_size) {
            size_t want = (size_t)st.st_size - got;
            if (want > iosz) want = iosz;
            size_t n = fread(io, 1, want, f);
            if (n == 0) break;
            memcpy(out + got, io, n);
            got += n;
        }
        if (out && got != (size_t)st.st_size) {
            free(out);
            out = nullptr;
        }
    }
    if (f) fclose(f);
    sdcard_io_unlock();
    if (out) *len_out = (uint32_t)st.st_size;
    return out;
}

static void sd_write(const char *path, const uint8_t *data, uint32_t len)
{
    if (!sdcard_io_lock(200)) return;
    mkdirs_for(path);
    char tmp[112];
    snprintf(tmp, sizeof(tmp), "%s.part", path);
    FILE *f = fopen(tmp, "wb");
    size_t iosz = 0;
    auto *io = (uint8_t *)sdcard_io_buf(&iosz);
    bool ok = f && io;
    for (uint32_t done = 0; ok && done < len;) {
        size_t n = len - done > iosz ? iosz : len - done;
        memcpy(io, data + done, n);
        ok = fwrite(io, 1, n, f) == n;
        done += n;
    }
    if (f) fclose(f);
    /* rename last, so a half-written tile is never picked up */
    if (ok) {
        unlink(path);
        ok = rename(tmp, path) == 0;
    }
    if (!ok) unlink(tmp);
    sdcard_io_unlock();
}

/* ---------------- fetch ---------------- */

static entry_t *get_tile(https_conn_t *conn, int z, int x, int y, bool allow_download)
{
    uint64_t key = make_key(z, x, y);
    entry_t *e = cache_find(key);
    if (e) return e;
    if (failed_recently(key)) return nullptr;

    char path[96];
    bool sd = sd_ready();
    if (sd) {
        sd_path(path, sizeof(path), z, x, y);
        uint32_t len = 0;
        uint8_t *png = sd_read(path, &len);
        if (png) return cache_put(key, png, len);
    }

    if (!allow_download || !conn || maptiles_backoff_s() > 0) return nullptr;

    char url[128];
    const char *t = SRC_URL;
    /* expand {z}/{x}/{y} */
    char *o = url;
    for (const char *p = t; *p && o < url + sizeof(url) - 12;) {
        if (!strncmp(p, "{z}", 3)) { o += sprintf(o, "%d", z); p += 3; }
        else if (!strncmp(p, "{x}", 3)) { o += sprintf(o, "%d", x); p += 3; }
        else if (!strncmp(p, "{y}", 3)) { o += sprintf(o, "%d", y); p += 3; }
        else *o++ = *p++;
    }
    *o = 0;

    https_resp_t r;
    bool ok = https_request(conn, url, nullptr, "Accept", "image/png", TILE_MAX_BYTES, &r);
    if (!ok || r.status != 200 || r.truncated || r.len < 64 || memcmp(r.body, "\x89PNG", 4) != 0) {
        if (ok && (r.status == 403 || r.status == 429)) {
            s_backoff_s = s_backoff_s ? s_backoff_s * 2 : 60;
            if (s_backoff_s > 1800) s_backoff_s = 1800;
            if (r.retry_after_s > s_backoff_s) s_backoff_s = r.retry_after_s;
            s_backoff_until_us = esp_timer_get_time() + (int64_t)s_backoff_s * 1000000;
            ESP_LOGW(TAG, "tile server said %d, backing off %d s", r.status, s_backoff_s);
        } else {
            ESP_LOGW(TAG, "tile %d/%d/%d: status %d len %u", z, x, y, r.status, (unsigned)r.len);
        }
        free(r.body);
        mark_failed(key);
        return nullptr;
    }
    s_backoff_s = 0;
    if (sd) sd_write(path, (const uint8_t *)r.body, (uint32_t)r.len);
    return cache_put(key, (uint8_t *)r.body, (uint32_t)r.len);
}

/* ---------------- render ---------------- */

/* one tile pixel in the chosen style's colours */
static inline uint16_t styled(int style, int r, int g, int b)
{
    if (style == MAP_STYLE_OSM) return map_rgb565(r, g, b);
    int y = (77 * r + 150 * g + 29 * b) >> 8;
    if (style == MAP_STYLE_DARK) {
        /* half desaturated, then scaled down to the curve's luminance, a hint of blue */
        int l = T->dark_lut[y], k = y ? y : 1;
        int rr = (y + r) / 2 * l / k, gg = (y + g) / 2 * l / k, bb = (y + b) / 2 * l / k + 4;
        return map_rgb565(rr > 255 ? 255 : rr, gg > 255 ? 255 : gg, bb > 255 ? 255 : bb);
    }
    /* light: mostly grey, lifted a quarter of the way to white */
    int rr = (3 * y + 2 * r) / 5, gg = (3 * y + 2 * g) / 5, bb = (3 * y + 2 * b) / 5;
    return map_rgb565(255 - (255 - rr) * 3 / 4, 255 - (255 - gg) * 3 / 4, 255 - (255 - bb) * 3 / 4);
}

static void fill(uint16_t *dst, int n, uint16_t c)
{
    for (int i = 0; i < n; i++) dst[i] = c;
}

int maptiles_render(https_conn_t *conn, uint16_t *dst, int w, int h, double ox, double oy, int z, int style,
                    uint16_t bg, bool allow_download)
{
    fill(dst, w * h, bg);
    if (style < 0 || style >= MAP_STYLE_NONE) return 0;
    if (!tables_ready()) return 1;

    const int tiles = 1 << z;
    int ix0 = (int)floor(ox), iy0 = (int)floor(oy);
    int tx0 = (int)floor(ox / MAP_TILE), ty0 = (int)floor(oy / MAP_TILE);
    int tx1 = (int)floor((ox + w - 1) / MAP_TILE), ty1 = (int)floor((oy + h - 1) / MAP_TILE);
    int missing = 0;

    for (int ty = ty0; ty <= ty1; ty++) {
        if (ty < 0 || ty >= tiles) continue;
        for (int tx = tx0; tx <= tx1; tx++) {
            int wx = ((tx % tiles) + tiles) % tiles; /* wrap around the antimeridian */
            entry_t *e = get_tile(conn, z, wx, ty, allow_download);
            if (!e) {
                missing++;
                continue;
            }
            /* LVGL's copy of lodepng is patched: the "image" it hands back is an
               lv_draw_buf_t (allocated with LVGL's image handlers), and the pixels
               are its ->data, packed RGB888 here (3 bytes a pixel, no row padding) */
            unsigned char *out = nullptr;
            unsigned tw = 0, th = 0;
            unsigned err = lodepng_decode24(&out, &tw, &th, e->png, e->len);
            auto *db = (lv_draw_buf_t *)out;
            if (err || !db || !db->data || tw != MAP_TILE || th != MAP_TILE ||
                db->data_size < (uint32_t)MAP_TILE * MAP_TILE * 3) {
                /* lodepng's small blocks (< 512 B) come from internal RAM, the big ones from PSRAM */
                ESP_LOGW(TAG, "decode %d/%d/%d: %s (internal %u KB free, PSRAM %u KB free)", z, wx, ty,
                         err ? lodepng_error_text(err) : "bad size",
                         (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                         (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
                if (db) lv_draw_buf_destroy(db);
                /* an allocation failure says nothing about the bytes: keep them */
                if (err && err != 83)
                    for (auto &c : T->cache)
                        if (&c == e) cache_drop(c);
                missing++;
                continue;
            }
            const unsigned char *rgb = db->data;
            /* tile's top-left in frame coordinates */
            int fx = tx * MAP_TILE - ix0, fy = ty * MAP_TILE - iy0;
            int sx0 = fx < 0 ? -fx : 0, sy0 = fy < 0 ? -fy : 0;
            int sx1 = fx + MAP_TILE > w ? w - fx : MAP_TILE;
            int sy1 = fy + MAP_TILE > h ? h - fy : MAP_TILE;
            for (int sy = sy0; sy < sy1; sy++) {
                const unsigned char *s = rgb + ((size_t)sy * MAP_TILE + sx0) * 3;
                uint16_t *d = dst + (size_t)(fy + sy) * w + fx + sx0;
                for (int sx = sx0; sx < sx1; sx++, s += 3) *d++ = styled(style, s[0], s[1], s[2]);
            }
            lv_draw_buf_destroy(db);
        }
    }
    return missing;
}
