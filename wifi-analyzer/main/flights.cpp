#include "flights.h"
#include "units.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "app_settings.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "acinfo.h"
#include "maptiles.h"
#include "net_https.h"
#include "resman.h"
#include "sats.h"
#include "wifi_mgr.h"

static const char *TAG = "flights";

#define TASK_STACK 12288
#define PARSE_MAX 600                 /* aircraft parsed from one response */
#define BODY_MAX (1024 * 1024)        /* adsb.lol answer cap (250 nm over Europe ~ 0.5 MB) */
#define WEB_FRESH_US (60 * 1000000LL) /* a web poll keeps the feed alive this long */
#define IDLE_CLOSE_US (40 * 1000000LL)/* drop idle TLS sessions (frees ~40 KB PSRAM) */
#define NEED_INTERNAL_FREE (7 * 1024) /* sockets, small TLS/AES bounce buffers */
#define NEED_INTERNAL_BLOCK (3 * 1024)
#define NEED_PSRAM (1536 * 1024)      /* frames + response + TLS + tile cache headroom */

/* ---------------- state ---------------- */

/* Static mutex: the menu tile asks for the status while the boot is at its
   lowest internal RAM, so creating it must not need the heap. */
static StaticSemaphore_t s_lock_buf;
static SemaphoreHandle_t s_lock;
static std::atomic<uint8_t> s_init; /* 0 not yet, 1 in progress, 2 done */
static TaskHandle_t s_task;
static volatile bool s_stop;
static volatile bool s_running;

static EXT_RAM_BSS_ATTR flights_status_t s_st; /* guarded by s_lock */
static flight_t *s_list;         /* FL_MAX, PSRAM, guarded by s_lock */
static int s_count;
static int64_t s_fetched_us;
static int64_t s_quota_reset_at_us; /* esp_timer time the adsb.lol window resets */

/* requests from the UI / web (plain flags, read by the worker) */
static volatile bool s_locate_req, s_refresh_req, s_loc_dirty;
static volatile bool s_ui_on;
static volatile int s_ui_radius = 40, s_web_radius = 40;
static double s_ui_lat = NAN, s_ui_lon = NAN, s_web_lat = NAN, s_web_lon = NAN; /* view centres, s_lock */
static volatile int64_t s_web_last_us;

/* map frames: two RGB565 buffers, allocated once and kept (the LVGL image may
   still point at one, so they are never freed while the firmware runs) */
static uint16_t *s_frame[2];
static size_t s_frame_px;
static int s_front = -1;
static fl_frame_t s_meta;        /* of s_frame[s_front] */
static uint32_t s_ui_seen_gen;   /* last gen the screen switched to */
static struct {
    int z, style, w, h;
    uint16_t bg;
    double clat, clon; /* NAN = your location */
    bool valid;
} s_want;

