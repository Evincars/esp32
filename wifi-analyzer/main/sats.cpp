#include "sats.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "app_settings.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdcard.h"
#include "sgp4.h"
#include "time_sync.h"

static const char *TAG = "sats";

#define REFRESH_S (12 * 3600)   /* CelesTrak updates a few times a day; ask twice a day */
#define RETRY_S (30 * 60)
#define CACHE_MAX_AGE_S (3 * 86400)
#define PASS_HOURS 30           /* tonight and tomorrow evening */
#define PASS_STEP_S 60
#define PASS_MIN_EL 10.0f
#define PASS_EVERY_S (30 * 60)
#define POS_EVERY_US (2 * 1000000LL)
#define LISTED_MAX 16
#define STARLINK_MAX 80
#define BODY_CAP (160 * 1024)
#define SD_FILE SDCARD_MOUNT "/sats/elements.txt"
#define CT_BASE "https://celestrak.org/NORAD/elements/gp.php?"

typedef struct {
    sgp4_t orb;
    char name[24];
    uint32_t norad;
    uint8_t kind;
    char launch[10];
    /* the published mean elements, kept for the SD cache */
    double epoch_jd, incl, raan, ecc, argp, ma, mm, bstar;
} sat_el_t;

const sat_cat_t SAT_CATALOG[SAT_CATALOG_N] = {
    {25544, "ISS", "crewed space station, the brightest"},
    {48274, "Tiangong", "Chinese crewed space station"},
    {20580, "Hubble", "space telescope"},
    {53807, "BlueWalker 3", "64 m2 antenna, very bright"},
    {27386, "Envisat", "8 t retired ESA satellite, bright"},
    {25994, "Terra", "NASA Earth observation"},
    {27424, "Aqua", "NASA Earth observation"},
    {49260, "Landsat 9", "Earth imaging"},
    {57166, "Meteor-M2 3", "weather, LRPT 137.9 MHz"},
    {43013, "NOAA 20", "weather (JPSS-1)"},
};

const char *sats_describe(uint32_t norad)
{
    for (const sat_cat_t &c : SAT_CATALOG)
        if (c.norad == norad) return c.what;
    return "";
}

/* ---- worker-only state ---- */
static sat_el_t *s_cat;           /* SAT_MAX, PSRAM */
static int s_ncat;
static EXT_RAM_BSS_ATTR char s_sig[80]; /* settings the catalog was built for */
static int64_t s_fetched, s_next_try;
static bool s_sd_tried;
static std::atomic<bool> s_reload;
static int64_t s_pos_us, s_track_unix;
/* pass job: one representative orbit per call */
static int s_job = -1;            /* next representative, -1 = idle */
static EXT_RAM_BSS_ATTR int s_reps[SAT_MAX], s_rep_train[SAT_MAX]; /* internal RAM is scarce */
static int s_nreps;
static sat_pass_t *s_build;       /* SAT_PASS_MAX * 2, PSRAM */
static int s_nbuild;
static int64_t s_job_from;
static double s_job_lat, s_job_lon, s_pass_lat, s_pass_lon;
static bool s_cat_changed;

/* ---- shared, guarded by s_lock ---- */
static StaticSemaphore_t s_lock_buf;
static SemaphoreHandle_t s_lock;
static std::atomic<uint8_t> s_init;
static sat_pos_t *s_pos;          /* SAT_MAX */
static int s_npos;
static int64_t s_pos_ms;
static sat_track_t *s_trk;        /* SAT_TRACK_MAX */
static int s_ntrk;
static uint32_t s_trk_gen;
static sat_pass_t *s_pass;        /* SAT_PASS_MAX */
static int s_npass;
static EXT_RAM_BSS_ATTR sats_status_t s_st;

static void init_once(void)
{
    if (s_init.load(std::memory_order_acquire) == 2) return;
    uint8_t idle = 0;
    if (!s_init.compare_exchange_strong(idle, 1)) {
        while (s_init.load(std::memory_order_acquire) != 2) vTaskDelay(1);
        return;
    }
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    s_init.store(2, std::memory_order_release);
}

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