static void lock(void) { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

static void set_msg(bool bad, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_msg(bool bad, const char *fmt, ...)
{
    char m[sizeof(s_st.msg)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    lock();
    memcpy(s_st.msg, m, sizeof(m));
    s_st.msg_bad = bad;
    unlock();
}

static void wake(void)
{
    if (s_task) xTaskNotifyGive(s_task);
}

void flights_kick(void) { wake(); }

/* ---------------- geometry ---------------- */

float fl_distance_km(double lat1, double lon1, double lat2, double lon2)
{
    const double R = 6371.0088, d2r = M_PI / 180.0;
    double dlat = (lat2 - lat1) * d2r, dlon = (lon2 - lon1) * d2r;
    double a = sin(dlat / 2) * sin(dlat / 2) + cos(lat1 * d2r) * cos(lat2 * d2r) * sin(dlon / 2) * sin(dlon / 2);
    return (float)(2 * R * atan2(sqrt(a), sqrt(1 - a)));
}

float fl_bearing_deg(double lat1, double lon1, double lat2, double lon2)
{
    const double d2r = M_PI / 180.0;
    double y = sin((lon2 - lon1) * d2r) * cos(lat2 * d2r);
    double x = cos(lat1 * d2r) * sin(lat2 * d2r) - sin(lat1 * d2r) * cos(lat2 * d2r) * cos((lon2 - lon1) * d2r);
    double b = atan2(y, x) / d2r;
    return (float)(b < 0 ? b + 360 : b);
}

/* Straight-and-level extrapolation in a local flat frame around home (km).
   Good to well under 1 % inside the 250 nm the API returns. */
static void predict(flight_t &f, double lat0, double lon0)
{
    f.dist_km = fl_distance_km(lat0, lon0, f.lat, f.lon);
    f.brg = fl_bearing_deg(lat0, lon0, f.lat, f.lon);
    f.cpa_km = f.dist_km;
    f.cpa_s = -1;
    f.cpa_brg = f.brg;
    if (f.ground || !f.has_track || f.gs_kt < 30) return;

    const double kx = cos(lat0 * M_PI / 180.0) * 111.320, ky = 110.574;
    double v = f.gs_kt * 1.852 / 3600.0; /* km/s */
    double vx = v * sin(f.track * M_PI / 180.0), vy = v * cos(f.track * M_PI / 180.0);
    /* position "now" = reported position moved forward by its age */
    double px = (f.lon - lon0) * kx + vx * f.age_s, py = (f.lat - lat0) * ky + vy * f.age_s;
    double t = -(px * vx + py * vy) / (vx * vx + vy * vy);
    if (t <= 0) return; /* already past its closest point */
    double cx = px + vx * t, cy = py + vy * t;
    f.cpa_km = (float)sqrt(cx * cx + cy * cy);
    f.cpa_s = (float)t;
    double b = atan2(cx, cy) * 180.0 / M_PI;
    f.cpa_brg = (float)(b < 0 ? b + 360 : b);
}

/* ---------------- minimal JSON scanner ---------------- */
/* The adsb.lol answer can be half a megabyte; cJSON would need several MB of
   nodes for it. This walks the text once and keeps only the fields we use. */

struct Js {
    const char *p, *e;
};

static void ws(Js &j)
{
    while (j.p < j.e && (unsigned char)*j.p <= ' ') j.p++;
}

static bool jstr(Js &j, char *out, size_t cap)
{
    ws(j);
    if (j.p >= j.e || *j.p != '"') return false;
    j.p++;
    size_t k = 0;
    while (j.p < j.e && *j.p != '"') {
        char c = *j.p++;
        if (c == '\\' && j.p < j.e) {
            char x = *j.p++;
            if (x == 'u') {
                j.p += std::min<ptrdiff_t>(4, j.e - j.p);
                c = '?';
            } else {
                c = x == 'n' ? ' ' : x == 't' ? ' ' : x;
            }
        }
        if (out && k + 1 < cap) out[k++] = c;
    }
    if (j.p >= j.e) return false;
    j.p++;
    if (out && cap) out[k] = 0;
    return true;
}

static bool jskip(Js &j, int depth = 0)
{
    ws(j);
    if (j.p >= j.e || depth > 24) return false;
    char c = *j.p;
    if (c == '"') return jstr(j, nullptr, 0);
    if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        j.p++;
        ws(j);
        if (j.p < j.e && *j.p == close) {
            j.p++;
            return true;
        }
        while (j.p < j.e) {
            if (c == '{') {
                if (!jstr(j, nullptr, 0)) return false;
                ws(j);
                if (j.p >= j.e || *j.p != ':') return false;
                j.p++;
            }
            if (!jskip(j, depth + 1)) return false;
            ws(j);
            if (j.p < j.e && *j.p == ',') {
                j.p++;
                continue;
            }
            if (j.p < j.e && *j.p == close) {
                j.p++;
                return true;
            }
            return false;
        }
        return false;
    }
    while (j.p < j.e && *j.p != ',' && *j.p != '}' && *j.p != ']' && (unsigned char)*j.p > ' ') j.p++;
    return true;
}

/* number value; false (and the value skipped) for strings/null/objects */
static bool jnum(Js &j, double *v)
{
    ws(j);
    if (j.p < j.e && (*j.p == '-' || (*j.p >= '0' && *j.p <= '9'))) {
        char *end = nullptr;
        *v = strtod(j.p, &end); /* the body is NUL-terminated */
        if (end && end > j.p && end <= j.e) {
            j.p = end;
            return true;
        }
    }
    jskip(j);
    return false;
}

static void rtrim(char *s)
{
    size_t n = strlen(s);
    while (n && s[n - 1] == ' ') s[--n] = 0;
}

/* Parses one aircraft object; returns false on malformed/truncated input. */
static bool parse_aircraft(Js &j, flight_t &f, bool *has_pos)
{
    memset(&f, 0, sizeof(f));
    f.alt_ft = FL_ALT_NONE;
    *has_pos = false;
    bool have_lat = false, have_lon = false;
    double alt_geom = NAN, heading = NAN;
    ws(j);
    if (j.p >= j.e || *j.p != '{') return false;
    j.p++;
    for (;;) {
        ws(j);
        if (j.p < j.e && *j.p == '}') {
            j.p++;
            break;
        }
        char key[20];
        if (!jstr(j, key, sizeof(key))) return false;
        ws(j);
        if (j.p >= j.e || *j.p != ':') return false;
        j.p++;
        double v;
        char s[24];
        if (!strcmp(key, "hex")) {
            if (!jstr(j, s, sizeof(s))) return false;
            f.icao = (uint32_t)strtoul(s[0] == '~' ? s + 1 : s, nullptr, 16);
        } else if (!strcmp(key, "flight")) {
            if (!jstr(j, f.flight, sizeof(f.flight))) return false;
            rtrim(f.flight);
        } else if (!strcmp(key, "r")) {
            if (!jstr(j, f.reg, sizeof(f.reg))) return false;
        } else if (!strcmp(key, "t")) {
            if (!jstr(j, f.type, sizeof(f.type))) return false;
        } else if (!strcmp(key, "squawk")) {
            if (!jstr(j, f.squawk, sizeof(f.squawk))) return false;
        } else if (!strcmp(key, "category")) {
            if (!jstr(j, f.cat, sizeof(f.cat))) return false;
        } else if (!strcmp(key, "type")) {
            if (!jstr(j, s, sizeof(s))) return false;
            f.mlat = !strncmp(s, "mlat", 4);
        } else if (!strcmp(key, "emergency")) {
            if (!jstr(j, s, sizeof(s))) return false;
            f.emergency = s[0] && strcmp(s, "none") != 0;
        } else if (!strcmp(key, "alt_baro")) {
            ws(j);
            if (j.p < j.e && *j.p == '"') {
                if (!jstr(j, s, sizeof(s))) return false;
                f.ground = !strcmp(s, "ground");
            } else if (jnum(j, &v)) {
                f.alt_ft = (int32_t)v;
            }
        } else if (!strcmp(key, "alt_geom")) {
            if (jnum(j, &v)) alt_geom = v;
        } else if (!strcmp(key, "gs")) {
            if (jnum(j, &v)) f.gs_kt = (float)v;
        } else if (!strcmp(key, "track")) {
            if (jnum(j, &v)) {
                f.track = (float)v;
                f.has_track = true;
            }
        } else if (!strcmp(key, "track_rate")) {
            if (jnum(j, &v)) f.trk_rate = (float)v;
        } else if (!strcmp(key, "true_heading")) {
            if (jnum(j, &v)) heading = v;
        } else if (!strcmp(key, "baro_rate") || !strcmp(key, "geom_rate")) {
            if (jnum(j, &v) && (key[0] == 'b' || f.vrate_fpm == 0)) f.vrate_fpm = (float)v;
        } else if (!strcmp(key, "lat")) {
            have_lat = jnum(j, &v);
            if (have_lat) f.lat = (float)v;
        } else if (!strcmp(key, "lon")) {
            have_lon = jnum(j, &v);
            if (have_lon) f.lon = (float)v;
        } else if (!strcmp(key, "seen_pos")) {
            if (jnum(j, &v)) f.age_s = (float)v;
        } else {
            if (!jskip(j)) return false;
        }
        ws(j);
        if (j.p < j.e && *j.p == ',') {
            j.p++;
            continue;
        }
        if (j.p < j.e && *j.p == '}') {
            j.p++;
            break;
        }
        return false;
    }
    if (f.alt_ft == FL_ALT_NONE && !f.ground && !std::isnan(alt_geom)) f.alt_ft = (int32_t)alt_geom;
    if (!f.has_track && !std::isnan(heading)) {
        f.track = (float)heading;
        f.has_track = true;
    }
    *has_pos = have_lat && have_lon;
    return true;
}

/* Walks {"ac":[...], "msg":..., "total":...}. Returns aircraft with a position. */
static int parse_response(const char *body, size_t len, flight_t *out, int max, int *total, char *msg, size_t msgn)
{
    Js j{body, body + len};
    int n = 0;
    *total = 0;
    if (msg && msgn) msg[0] = 0;
    ws(j);
    if (j.p >= j.e || *j.p != '{') return 0;
    j.p++;
    for (;;) {
        ws(j);
        if (j.p >= j.e || *j.p == '}') break;
        char key[16];
        if (!jstr(j, key, sizeof(key))) break;
        ws(j);
        if (j.p >= j.e || *j.p != ':') break;
        j.p++;
        if (!strcmp(key, "ac")) {
            ws(j);
            if (j.p >= j.e || *j.p != '[') break;
            j.p++;
            for (;;) {
                ws(j);
                if (j.p < j.e && *j.p == ']') {
                    j.p++;
                    break;
                }
                flight_t f;
                bool pos = false;
                if (!parse_aircraft(j, f, &pos)) return n; /* truncated: keep what we have */
                (*total)++;
                if (pos && n < max) out[n++] = f;
                ws(j);
                if (j.p < j.e && *j.p == ',') j.p++;
            }
        } else if (!strcmp(key, "msg")) {
            if (!jstr(j, msg, msgn)) break;
        } else if (!jskip(j)) {
            break;
        }
        ws(j);
        if (j.p < j.e && *j.p == ',') j.p++;
    }
    return n;
}

/* ---------------- location ---------------- */

/* value after "key": in a small JSON body (beaconDB / ipwho.is answers) */
static bool find_num(const char *body, const char *key, double *v)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    char *end = nullptr;
    *v = strtod(p + 1, &end);
    return end && end != p + 1;
}

static bool find_str(const char *body, const char *key, char *out, size_t n)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    Js j{p + 1, p + 1 + strlen(p + 1)};
    return jstr(j, out, n);
}

/* true when "key": is followed by the literal true (any spacing) */
static bool find_true(const char *body, const char *key)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return !strncmp(p, "true", 4);
}

static void set_location(double lat, double lon, float acc, int src, const char *city, const char *ssid)
{
    lock();
    s_st.have_loc = true;
    s_st.lat = lat;
    s_st.lon = lon;
    s_st.acc_m = acc;
    s_st.src = (uint8_t)src;
    strlcpy(s_st.city, city ? city : "", sizeof(s_st.city));
    s_st.city[sizeof(s_st.city) - 1] = 0;
    unlock();
    if (src != FL_LOC_MANUAL) {
        strlcpy(g_settings.fl_loc_ssid, ssid ? ssid : "", sizeof(g_settings.fl_loc_ssid));
    }
    s_loc_dirty = true;
    /* new centre: the list is stale (the map follows by itself, its origin is
       derived from the location) */
    s_refresh_req = true;
}

static bool locate(https_conn_t *conn)
{
    lock();
    s_st.locating = true;
    unlock();
    set_msg(false, "Locating via nearby Wi-Fi (beaconDB)...");

    wifi_conn_info_t ci = {};
    wifi_mgr_conn_info(&ci);

    /* need a few BSSIDs: scan if the list is thin */
    auto *aps = (wifi_ap_record_t *)heap_caps_malloc(sizeof(wifi_ap_record_t) * WIFI_MAX_APS, MALLOC_CAP_SPIRAM);
    int n = aps ? wifi_mgr_get_aps(aps, WIFI_MAX_APS) : 0;
    if (aps && n < 3 && !wifi_mgr_scanning()) {
        uint32_t gen = wifi_mgr_scan_gen();
        if (wifi_mgr_scan_start()) {
            for (int i = 0; i < 100 && wifi_mgr_scan_gen() == gen && !s_stop; i++) vTaskDelay(pdMS_TO_TICKS(100));
            n = wifi_mgr_get_aps(aps, WIFI_MAX_APS);
        }
    }

    /* MLS/Ichnaea request; hidden and "_nomap" networks must not be sent */
    char *req = (char *)heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    int used = 0;
    if (req) {
        int k = snprintf(req, 2048, "{\"considerIp\":true,\"wifiAccessPoints\":[");
        for (int i = 0; i < n && used < 16 && k < 1900; i++) {
            const wifi_ap_record_t &a = aps[i];
            const char *ssid = (const char *)a.ssid;
            size_t sl = strlen(ssid);
            if (sl == 0 || (sl >= 6 && !strcmp(ssid + sl - 6, "_nomap"))) continue;
            k += snprintf(req + k, 2048 - k,
                          "%s{\"macAddress\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"signalStrength\":%d,\"channel\":%d}",
                          used ? "," : "", a.bssid[0], a.bssid[1], a.bssid[2], a.bssid[3], a.bssid[4], a.bssid[5],
                          a.rssi, a.primary);
            used++;
        }
        snprintf(req + k, 2048 - k, "]}");
    }
    free(aps);

    bool ok = false;
    /* beaconDB's own IP guess (sent when none of the access points is in its
       database yet): coarse, kept only as the last resort */
    bool have_ipf = false;
    double ipf_lat = 0, ipf_lon = 0, ipf_acc = 0;
    https_resp_t r = {};
    if (req && https_request(conn, "https://api.beacondb.net/v1/geolocate", req, nullptr, nullptr, 4096, &r) &&
        r.status == 200 && r.body) {
        double lat, lon, acc = 0;
        char fb[8] = "";
        if (find_num(r.body, "lat", &lat) && find_num(r.body, "lng", &lon)) {
            find_num(r.body, "accuracy", &acc);
            find_str(r.body, "fallback", fb, sizeof(fb));
            if (fb[0] == 0 && used >= 2) {
                set_location(lat, lon, (float)acc, FL_LOC_WIFI, "", ci.ssid);
                set_msg(false, "Located by Wi-Fi (+/-%.0f %s)", acc >= 2000 ? acc / 1000 : acc,
                        acc >= 2000 ? "km" : "m");
                ok = true;
            } else {
                have_ipf = true;
                ipf_lat = lat;
                ipf_lon = lon;
                ipf_acc = acc;
                ESP_LOGI(TAG, "beaconDB knows none of the %d access points, trying IP geolocation", used);
            }
        }
    } else {
        ESP_LOGW(TAG, "beaconDB: status %d", r.status);
    }
    free(r.body);
    free(req);

    if (!ok) {
        /* IP geolocation: city level, usually the ISP's city */
        https_resp_t q = {};
        if (https_request(conn, "https://ipwho.is/?fields=success,latitude,longitude,city", nullptr, nullptr, nullptr,
                          4096, &q) &&
            q.status == 200 && q.body && find_true(q.body, "success")) {
            double lat, lon;
            char city[32] = "";
            if (find_num(q.body, "latitude", &lat) && find_num(q.body, "longitude", &lon)) {
                find_str(q.body, "city", city, sizeof(city));
                set_location(lat, lon, 10000, FL_LOC_IP, city, ci.ssid);
                set_msg(false, "Wi-Fi not in beaconDB yet, located by IP (%s) - set it by hand for accuracy",
                        city[0] ? city : "city level");
                ok = true;
            }
        } else {
            ESP_LOGW(TAG, "ipwho.is: status %d", q.status);
        }
        free(q.body);
    }
    if (!ok && have_ipf) {
        set_location(ipf_lat, ipf_lon, (float)ipf_acc, FL_LOC_IP, "", ci.ssid);
        char ad[16];
        u_dist(ad, sizeof(ad), ipf_acc / 1000, 0);
        set_msg(false, "Rough position by IP (+/-%s) - set it by hand for accuracy", ad);
        ok = true;
    }
    if (!ok) set_msg(true, "Could not estimate the location - set it by hand in Settings");
    lock();
    s_st.locating = false;
    unlock();
    return ok;
}