const char *sats_compass(float az)
{
    static const char *D[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    return D[(int)((az + 22.5f) / 45.0f) & 7];
}

static bool alloc_all(void)
{
    if (!s_cat) s_cat = (sat_el_t *)heap_caps_calloc(SAT_MAX, sizeof(sat_el_t), MALLOC_CAP_SPIRAM);
    if (!s_build) s_build = (sat_pass_t *)heap_caps_calloc(SAT_PASS_MAX * 2, sizeof(sat_pass_t), MALLOC_CAP_SPIRAM);
    lock();
    if (!s_pos) s_pos = (sat_pos_t *)heap_caps_calloc(SAT_MAX, sizeof(sat_pos_t), MALLOC_CAP_SPIRAM);
    if (!s_trk) s_trk = (sat_track_t *)heap_caps_calloc(SAT_TRACK_MAX, sizeof(sat_track_t), MALLOC_CAP_SPIRAM);
    if (!s_pass) s_pass = (sat_pass_t *)heap_caps_calloc(SAT_PASS_MAX, sizeof(sat_pass_t), MALLOC_CAP_SPIRAM);
    bool ok = s_pos && s_trk && s_pass;
    unlock();
    return ok && s_cat && s_build;
}

/* ---------------- elements ---------------- */

static bool make_el(sat_el_t *e, const char *name, uint32_t norad, int kind, const char *launch, double epoch_jd,
                    double incl, double raan, double ecc, double argp, double ma, double mm, double bstar)
{
    memset(e, 0, sizeof(*e));
    if (!sgp4_init(&e->orb, epoch_jd, incl, raan, ecc, argp, ma, mm, bstar)) return false;
    strlcpy(e->name, name, sizeof(e->name));
    for (char *p = e->name; *p; p++)
        if (*p == '|' || *p == ',' || *p == '"') *p = ' ';
    e->norad = norad;
    e->kind = (uint8_t)kind;
    strlcpy(e->launch, launch, sizeof(e->launch));
    e->epoch_jd = epoch_jd;
    e->incl = incl;
    e->raan = raan;
    e->ecc = ecc;
    e->argp = argp;
    e->ma = ma;
    e->mm = mm;
    e->bstar = bstar;
    return true;
}

/* splits one CSV line in place (quoted fields allowed); returns the field count */
static int split_csv(char *s, char **f, int max)
{
    int n = 0;
    while (n < max) {
        if (*s == '"') {
            s++;
            f[n++] = s;
            while (*s && *s != '"') s++;
            if (*s) *s++ = 0;
            while (*s && *s != ',') s++;
        } else {
            f[n++] = s;
            while (*s && *s != ',') s++;
        }
        if (*s != ',') break;
        *s++ = 0;
    }
    return n;
}

enum { C_NAME, C_ID, C_EPOCH, C_MM, C_ECC, C_INC, C_RAAN, C_ARGP, C_MA, C_NORAD, C_BSTAR, C_N };
static const char *COLS[C_N] = {"OBJECT_NAME", "OBJECT_ID", "EPOCH", "MEAN_MOTION", "ECCENTRICITY", "INCLINATION",
                                "RA_OF_ASC_NODE", "ARG_OF_PERICENTER", "MEAN_ANOMALY", "NORAD_CAT_ID", "BSTAR"};

/* CelesTrak OMM CSV -> catalog entries of `kind`. Starlink keeps only
   "STARLINK" objects. Returns entries added. */
static int parse_csv(char *body, int kind, sat_el_t *out, int max)
{
    int col[C_N];
    for (int &c : col) c = -1;
    int n = 0;
    bool header = false;
    char *save = nullptr;
    for (char *line = strtok_r(body, "\r\n", &save); line && n < max; line = strtok_r(nullptr, "\r\n", &save)) {
        char *f[24];
        int nf = split_csv(line, f, 24);
        if (!header) {
            for (int i = 0; i < nf; i++)
                for (int c = 0; c < C_N; c++)
                    if (!strcmp(f[i], COLS[c])) col[c] = i;
            header = true;
            for (int c : col)
                if (c < 0) return 0; /* "No GP data found" or a changed format */
            continue;
        }
        bool ok = true;
        for (int c : col) ok = ok && c < nf;
        if (!ok) continue;
        const char *name = f[col[C_NAME]];
        if (kind == SAT_K_STARLINK && strncmp(name, "STARLINK", 8) != 0) continue;
        char launch[10];
        strlcpy(launch, f[col[C_ID]], sizeof(launch)); /* "2026-292A" -> "2026-292" */
        launch[8] = 0;
        double jd = sgp4_jd_from_iso(f[col[C_EPOCH]]);
        if (jd <= 0) continue;
        if (make_el(&out[n], name, (uint32_t)strtoul(f[col[C_NORAD]], nullptr, 10), kind, launch, jd,
                    atof(f[col[C_INC]]), atof(f[col[C_RAAN]]), atof(f[col[C_ECC]]), atof(f[col[C_ARGP]]),
                    atof(f[col[C_MA]]), atof(f[col[C_MM]]), atof(f[col[C_BSTAR]])))
            n++;
    }
    return n;
}

static void settings_sig(char *out, size_t n)
{
    snprintf(out, n, "%lx|%s|%d", (unsigned long)g_settings.sat_pick, g_settings.sat_ids, g_settings.sat_starlink ? 1 : 0);
}

static int cmp_launch_desc(const void *a, const void *b)
{
    const sat_el_t *x = (const sat_el_t *)a, *y = (const sat_el_t *)b;
    int c = strcmp(y->launch, x->launch);
    return c ? c : (x->norad > y->norad) - (x->norad < y->norad);
}

/* Downloads the id list and (optionally) recent Starlink launches into `tmp`.
   Returns the count, -1 when the network failed. */
static int download(https_conn_t *conn, sat_el_t *tmp)
{
    int n = 0, fails = 0, asked = 0;
    char url[128];
    /* the picked built-in objects first (in list order: they get the ground
       tracks), then the extra numbers */
    uint32_t ids[LISTED_MAX];
    const char *names[LISTED_MAX];
    int nid = 0;
    for (int i = 0; i < SAT_CATALOG_N && nid < LISTED_MAX; i++)
        if (g_settings.sat_pick & (1u << i)) {
            names[nid] = SAT_CATALOG[i].name;
            ids[nid++] = SAT_CATALOG[i].norad;
        }
    for (const char *p = g_settings.sat_ids; *p && nid < LISTED_MAX;) {
        while (*p && (*p < '0' || *p > '9')) p++;
        if (!*p) break;
        char *end = nullptr;
        uint32_t id = (uint32_t)strtoul(p, &end, 10);
        p = end;
        bool dup = !id;
        for (int k = 0; k < nid && !dup; k++) dup = ids[k] == id;
        if (dup) continue;
        names[nid] = nullptr;
        ids[nid++] = id;
    }
    for (int i = 0; i < nid; i++) {
        uint32_t id = ids[i];
        asked++;
        snprintf(url, sizeof(url), CT_BASE "CATNR=%lu&FORMAT=csv", (unsigned long)id);
        https_resp_t r = {};
        if (https_request(conn, url, nullptr, nullptr, nullptr, 8192, &r) && r.status == 200 && r.body) {
            int got = parse_csv(r.body, SAT_K_LISTED, tmp + n, 1);
            if (got && names[i]) strlcpy(tmp[n].name, names[i], sizeof(tmp[n].name)); /* "Hubble", not "HST" */
            n += got;
        } else {
            ESP_LOGW(TAG, "CelesTrak %lu: status %d", (unsigned long)id, r.status);
            fails++;
        }
        free(r.body);
    }
    if (g_settings.sat_starlink) {
        asked++;
        https_resp_t r = {};
        if (https_request(conn, CT_BASE "GROUP=last-30-days&FORMAT=csv", nullptr, nullptr, nullptr, BODY_CAP, &r) &&
            r.status == 200 && r.body) {
            auto *sl = (sat_el_t *)heap_caps_malloc(sizeof(sat_el_t) * 200, MALLOC_CAP_SPIRAM);
            if (sl) {
                int k = parse_csv(r.body, SAT_K_STARLINK, sl, 200);
                qsort(sl, k, sizeof(sat_el_t), cmp_launch_desc); /* newest launches first */
                int take = std::min({k, STARLINK_MAX, SAT_MAX - n});
                memcpy(tmp + n, sl, sizeof(sat_el_t) * take);
                n += take;
                free(sl);
            }
        } else {
            ESP_LOGW(TAG, "CelesTrak last-30-days: status %d", r.status);
            fails++;
        }
        free(r.body);
    }
    if (fails && fails == asked) return -1;
    return n;
}

/* ---- SD card cache: "#sats1 <fetched> <sig>" then name|norad|kind|launch|elements ---- */

static bool sd_ok(void)
{
    sd_status_t st;
    sdcard_status(&st);
    return st.mounted && !sdcard_busy();
}

static void sd_save(const sat_el_t *cat, int n, int64_t fetched, const char *sig)
{
    if (!sd_ok()) return;
    size_t cap = 256 + (size_t)n * 200;
    char *buf = (char *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!buf) return;
    size_t k = snprintf(buf, cap, "#sats1 %lld %s\n", (long long)fetched, sig);
    for (int i = 0; i < n && k < cap - 200; i++) {
        const sat_el_t &e = cat[i];
        k += snprintf(buf + k, cap - k, "%s|%lu|%d|%s|%.9f|%.4f|%.4f|%.7f|%.4f|%.4f|%.8f|%.6e\n", e.name,
                      (unsigned long)e.norad, e.kind, e.launch, e.epoch_jd, e.incl, e.raan, e.ecc, e.argp, e.ma,
                      e.mm, e.bstar);
    }
    if (sdcard_io_lock(500)) {
        mkdir(SDCARD_MOUNT "/sats", 0777);
        FILE *f = fopen(SD_FILE ".part", "wb");
        size_t iosz = 0;
        auto *io = (char *)sdcard_io_buf(&iosz);
        bool ok = f && io;
        for (size_t done = 0; ok && done < k;) {
            size_t m = std::min(iosz, k - done);
            memcpy(io, buf + done, m);
            ok = fwrite(io, 1, m, f) == m;
            done += m;
        }
        if (f) fclose(f);
        if (ok) {
            unlink(SD_FILE);
            ok = rename(SD_FILE ".part", SD_FILE) == 0;
        }
        if (!ok) unlink(SD_FILE ".part");
        sdcard_io_unlock();
    }
    free(buf);
}

/* returns the count loaded (0 = none / stale / other settings) */
static int sd_load(sat_el_t *out, int max, const char *sig, int64_t now, int64_t *fetched)
{
    if (!sd_ok()) return 0;
    struct stat st;
    if (stat(SD_FILE, &st) != 0 || st.st_size < 16 || st.st_size > 64 * 1024) return 0;
    char *buf = (char *)heap_caps_malloc(st.st_size + 1, MALLOC_CAP_SPIRAM);
    if (!buf) return 0;
    size_t got = 0;
    if (sdcard_io_lock(500)) {
        FILE *f = fopen(SD_FILE, "rb");
        size_t iosz = 0;
        auto *io = (char *)sdcard_io_buf(&iosz);
        while (f && io && got < (size_t)st.st_size) {
            size_t m = fread(io, 1, std::min(iosz, (size_t)st.st_size - got), f);
            if (!m) break;
            memcpy(buf + got, io, m);
            got += m;
        }
        if (f) fclose(f);
        sdcard_io_unlock();
    }
    buf[got] = 0;
    int n = 0;
    char *save = nullptr;
    char *line = strtok_r(buf, "\n", &save);
    long long ft = 0;
    char fsig[sizeof(s_sig)] = "";
    if (line && sscanf(line, "#sats1 %lld %79[^\n]", &ft, fsig) >= 1 && !strcmp(fsig, sig) && now - ft < CACHE_MAX_AGE_S &&
        ft <= now + 60) {
        for (line = strtok_r(nullptr, "\n", &save); line && n < max; line = strtok_r(nullptr, "\n", &save)) {
            char *f[12];
            int nf = 0;
            for (char *p = line; nf < 12;) {
                f[nf++] = p;
                p = strchr(p, '|');
                if (!p) break;
                *p++ = 0;
            }
            if (nf != 12) continue;
            if (make_el(&out[n], f[0], (uint32_t)strtoul(f[1], nullptr, 10), atoi(f[2]), f[3], atof(f[4]),
                        atof(f[5]), atof(f[6]), atof(f[7]), atof(f[8]), atof(f[9]), atof(f[10]), atof(f[11])))
                n++;
        }
        *fetched = ft;
    }
    free(buf);
    return n;
}

/* ---------------- propagation ---------------- */

static bool look_at(const sat_el_t &e, double unix_s, double lat, double lon, sgp4_look_t *L, double r[3] = nullptr,
                    double v[3] = nullptr)
{
    double jd = sgp4_jd_from_unix(unix_s), rr[3], vv[3];
    if (!sgp4_run(&e.orb, (jd - e.epoch_jd) * 1440.0, rr, vv)) return false;
    sgp4_look(rr, jd, lat, lon, 0.25, L);
    if (r) memcpy(r, rr, sizeof(rr));
    if (v) memcpy(v, vv, sizeof(vv));
    return true;
}

static void update_positions(double now_s, bool have_loc, double lat, double lon)
{
    int n = 0;
    auto *tmp = (sat_pos_t *)heap_caps_malloc(sizeof(sat_pos_t) * SAT_MAX, MALLOC_CAP_SPIRAM);
    if (!tmp) return;
    for (int i = 0; i < s_ncat; i++) {
        const sat_el_t &e = s_cat[i];
        sgp4_look_t L, L2;
        double r[3], v[3];
        if (!look_at(e, now_s, lat, lon, &L, r, v)) continue;
        /* where it is 10 s later (straight along the velocity: plenty for drawing) */
        double r2[3] = {r[0] + v[0] * 10, r[1] + v[1] * 10, r[2] + v[2] * 10};
        sgp4_look(r2, sgp4_jd_from_unix(now_s + 10), lat, lon, 0.25, &L2);
        sat_pos_t &p = tmp[n++];
        memset(&p, 0, sizeof(p));
        strlcpy(p.name, e.name, sizeof(p.name));
        p.norad = e.norad;
        p.kind = e.kind;
        strlcpy(p.launch, e.launch, sizeof(p.launch));
        p.lat = (float)L.lat;
        p.lon = (float)L.lon;
        p.alt_km = (float)L.alt_km;
        double dlon = L2.lon - L.lon;
        if (dlon > 180) dlon -= 360;
        if (dlon < -180) dlon += 360;
        p.dlat = (float)((L2.lat - L.lat) / 10);
        p.dlon = (float)(dlon / 10);
        p.az = have_loc ? (float)L.az : 0;
        p.el = have_loc ? (float)L.el : -90;
        p.sunlit = L.sunlit;
    }
    lock();
    memcpy(s_pos, tmp, sizeof(sat_pos_t) * n);
    s_npos = n;
    s_pos_ms = (int64_t)(now_s * 1000);
    unlock();
    free(tmp);
}

static void update_tracks(int64_t now)
{
    auto *tmp = (sat_track_t *)heap_caps_malloc(sizeof(sat_track_t) * SAT_TRACK_MAX, MALLOC_CAP_SPIRAM);
    if (!tmp) return;
    int n = 0;
    int64_t t0 = now / SAT_TRACK_STEP * SAT_TRACK_STEP - SAT_TRACK_BACK;
    for (int i = 0; i < s_ncat && n < SAT_TRACK_MAX; i++) {
        const sat_el_t &e = s_cat[i];
        if (e.kind != SAT_K_LISTED) continue;
        sat_track_t &t = tmp[n];
        t.norad = e.norad;
        t.t0 = t0;
        t.n = 0;
        for (int k = 0; k < SAT_TRACK_N; k++) {
            sgp4_look_t L;
            if (!look_at(e, (double)(t0 + k * SAT_TRACK_STEP), 0, 0, &L)) break;
            t.pt[k][0] = (float)L.lat;
            t.pt[k][1] = (float)L.lon;
            t.n = k + 1;
        }
        if (t.n > 1) n++;
    }
    lock();
    memcpy(s_trk, tmp, sizeof(sat_track_t) * n);
    s_ntrk = n;
    s_trk_gen++;
    unlock();
    free(tmp);
}

/* ---------------- passes ---------------- */

static double el_at(const sat_el_t &e, double t, double lat, double lon)
{
    sgp4_look_t L;
    return look_at(e, t, lat, lon, &L) ? L.el : -90;
}

/* time in (a, b] where the elevation crosses 0 */
static double crossing(const sat_el_t &e, double a, double b, bool rising, double lat, double lon)
{
    for (int i = 0; i < 7; i++) {
        double m = (a + b) / 2;
        if ((el_at(e, m, lat, lon) > 0) == rising) b = m;
        else a = m;
    }
    return b;
}

static void finish_pass(const sat_el_t &e, int train, double aos, double los, double best_t, double lat, double lon)
{
    /* highest point: golden-section search around the best sample */
    const double g = 0.381966;
    double a = std::max(aos, best_t - PASS_STEP_S), b = std::min(los, best_t + PASS_STEP_S);
    for (int i = 0; i < 14; i++) {
        double x1 = a + g * (b - a), x2 = b - g * (b - a);
        if (el_at(e, x1, lat, lon) < el_at(e, x2, lat, lon)) a = x1;
        else b = x2;
    }
    double tca = (a + b) / 2;
    sgp4_look_t L0, L1, Lm;
    if (!look_at(e, aos, lat, lon, &L0) || !look_at(e, los, lat, lon, &L1) || !look_at(e, tca, lat, lon, &Lm)) return;
    if (Lm.el < PASS_MIN_EL || s_nbuild >= SAT_PASS_MAX * 2) return;

    sat_pass_t &p = s_build[s_nbuild++];
    memset(&p, 0, sizeof(p));
    if (e.kind == SAT_K_STARLINK) snprintf(p.name, sizeof(p.name), "Starlink %s", e.launch);
    else strlcpy(p.name, e.name, sizeof(p.name));
    p.norad = e.norad;
    p.kind = e.kind;
    p.train = (uint8_t)std::min(train, 255);
    p.aos = (int64_t)aos;
    p.tca = (int64_t)tca;
    p.los = (int64_t)los;
    p.max_el = (float)Lm.el;
    p.az_aos = (float)L0.az;
    p.az_tca = (float)Lm.az;
    p.az_los = (float)L1.az;
    /* visible: the satellite is in sunlight while your sky is dark enough */
    for (double t = aos; t <= los; t += 10) {
        sgp4_look_t L;
        if (!look_at(e, t, lat, lon, &L) || L.el < PASS_MIN_EL || !L.sunlit) continue;
        if (sgp4_sun_el(sgp4_jd_from_unix(t), lat, lon) > -6) continue;
        if (!p.visible) {
            p.visible = true;
            p.vis_start = (int64_t)t;
            p.vis_az0 = (float)L.az;
        }
        p.vis_end = (int64_t)t;
        p.vis_az1 = (float)L.az;
        p.vis_max_el = std::max(p.vis_max_el, (float)L.el);
    }
}

static void find_passes(const sat_el_t &e, int train, int64_t from, int64_t to, double lat, double lon)
{
    double prev = el_at(e, (double)from, lat, lon);
    bool in = prev > 0;
    double aos = (double)from, best = prev, best_t = (double)from;
    for (double t = (double)from + PASS_STEP_S; t <= (double)to; t += PASS_STEP_S) {
        double el = el_at(e, t, lat, lon);
        if (!in && el > 0) {
            aos = crossing(e, t - PASS_STEP_S, t, true, lat, lon);
            in = true;
            best = el;
            best_t = t;
        } else if (in && el > best) {
            best = el;
            best_t = t;
        }
        if (in && el <= 0) {
            double los = crossing(e, t - PASS_STEP_S, t, false, lat, lon);
            if (best + 15 > PASS_MIN_EL) finish_pass(e, train, aos, los, best_t, lat, lon);
            in = false;
        }
    }
}

static int cmp_aos(const void *a, const void *b)
{
    int64_t x = ((const sat_pass_t *)a)->aos, y = ((const sat_pass_t *)b)->aos;
    return (x > y) - (x < y);
}

/* one orbit per call: the listed objects, then one per Starlink launch */
static void start_job(int64_t now, double lat, double lon)
{
    s_nreps = 0;
    for (int i = 0; i < s_ncat; i++) {
        const sat_el_t &e = s_cat[i];
        if (e.kind == SAT_K_STARLINK) {
            int j = 0;
            for (; j < s_nreps; j++)
                if (s_cat[s_reps[j]].kind == SAT_K_STARLINK && !strcmp(s_cat[s_reps[j]].launch, e.launch)) break;
            if (j < s_nreps) {
                s_rep_train[j]++;
                continue;
            }
        }
        s_reps[s_nreps] = i;
        s_rep_train[s_nreps++] = e.kind == SAT_K_STARLINK ? 1 : 0;
    }
    s_nbuild = 0;
    s_job = 0;
    s_job_from = now - 15 * 60;
    s_job_lat = lat;
    s_job_lon = lon;
    lock();
    s_st.computing = true;
    unlock();
}

static void step_job(int64_t now)
{
    if (s_job < 0) return;
    if (s_job < s_nreps) {
        int64_t t0 = esp_timer_get_time();
        int i = s_reps[s_job];
        find_passes(s_cat[i], s_rep_train[s_job], s_job_from, s_job_from + PASS_HOURS * 3600, s_job_lat, s_job_lon);
        ESP_LOGD(TAG, "passes of %s: %lld ms", s_cat[i].name, (long long)((esp_timer_get_time() - t0) / 1000));
        s_job++;
        return;
    }
    qsort(s_build, s_nbuild, sizeof(sat_pass_t), cmp_aos);
    int k = 0;
    lock();
    for (int i = 0; i < s_nbuild && k < SAT_PASS_MAX; i++)
        if (s_build[i].los >= now) s_pass[k++] = s_build[i];
    s_npass = k;
    s_st.npasses = k;
    s_st.passes_unix = now;
    s_st.computing = false;
    unlock();
    s_pass_lat = s_job_lat;
    s_pass_lon = s_job_lon;
    s_job = -1;
}

/* ---------------- service ---------------- */

static void publish_counts(void)
{
    int listed = 0, sl = 0, trains = 0;
    for (int i = 0; i < s_ncat; i++) {
        if (s_cat[i].kind == SAT_K_LISTED) listed++;
        else {
            sl++;
            bool first = true;
            for (int j = 0; j < i && first; j++)
                first = !(s_cat[j].kind == SAT_K_STARLINK && !strcmp(s_cat[j].launch, s_cat[i].launch));
            trains += first;
        }
    }
    lock();
    s_st.count = s_ncat;
    s_st.listed = listed;
    s_st.starlink = sl;
    s_st.trains = trains;
    s_st.fetched_unix = s_fetched;
    unlock();
}

static void clear_outputs(void)
{
    lock();
    s_npos = s_ntrk = s_npass = 0;
    s_st.npasses = 0;
    s_st.passes_unix = 0;
    s_st.computing = false;
    s_trk_gen++;
    unlock();
    s_job = -1;
}

bool sats_service(https_conn_t *conn, bool online, bool have_loc, double lat, double lon)
{
    init_once();
    bool time_ok = time_sync_valid();
    lock();
    s_st.enabled = g_settings.sat_on;
    s_st.time_ok = time_ok;
    unlock();
    if (!g_settings.sat_on) {
        if (s_npos || s_npass) clear_outputs();
        return false;
    }
    if (!time_ok) {
        set_msg(false, "Waiting for the clock (SNTP) before predicting orbits");
        return false;
    }
    if (!alloc_all()) {
        set_msg(true, "Out of PSRAM for the satellite tracker");
        return false;
    }
    int64_t now = time(nullptr);
    char sig[sizeof(s_sig)];
    settings_sig(sig, sizeof(sig));
    bool used = false;

    if (!s_sd_tried) {
        s_sd_tried = true;
        int64_t ft = 0;
        int n = sd_load(s_cat, SAT_MAX, sig, now, &ft);
        if (n > 0) {
            s_ncat = n;
            s_fetched = ft;
            strlcpy(s_sig, sig, sizeof(s_sig));
            s_cat_changed = true;
            ESP_LOGI(TAG, "%d orbits from the SD card (%lld min old)", n, (long long)((now - ft) / 60));
        }
    }

    bool want = !s_ncat || strcmp(sig, s_sig) != 0 || s_reload.load() || now - s_fetched > REFRESH_S;
    if (want && online && now >= s_next_try) {
        s_reload = false;
        used = true;
        lock();
        s_st.downloading = true;
        unlock();
        set_msg(false, "Downloading orbits from CelesTrak...");
        auto *tmp = (sat_el_t *)heap_caps_malloc(sizeof(sat_el_t) * SAT_MAX, MALLOC_CAP_SPIRAM);
        int n = tmp ? download(conn, tmp) : -1;
        lock();
        s_st.downloading = false;
        unlock();
        if (n >= 0) {
            memcpy(s_cat, tmp, sizeof(sat_el_t) * n);
            s_ncat = n;
            s_fetched = now;
            strlcpy(s_sig, sig, sizeof(s_sig));
            s_cat_changed = true;
            sd_save(s_cat, s_ncat, s_fetched, s_sig);
            ESP_LOGI(TAG, "%d orbits from CelesTrak", n);
        } else {
            s_next_try = now + RETRY_S;
            set_msg(true, "CelesTrak unreachable - retrying in 30 min");
        }
        free(tmp);
    }
    if (s_cat_changed) {
        s_cat_changed = false;
        publish_counts();
        s_pos_us = 0;
        s_track_unix = 0;
        s_pass_lat = 1000; /* forces a new pass list */
        s_job = -1;        /* a running one used the old catalog */
    }
    if (!s_ncat) {
        if (s_npos) clear_outputs();
        return used;
    }

    struct timeval tv;
    gettimeofday(&tv, nullptr);
    double now_s = tv.tv_sec + tv.tv_usec / 1e6;
    if (esp_timer_get_time() - s_pos_us >= POS_EVERY_US) {
        s_pos_us = esp_timer_get_time();
        update_positions(now_s, have_loc, lat, lon);
    }
    if (now - s_track_unix >= SAT_TRACK_STEP * 2) {
        s_track_unix = now;
        update_tracks(now);
    }
    if (have_loc) {
        bool moved = fabs(lat - s_pass_lat) > 0.02 || fabs(lon - s_pass_lon) > 0.03;
        lock();
        int64_t at = s_st.passes_unix;
        unlock();
        if (s_job < 0 && (moved || now - at >= PASS_EVERY_S)) start_job(now, lat, lon);
        step_job(now);
    }

    lock();
    bool busy = s_st.computing, bad = s_st.msg_bad && now < s_next_try;
    int np = s_st.npasses;
    unlock();
    if (!bad) {
        int age_h = (int)((now - s_fetched) / 3600);
        if (busy) set_msg(false, "Predicting passes...");
        else set_msg(false, "%d satellites, orbits %d h old, %d passes in the next %d h", s_ncat, age_h, np, PASS_HOURS);
    }
    return used;
}

void sats_reload(void)
{
    s_reload = true;
}

/* ---------------- readers ---------------- */

void sats_status(sats_status_t *out)
{
    init_once();
    lock();
    *out = s_st;
    unlock();
}

int sats_positions(sat_pos_t *out, int max, int64_t *at_unix_ms)
{
    init_once();
    lock();
    int n = std::min(max, s_npos);
    if (n > 0) memcpy(out, s_pos, sizeof(sat_pos_t) * n);
    if (at_unix_ms) *at_unix_ms = s_pos_ms;
    unlock();
    return n;
}

int sats_tracks(sat_track_t *out, int max, uint32_t *gen)
{
    init_once();
    lock();
    int n = std::min(max, s_ntrk);
    if (n > 0 && out) memcpy(out, s_trk, sizeof(sat_track_t) * n);
    if (gen) *gen = s_trk_gen;
    unlock();
    return n;
}

int sats_passes(sat_pass_t *out, int max)
{
    init_once();
    int64_t now = time(nullptr);
    lock();
    int n = 0;
    for (int i = 0; i < s_npass && n < max; i++)
        if (s_pass[i].los >= now) out[n++] = s_pass[i];
    unlock();
    return n;
}