/* ---------------- adsb.lol ---------------- */

static int cmp_dist(const void *a, const void *b)
{
    float da = ((const flight_t *)a)->dist_km, db = ((const flight_t *)b)->dist_km;
    return da < db ? -1 : da > db;
}

/* returns seconds until the next query */
static int fetch_aircraft(https_conn_t *conn, double qlat, double qlon, int radius_nm)
{
    flights_status_t st;
    flights_status(&st);
    int interval = g_settings.fl_interval_s < 5 ? 5 : g_settings.fl_interval_s;
    /* stretch the period when the daily quota runs low */
    if (st.quota_left >= 0 && st.quota_left < 10) interval = std::max(interval, 300);
    else if (st.quota_left >= 0 && st.quota_left < 60) interval = std::max(interval, 60);

    size_t psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    if (psram < 512 * 1024) {
        set_msg(true, "Out of PSRAM (%u KB free) - stop the sniffer or other features", (unsigned)(psram / 1024));
        return interval;
    }
    size_t max_body = std::min<size_t>(BODY_MAX, psram - 384 * 1024);

    char url[96];
    /* home rounded to ~1 km: enough for a 5+ nm query, and less precise data leaves the board */
    snprintf(url, sizeof(url), "https://api.adsb.lol/v2/point/%.2f/%.2f/%d", qlat, qlon, radius_nm);
    lock();
    s_st.fetching = true;
    unlock();

    https_resp_t r;
    bool ok = https_request(conn, url, nullptr, "x-api-key", g_settings.fl_key, max_body, &r);
    lock();
    s_st.fetching = false;
    if (r.rl_remaining >= 0) s_st.quota_left = r.rl_remaining;
    if (r.rl_reset_s >= 0) s_quota_reset_at_us = esp_timer_get_time() + (int64_t)r.rl_reset_s * 1000000;
    unlock();

    if (!ok) {
        free(r.body);
        set_msg(true, "adsb.lol unreachable (network/TLS) - retrying");
        return std::min(interval, 30);
    }
    if (r.status == 429) {
        free(r.body);
        int wait = r.retry_after_s > 0 ? r.retry_after_s : 600;
        lock();
        s_st.quota_left = 0;
        unlock();
        set_msg(true, "adsb.lol quota used up - next try in %d min (an API key raises the limit)", (wait + 59) / 60);
        return std::max(wait, 60);
    }
    if (r.status == 401 || r.status == 403) {
        free(r.body);
        set_msg(true, "adsb.lol refused the request (%d) - check the API key", r.status);
        return 300;
    }
    if (r.status != 200 || !r.body) {
        free(r.body);
        set_msg(true, "adsb.lol answered HTTP %d - retrying", r.status);
        return std::max(interval, 30);
    }

    auto *tmp = (flight_t *)heap_caps_malloc(sizeof(flight_t) * PARSE_MAX, MALLOC_CAP_SPIRAM);
    if (!tmp) {
        free(r.body);
        set_msg(true, "Out of PSRAM parsing the answer");
        return interval;
    }
    int total = 0;
    char amsg[48];
    int n = parse_response(r.body, r.len, tmp, PARSE_MAX, &total, amsg, sizeof(amsg));
    bool truncated = r.truncated;
    free(r.body);

    /* keep the FL_MAX nearest to the middle of the view(s), then measure
       everything (distance, closest approach) from your location */
    for (int i = 0; i < n; i++) tmp[i].dist_km = fl_distance_km(qlat, qlon, tmp[i].lat, tmp[i].lon);
    qsort(tmp, n, sizeof(flight_t), cmp_dist);
    int keep = std::min(n, FL_MAX);
    for (int i = 0; i < keep; i++) predict(tmp[i], st.lat, st.lon);
    qsort(tmp, keep, sizeof(flight_t), cmp_dist);

    lock();
    memcpy(s_list, tmp, sizeof(flight_t) * keep);
    s_count = keep;
    s_fetched_us = esp_timer_get_time();
    s_st.count = keep;
    s_st.total = total;
    s_st.radius_nm = radius_nm;
    s_st.q_lat = qlat;
    s_st.q_lon = qlon;
    s_st.updated_us = s_fetched_us;
    s_st.interval_s = interval;
    unlock();
    free(tmp);

    if (truncated) set_msg(true, "%d aircraft (answer cut at %u KB - zoom in)", keep, (unsigned)(max_body / 1024));
    else if (amsg[0] && strcmp(amsg, "No error") != 0) set_msg(true, "adsb.lol: %s", amsg);
    else {
        char rd[16];
        u_dist(rd, sizeof(rd), radius_nm * 1.852, 0);
        set_msg(false, "%d aircraft within %s", keep, rd);
    }
    return interval;
}

/* ---------------- map frames ---------------- */

static bool frame_wanted(fl_frame_t *meta_out, uint16_t *bg)
{
    lock();
    bool ok = s_want.valid && s_st.have_loc;
    if (ok) {
        double ox, oy;
        bool home = std::isnan(s_want.clat);
        map_world_px(home ? s_st.lat : s_want.clat, home ? s_st.lon : s_want.clon, s_want.z, &ox, &oy);
        meta_out->w = s_want.w;
        meta_out->h = s_want.h;
        meta_out->z = s_want.z;
        meta_out->style = s_want.style;
        meta_out->ox = floor(ox) - s_want.w / 2;
        meta_out->oy = floor(oy) - s_want.h / 2;
        *bg = s_want.bg;
    }
    unlock();
    return ok;
}

static bool same_view(const fl_frame_t &a, const fl_frame_t &b)
{
    return a.w == b.w && a.h == b.h && a.z == b.z && a.style == b.style && a.ox == b.ox && a.oy == b.oy;
}

/* Renders when the wanted view differs from the shown one, or tiles were
   missing. Returns true if it rendered (and so used the tile connection). */
static bool maybe_render(https_conn_t *conn, int64_t *last_try_us)
{
    fl_frame_t want = {};
    uint16_t bg = 0;
    if (!frame_wanted(&want, &bg)) return false;
    if ((size_t)want.w * want.h > s_frame_px) return false;

    lock();
    bool shown_ok = s_front >= 0 && same_view(s_meta, want) && s_meta.missing == 0;
    bool retry_due = s_front >= 0 && same_view(s_meta, want) && s_meta.missing > 0 &&
                     esp_timer_get_time() - *last_try_us > 15 * 1000000LL;
    bool back_free = s_ui_seen_gen == s_meta.gen; /* the screen moved to the front buffer */
    int back = s_front < 0 ? 0 : 1 - s_front;
    unlock();
    if (shown_ok || !back_free) return false;
    if (s_front >= 0 && same_view(s_meta, want) && !retry_due) return false;

    lock();
    s_st.rendering = true;
    unlock();
    *last_try_us = esp_timer_get_time();
    int missing = maptiles_render(conn, s_frame[back], want.w, want.h, want.ox, want.oy, want.z, want.style, bg,
                                  maptiles_backoff_s() == 0);
    lock();
    want.missing = missing;
    want.gen = s_meta.gen + 1;
    s_meta = want;
    s_front = back;
    s_st.rendering = false;
    unlock();
    return true;
}

/* ---------------- worker ---------------- */

static bool online_now(char *ssid, size_t n)
{
    wifi_conn_info_t ci;
    if (wifi_mgr_state() != WIFI_ST_CONNECTED || !wifi_mgr_conn_info(&ci) || ci.ip.ip.addr == 0) return false;
    if (ssid) {
        strlcpy(ssid, ci.ssid, n);
    }
    return true;
}

/* One query for whoever is watching: the circle that holds the device view
   and the web view (each a centre plus the radius that fills it). */
static void query_circle(bool ui_on, bool web_on, double home_lat, double home_lon, double *qlat, double *qlon,
                         int *radius_nm)
{
    struct C {
        double lat, lon, r;
    } c[2];
    int n = 0;
    lock();
    if (ui_on)
        c[n++] = {std::isnan(s_ui_lat) ? home_lat : s_ui_lat, std::isnan(s_ui_lat) ? home_lon : s_ui_lon,
                  s_ui_radius * 1.852};
    if (web_on)
        c[n++] = {std::isnan(s_web_lat) ? home_lat : s_web_lat, std::isnan(s_web_lat) ? home_lon : s_web_lon,
                  s_web_radius * 1.852};
    unlock();
    C q = n ? c[0] : C{home_lat, home_lon, 40 * 1.852};
    if (n == 2) {
        double d = fl_distance_km(c[0].lat, c[0].lon, c[1].lat, c[1].lon);
        if (d + c[1].r <= c[0].r) {
            q = c[0];
        } else if (d + c[0].r <= c[1].r) {
            q = c[1];
        } else {
            /* smallest circle around both: its centre lies on the line between them */
            double R = (d + c[0].r + c[1].r) / 2, k = (R - c[0].r) / d;
            double dlon = c[1].lon - c[0].lon;
            if (dlon > 180) dlon -= 360;
            if (dlon < -180) dlon += 360;
            q = {c[0].lat + (c[1].lat - c[0].lat) * k, c[0].lon + dlon * k, R};
            if (q.r > FL_RADIUS_MAX_NM * 1.852) q = c[0]; /* too far apart: the display wins */
        }
    }
    *qlat = q.lat;
    *qlon = q.lon;
    *radius_nm = std::clamp((int)ceil(q.r / 1.852), 5, FL_RADIUS_MAX_NM);
}

static void worker(void *)
{
    https_conn_t *api = https_conn_new();   /* adsb.lol + geolocation */
    https_conn_t *tiles = https_conn_new(); /* tile server */
    https_conn_t *info = https_conn_new();  /* adsbdb / Wikipedia for the info screens */
    int64_t next_fetch = 0, last_api_use = 0, last_tile_use = 0, last_render_try = 0, last_info_use = 0;
    bool upgrade_tried = false; /* a saved IP-level position is re-tried once per run */

    while (!s_stop && api && tiles && info) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
        if (s_stop) break;
        int64_t now = esp_timer_get_time();

        char ssid[33] = "";
        bool online = online_now(ssid, sizeof(ssid));
        bool web_on = s_web_last_us && now - s_web_last_us < WEB_FRESH_US;
        bool watching = s_ui_on || web_on;
        lock();
        s_st.online = online;
        bool have_loc = s_st.have_loc;
        double home_lat = s_st.lat, home_lon = s_st.lon;
        int src = s_st.src;
        s_st.next_fetch_s = next_fetch > now ? (int)((next_fetch - now) / 1000000) : 0;
        unlock();

        /* satellites: positions and passes are computed on the board, only the
           orbits come from the network (twice a day) */
        if (sats_service(api, online, have_loc, home_lat, home_lon)) last_api_use = esp_timer_get_time();

        if (!online) {
            if (watching) set_msg(true, "Connect to Wi-Fi with internet access");
            continue;
        }

        /* "what is that?" lookups from the info screens (adsbdb, Wikipedia) */
        if (acinfo_service(info)) last_info_use = esp_timer_get_time();

        /* auto location: first run, on request, or after moving to another network */
        bool moved = have_loc && src != FL_LOC_MANUAL && ssid[0] && g_settings.fl_loc_ssid[0] &&
                     strcmp(ssid, g_settings.fl_loc_ssid) != 0;
        bool upgrade = have_loc && src == FL_LOC_IP && !upgrade_tried;
        if (watching && (s_locate_req || !have_loc || moved || upgrade)) {
            s_locate_req = false;
            upgrade_tried = true;
            locate(api);
            last_api_use = esp_timer_get_time();
            lock();
            have_loc = s_st.have_loc;
            unlock();
            if (have_loc) next_fetch = 0;
        }

        if (watching && have_loc && (s_refresh_req || now >= next_fetch)) {
            s_refresh_req = false;
            lock();
            home_lat = s_st.lat; /* locate() may just have moved it */
            home_lon = s_st.lon;
            unlock();
            double qlat, qlon;
            int r;
            query_circle(s_ui_on, web_on, home_lat, home_lon, &qlat, &qlon, &r);
            int wait = fetch_aircraft(api, qlat, qlon, r);
            last_api_use = esp_timer_get_time();
            next_fetch = last_api_use + (int64_t)wait * 1000000;
        }
        /* nobody watching: no queries at all, the anonymous quota is 500/day */

        if (s_ui_on && have_loc && maybe_render(tiles, &last_render_try)) last_tile_use = esp_timer_get_time();

        /* idle TLS sessions hold ~40 KB PSRAM each */
        now = esp_timer_get_time();
        if (last_api_use && now - last_api_use > IDLE_CLOSE_US) {
            https_conn_close(api);
            last_api_use = 0;
        }
        if (last_tile_use && now - last_tile_use > IDLE_CLOSE_US) {
            https_conn_close(tiles);
            last_tile_use = 0;
        }
        if (last_info_use && now - last_info_use > IDLE_CLOSE_US) {
            https_conn_close(info);
            last_info_use = 0;
        }
    }

    https_conn_free(api);
    https_conn_free(tiles);
    https_conn_free(info);
    lock();
    s_st.running = false;
    s_st.fetching = s_st.locating = s_st.rendering = false;
    unlock();
    s_task = nullptr;
    s_running = false;
    vTaskDeleteWithCaps(nullptr);
}

/* ---------------- public API ---------------- */

static void init_once(void)
{
    if (s_init.load(std::memory_order_acquire) == 2) return;
    uint8_t idle = 0;
    if (!s_init.compare_exchange_strong(idle, 1)) {
        /* another task (LVGL vs httpd) is initialising right now */
        while (s_init.load(std::memory_order_acquire) != 2) vTaskDelay(1);
        return;
    }
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    s_st.quota_left = -1;
    s_st.quota_reset_s = -1;
    s_st.interval_s = g_settings.fl_interval_s;
    if (g_settings.fl_loc_src != FL_LOC_NONE) {
        s_st.have_loc = true;
        s_st.lat = g_settings.fl_lat;
        s_st.lon = g_settings.fl_lon;
        s_st.acc_m = g_settings.fl_acc_m;
        s_st.src = g_settings.fl_loc_src;
        strlcpy(s_st.city, g_settings.fl_city, sizeof(s_st.city));
    }
    s_init.store(2, std::memory_order_release);
}

fl_start_t flights_start(void)
{
    init_once();
    if (s_running) return FL_START_OK;
    if (resman_free_internal() < NEED_INTERNAL_FREE || resman_largest_internal() < NEED_INTERNAL_BLOCK)
        return FL_START_NO_INTERNAL;
    size_t frame_bytes = (size_t)320 * 240 * 2;
    size_t need = NEED_PSRAM + (s_frame[0] ? 0 : 2 * frame_bytes);
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < need) return FL_START_NO_PSRAM;

    if (!s_list) s_list = (flight_t *)heap_caps_calloc(FL_MAX, sizeof(flight_t), MALLOC_CAP_SPIRAM);
    for (int i = 0; i < 2 && !s_frame[1]; i++) {
        if (!s_frame[i]) s_frame[i] = (uint16_t *)heap_caps_malloc(frame_bytes, MALLOC_CAP_SPIRAM);
    }
    if (!s_list || !s_frame[0] || !s_frame[1]) return FL_START_NO_PSRAM;
    s_frame_px = frame_bytes / 2;

    s_stop = false;
    s_running = true;
    lock();
    s_st.running = true;
    unlock();
    /* PSRAM stack: this task never writes internal flash (NVS is written by
       flights_persist() from the UI/httpd task), see the PSRAM-stack rule */
    if (xTaskCreatePinnedToCoreWithCaps(worker, "flights", TASK_STACK, nullptr, 3, &s_task, 0, MALLOC_CAP_SPIRAM) !=
        pdPASS) {
        s_task = nullptr;
        s_running = false;
        lock();
        s_st.running = false;
        unlock();
        return FL_START_FAIL;
    }
    return FL_START_OK;
}

void flights_stop(void)
{
    if (!s_running) return;
    s_stop = true;
    wake();
    for (int i = 0; i < 200 && s_running; i++) vTaskDelay(pdMS_TO_TICKS(50));
    /* the cache belongs to the worker; only touch it once that has exited */
    if (!s_running) maptiles_cache_clear();
}

bool flights_running(void)
{
    return s_running;
}

void flights_status(flights_status_t *out)
{
    init_once();
    lock();
    *out = s_st;
    unlock();
    if (s_quota_reset_at_us) {
        int64_t left = s_quota_reset_at_us - esp_timer_get_time();
        out->quota_reset_s = left > 0 ? (int)(left / 1000000) : 0;
    }
}

const char *flights_loc_src_name(int src)
{
    switch (src) {
    case FL_LOC_WIFI: return "Wi-Fi (beaconDB)";
    case FL_LOC_IP: return "IP address";
    case FL_LOC_MANUAL: return "manual";
    default: return "unknown";
    }
}

int flights_get(flight_t *out, int max, int64_t *fetched_us)
{
    init_once();
    lock();
    int n = std::min(max, s_count);
    if (n > 0 && s_list) memcpy(out, s_list, sizeof(flight_t) * n);
    if (fetched_us) *fetched_us = s_fetched_us;
    unlock();
    return n < 0 ? 0 : n;
}

void flights_ui_active(bool on, int radius_nm, double lat, double lon)
{
    init_once();
    s_ui_on = on;
    s_ui_radius = radius_nm;
    lock();
    s_ui_lat = lat;
    s_ui_lon = lon;
    unlock();
    if (on) wake();
}

void flights_web_touch(int radius_nm, double lat, double lon)
{
    init_once();
    bool was = s_web_last_us && esp_timer_get_time() - s_web_last_us < WEB_FRESH_US;
    s_web_last_us = esp_timer_get_time();
    if (radius_nm > 0) s_web_radius = radius_nm;
    lock();
    s_web_lat = lat;
    s_web_lon = lon;
    unlock();
    if (!was) wake();
}

bool flights_covers(double lat, double lon, int radius_nm)
{
    flights_status_t st;
    flights_status(&st);
    if (!st.updated_us || !st.radius_nm) return false;
    if (std::isnan(lat)) {
        lat = st.lat;
        lon = st.lon;
    }
    double d = fl_distance_km(st.q_lat, st.q_lon, lat, lon);
    return d + radius_nm * 1.852 <= st.radius_nm * 1.852 + 1.0;
}

void flights_locate(void)
{
    s_locate_req = true;
    wake();
}

void flights_set_manual(double lat, double lon)
{
    init_once();
    set_location(lat, lon, 0, FL_LOC_MANUAL, "", nullptr);
    set_msg(false, "Location set by hand");
    wake();
}

void flights_refresh_now(void)
{
    s_refresh_req = true;
    wake();
}

void flights_persist(void)
{
    if (!s_loc_dirty) return;
    s_loc_dirty = false;
    flights_status_t st;
    flights_status(&st);
    g_settings.fl_lat = st.lat;
    g_settings.fl_lon = st.lon;
    g_settings.fl_acc_m = st.acc_m;
    g_settings.fl_loc_src = st.src;
    strlcpy(g_settings.fl_city, st.city, sizeof(g_settings.fl_city));
    app_settings_save();
}

void flights_map_request(int z, int style, int w, int h, uint16_t bg, double clat, double clon)
{
    init_once();
    lock();
    bool same_c = std::isnan(clat) ? std::isnan(s_want.clat) : clat == s_want.clat && clon == s_want.clon;
    bool changed = !s_want.valid || s_want.z != z || s_want.style != style || s_want.w != w || s_want.h != h || !same_c;
    s_want.clat = clat;
    s_want.clon = clon;
    s_want.z = z;
    s_want.style = style;
    s_want.w = w;
    s_want.h = h;
    s_want.bg = bg;
    s_want.valid = true;
    unlock();
    if (changed) wake();
}

bool flights_map_frame(const uint16_t **buf, fl_frame_t *meta)
{
    init_once();
    lock();
    bool ok = s_front >= 0;
    bool fresh = false;
    if (ok) {
        *buf = s_frame[s_front];
        *meta = s_meta;
        fresh = s_ui_seen_gen != s_meta.gen;
        s_ui_seen_gen = s_meta.gen;
    }
    unlock();
    if (fresh) wake(); /* the back buffer is free now: a pending view can render */
    return ok;
}
