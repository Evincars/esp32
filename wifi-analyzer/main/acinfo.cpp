/* On-demand lookups for the flight radar info screens (see acinfo.h): one
   request at a time, served by the flight radar worker between its own jobs. */

#include "acinfo.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "esp32s3/rom/tjpgd.h"

#define LODEPNG_NO_COMPILE_CPP
#include "libs/lodepng/lodepng.h"

#include "flights.h"

static const char *TAG = "acinfo";

#define JSON_MAX (24 * 1024)
#define IMG_MAX (160 * 1024)
#define PIC_MAX_W 168 /* the info sheet shows pictures up to this size */
#define PIC_MAX_H 120

/* ---------------- state ---------------- */

static StaticSemaphore_t s_lock_buf;
static SemaphoreHandle_t s_lock;

static struct {
    uint32_t seq;          /* bumps on every request / cancel */
    uint8_t kind;
    uint32_t key;
    char callsign[9];
    char type[5];
    bool starlink;
    uint32_t bg;
} s_req;
static uint32_t s_served;  /* s_req.seq the worker last picked up (worker only) */

static EXT_RAM_BSS_ATTR acinfo_t s_res; /* guarded by s_lock */
static uint16_t *s_photo;   /* for s_res.key, until taken */
static int s_photo_w, s_photo_h;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void lock(void)
{
    if (!s_lock) { /* the LVGL task and the worker may both be first */
        taskENTER_CRITICAL(&s_mux);
        if (!s_lock) s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
        taskEXIT_CRITICAL(&s_mux);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
}
static void unlock(void) { xSemaphoreGive(s_lock); }

static void drop_photo_locked(void)
{
    free(s_photo);
    s_photo = nullptr;
    s_res.has_photo = false;
}

static void new_request(uint8_t kind, uint32_t key, const char *cs, const char *type, bool starlink, uint32_t bg)
{
    lock();
    s_req.seq++;
    s_req.kind = kind;
    s_req.key = key;
    strlcpy(s_req.callsign, cs ? cs : "", sizeof(s_req.callsign));
    strlcpy(s_req.type, type ? type : "", sizeof(s_req.type));
    s_req.starlink = starlink;
    s_req.bg = bg;
    drop_photo_locked();
    uint32_t gen = s_res.gen + 1;
    memset(&s_res, 0, sizeof(s_res));
    s_res.gen = gen;
    s_res.kind = kind;
    s_res.key = key;
    s_res.state = kind ? ACI_LOADING : ACI_IDLE;
    unlock();
    flights_kick();
}

void acinfo_request_aircraft(uint32_t icao, const char *callsign, const char *type, uint32_t bg)
{
    new_request(ACI_AIRCRAFT, icao, callsign, type, false, bg);
}

void acinfo_request_sat(uint32_t norad, bool starlink, uint32_t bg)
{
    new_request(ACI_SAT, norad, nullptr, nullptr, starlink, bg);
}

void acinfo_cancel(void) { new_request(0, 0, nullptr, nullptr, false, 0); }

void acinfo_get(acinfo_t *out)
{
    lock();
    *out = s_res;
    unlock();
}

uint16_t *acinfo_take_photo(uint32_t key, int *w, int *h)
{
    lock();
    uint16_t *p = nullptr;
    if (s_photo && s_res.key == key) {
        p = s_photo;
        *w = s_photo_w;
        *h = s_photo_h;
        s_photo = nullptr;
        s_res.has_photo = false;
        s_res.gen++;
    }
    unlock();
    return p;
}

/* ---------------- text helpers ---------------- */

/* ASCII stand-in for a code point (the display fonts have no accents) */
static const char *translit(uint32_t cp, char one[2])
{
    static const char L1[] = "AAAAAA?CEEEEIIIIDNOOOOOxOUUUUY??aaaaaa?ceeeeiiiidnooooo/ouuuuy?y";
    static const char LA[] = "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiJjJjKkkLlLlLlL"
                             "lLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
    one[1] = 0;
    if (cp >= 0xC0 && cp <= 0xFF) {
        if (cp == 0xC6) return "AE";
        if (cp == 0xE6) return "ae";
        if (cp == 0xDF) return "ss";
        if (cp == 0xDE || cp == 0xFE) return "th";
        one[0] = L1[cp - 0xC0];
        return one;
    }
    if (cp >= 0x100 && cp <= 0x17F) {
        one[0] = LA[cp - 0x100];
        return one;
    }
    switch (cp) {
    case 0xA0: return " ";
    case 0xB0: return "\xC2\xB0"; /* the fonts do have the degree sign */
    case 0xB2: return "2";
    case 0xB3: return "3";
    case 0xB7: case 0x2022: return "-";
    case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2015: case 0x2212: return "-";
    case 0x2018: case 0x2019: case 0x201A: case 0x2032: return "'";
    case 0x201C: case 0x201D: case 0x201E: case 0x2033: return "\"";
    case 0x2026: return "...";
    case 0x2009: case 0x200A: case 0x202F: return " ";
    default: return "";
    }
}

static void put(char *out, size_t n, size_t *k, const char *s)
{
    while (*s && *k + 1 < n) out[(*k)++] = *s++;
}

/* JSON string body at `p` (after the opening quote) to ASCII. Returns the
   position after the closing quote, or nullptr. */
static const char *jstr(const char *p, const char *e, char *out, size_t n)
{
    size_t k = 0;
    char one[2];
    while (p < e && *p != '"') {
        uint32_t cp;
        if (*p == '\\' && p + 1 < e) {
            char c = p[1];
            p += 2;
            if (c == 'u' && p + 4 <= e) {
                char hx[5] = {p[0], p[1], p[2], p[3], 0};
                cp = (uint32_t)strtoul(hx, nullptr, 16);
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDFFF) { /* surrogate pair: skip the second half */
                    if (p + 6 <= e && p[0] == '\\' && p[1] == 'u') p += 6;
                    continue;
                }
            } else {
                char m = c == 'n' ? ' ' : c == 't' ? ' ' : c == 'r' ? ' ' : c == 'b' || c == 'f' ? ' ' : c;
                char s[2] = {m, 0};
                put(out, n, &k, s);
                continue;
            }
        } else {
            unsigned char b = (unsigned char)*p;
            if (b < 0x80) {
                cp = b;
                p++;
            } else {
                int len = (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 1;
                cp = len == 2 ? b & 0x1F : len == 3 ? b & 0x0F : b & 0x07;
                for (int i = 1; i < len && p + i < e; i++) cp = cp << 6 | ((unsigned char)p[i] & 0x3F);
                p += len;
                if (len == 1) continue;
            }
        }
        if (cp < 0x80) {
            char s[2] = {(char)cp, 0};
            put(out, n, &k, s);
        } else {
            put(out, n, &k, translit(cp, one));
        }
    }
    out[k] = 0;
    return p < e ? p + 1 : nullptr;
}

/* `"key":` inside [b, e) at nesting depth 0 relative to b; returns the value start */
static const char *jkey(const char *b, const char *e, const char *key)
{
    size_t kl = strlen(key);
    int depth = 0;
    while (b < e && isspace((unsigned char)*b)) b++;
    if (b < e && *b == '{') b++; /* a whole document: its top-level keys count as depth 0 */
    for (const char *p = b; p < e; p++) {
        char c = *p;
        if (c == '"') {
            const char *q = p + 1;
            while (q < e && *q != '"') q += *q == '\\' ? 2 : 1;
            if (depth == 0 && (size_t)(q - p - 1) == kl && !memcmp(p + 1, key, kl)) {
                const char *v = q + 1;
                while (v < e && (*v == ' ' || *v == ':')) v++;
                return v;
            }
            p = q;
        } else if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            depth--;
        }
    }
    return nullptr;
}

/* object value of `key` in [b, e): sets [*ob, *oe) to its inside */
static bool jobj(const char *b, const char *e, const char *key, const char **ob, const char **oe)
{
    const char *v = jkey(b, e, key);
    if (!v || v >= e || *v != '{') return false;
    int depth = 0;
    for (const char *p = v; p < e; p++) {
        if (*p == '"') {
            p++;
            while (p < e && *p != '"') p += *p == '\\' ? 2 : 1;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}' && --depth == 0) {
            *ob = v + 1;
            *oe = p;
            return true;
        }
    }
    return false;
}

static bool jget(const char *b, const char *e, const char *key, char *out, size_t n)
{
    out[0] = 0;
    const char *v = jkey(b, e, key);
    if (!v || v >= e || *v != '"') return false;
    return jstr(v + 1, e, out, n) != nullptr && out[0];
}

static void urlenc(const char *in, char *out, size_t n)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t k = 0;
    for (; *in && k + 4 < n; in++) {
        unsigned char c = (unsigned char)*in;
        if (isalnum(c) || c == '_' || c == '-' || c == '.' || c == '(' || c == ')' || c == '~' || c == ',') {
            out[k++] = (char)c;
        } else {
            out[k++] = '%';
            out[k++] = HEX[c >> 4];
            out[k++] = HEX[c & 15];
        }
    }
    out[k] = 0;
}

/* ---------------- pictures ---------------- */

static inline uint16_t rgb565(unsigned r, unsigned g, unsigned b)
{
    return (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
}

typedef struct {
    const uint8_t *src;
    size_t len, pos;
    uint16_t *dst;
    int w, h;
} jctx_t;

static UINT jpg_in(JDEC *jd, BYTE *buf, UINT n)
{
    jctx_t *c = (jctx_t *)jd->device;
    if (c->pos + n > c->len) n = (UINT)(c->len - c->pos);
    if (buf) memcpy(buf, c->src + c->pos, n);
    c->pos += n;
    return n;
}

static UINT jpg_out(JDEC *jd, void *bitmap, JRECT *r)
{
    jctx_t *c = (jctx_t *)jd->device;
    const uint8_t *s = (const uint8_t *)bitmap; /* RGB888, R first */
    for (int y = r->top; y <= r->bottom; y++)
        for (int x = r->left; x <= r->right; x++, s += 3)
            if (x < c->w && y < c->h) c->dst[(size_t)y * c->w + x] = rgb565(s[0], s[1], s[2]);
    return 1;
}

static uint16_t *decode_jpeg(const uint8_t *d, size_t n, int *w, int *h)
{
    const size_t WORK = 6144;
    void *work = heap_caps_malloc_prefer(WORK, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_INTERNAL);
    if (!work) return nullptr;
    jctx_t c = {d, n, 0, nullptr, 0, 0};
    JDEC jd;
    uint16_t *out = nullptr;
    JRESULT r = jd_prepare(&jd, jpg_in, work, WORK, &c);
    if (r == JDR_OK) {
        int s = 0;
        while (s < 3 && ((int)(jd.width >> s) > PIC_MAX_W || (int)(jd.height >> s) > PIC_MAX_H)) s++;
        c.w = (int)(jd.width >> s);
        c.h = (int)(jd.height >> s);
        c.dst = (uint16_t *)heap_caps_calloc((size_t)c.w * c.h, 2, MALLOC_CAP_SPIRAM);
        if (c.dst && c.w > 0 && c.h > 0 && (r = jd_decomp(&jd, jpg_out, (BYTE)s)) == JDR_OK) {
            out = c.dst;
            *w = c.w;
            *h = c.h;
        } else {
            free(c.dst);
        }
    }
    if (!out) ESP_LOGW(TAG, "jpeg: error %d (progressive JPEGs are not supported)", (int)r);
    free(work);
    return out;
}

static uint16_t *decode_png(const uint8_t *d, size_t n, uint32_t bg, int *w, int *h)
{
    unsigned char *img = nullptr;
    unsigned tw = 0, th = 0;
    unsigned err = lodepng_decode32(&img, &tw, &th, d, n);
    auto *db = (lv_draw_buf_t *)img; /* LVGL's lodepng hands back a draw buffer (see maptiles.cpp) */
    if (err || !db || !db->data || !tw || !th || db->data_size < (uint32_t)tw * th * 4) {
        ESP_LOGW(TAG, "png: %s", err ? lodepng_error_text(err) : "bad size");
        if (db) lv_draw_buf_destroy(db);
        return nullptr;
    }
    int f = std::max((int)((tw + PIC_MAX_W - 1) / PIC_MAX_W), (int)((th + PIC_MAX_H - 1) / PIC_MAX_H));
    f = std::max(f, 1);
    int ow = (int)tw / f, oh = (int)th / f;
    uint16_t *out = ow > 0 && oh > 0 ? (uint16_t *)heap_caps_malloc((size_t)ow * oh * 2, MALLOC_CAP_SPIRAM) : nullptr;
    if (out) {
        unsigned br = bg >> 16 & 0xFF, bgg = bg >> 8 & 0xFF, bb = bg & 0xFF;
        for (int y = 0; y < oh; y++)
            for (int x = 0; x < ow; x++) {
                const uint8_t *p = db->data + ((size_t)(y * f) * tw + (size_t)x * f) * 4; /* R G B A */
                unsigned a = p[3];
                out[(size_t)y * ow + x] = rgb565((p[0] * a + br * (255 - a)) / 255, (p[1] * a + bgg * (255 - a)) / 255,
                                                 (p[2] * a + bb * (255 - a)) / 255);
            }
        *w = ow;
        *h = oh;
    }
    lv_draw_buf_destroy(db);
    return out;
}

/* ---------------- worker ---------------- */

static bool stale(uint32_t seq)
{
    lock();
    bool s = s_req.seq != seq;
    unlock();
    return s;
}

/* copies `tmp` into the shared result unless the request was replaced meanwhile */
static void publish(uint32_t seq, const acinfo_t &tmp)
{
    lock();
    if (s_req.seq == seq) {
        uint32_t gen = s_res.gen + 1;
        bool hp = s_res.has_photo;
        char credit[sizeof(s_res.photo_credit)];
        memcpy(credit, s_res.photo_credit, sizeof(credit));
        s_res = tmp;
        s_res.has_photo = hp;
        memcpy(s_res.photo_credit, credit, sizeof(credit));
        s_res.gen = gen;
    }
    unlock();
}

static bool fetch_picture(https_conn_t *c, uint32_t seq, const char *url, uint32_t bg, const char *credit)
{
    if (!url[0]) return false;
    https_resp_t r = {};
    if (!https_request(c, url, nullptr, nullptr, nullptr, IMG_MAX, &r) || r.status != 200 || !r.body || r.truncated) {
        ESP_LOGW(TAG, "picture: HTTP %d%s", r.status, r.truncated ? " (too big)" : "");
        free(r.body);
        return false;
    }
    int w = 0, h = 0;
    const uint8_t *b = (const uint8_t *)r.body;
    uint16_t *px = nullptr;
    if (r.len > 3 && b[0] == 0xFF && b[1] == 0xD8) px = decode_jpeg(b, r.len, &w, &h);
    else if (r.len > 8 && b[0] == 0x89 && b[1] == 'P') px = decode_png(b, r.len, bg, &w, &h);
    free(r.body);
    if (!px) return false;
    lock();
    if (s_req.seq == seq) {
        free(s_photo);
        s_photo = px;
        s_photo_w = w;
        s_photo_h = h;
        s_res.has_photo = true;
        strlcpy(s_res.photo_credit, credit, sizeof(s_res.photo_credit));
        s_res.gen++;
        px = nullptr;
    }
    unlock();
    free(px);
    return true;
}

/* Wikipedia REST summary: intro text (into tmp.text) and the thumbnail URL */
static bool wiki_summary(https_conn_t *c, const char *title, acinfo_t &tmp, char *thumb, size_t tn)
{
    thumb[0] = 0;
    if (!title || !title[0]) return false;
    char enc[96], url[160];
    urlenc(title, enc, sizeof(enc));
    snprintf(url, sizeof(url), "https://en.wikipedia.org/api/rest_v1/page/summary/%s", enc);
    https_resp_t r = {};
    bool ok = https_request(c, url, nullptr, nullptr, nullptr, JSON_MAX, &r) && r.status == 200 && r.body;
    if (ok) {
        const char *b = r.body, *e = r.body + r.len;
        jget(b, e, "extract", tmp.text, sizeof(tmp.text));
        jget(b, e, "title", tmp.wiki_title, sizeof(tmp.wiki_title));
        const char *tb, *te;
        if (jobj(b, e, "thumbnail", &tb, &te)) jget(tb, te, "source", thumb, tn);
    } else {
        ESP_LOGW(TAG, "wikipedia %s: HTTP %d", title, r.status);
    }
    free(r.body);
    return ok;
}

/* "Lyon (LYS), France - Lyon Saint-Exupery Airport" */
static void airport(const char *b, const char *e, char *out, size_t n)
{
    char city[40], iata[8], country[32], name[64];
    jget(b, e, "municipality", city, sizeof(city));
    jget(b, e, "iata_code", iata, sizeof(iata));
    jget(b, e, "country_name", country, sizeof(country));
    jget(b, e, "name", name, sizeof(name));
    strlcpy(out, city[0] ? city : name, n);
    if (iata[0]) {
        strlcat(out, " (", n);
        strlcat(out, iata, n);
        strlcat(out, ")", n);
    }
    if (country[0]) {
        strlcat(out, ", ", n);
        strlcat(out, country, n);
    }
    if (city[0] && name[0]) {
        strlcat(out, " - ", n);
        strlcat(out, name, n);
    }
}

static bool parse_route(const char *rb, const char *re, acinfo_t &tmp)
{
    const char *ob, *oe, *xb, *xe;
    if (!jobj(rb, re, "flightroute", &ob, &oe)) return false;
    if (jobj(ob, oe, "airline", &xb, &xe)) jget(xb, xe, "name", tmp.airline, sizeof(tmp.airline));
    if (jobj(ob, oe, "origin", &xb, &xe)) airport(xb, xe, tmp.from, sizeof(tmp.from));
    if (jobj(ob, oe, "destination", &xb, &xe)) airport(xb, xe, tmp.to, sizeof(tmp.to));
    return true;
}

static void serve_aircraft(https_conn_t *c, uint32_t seq, uint32_t icao, const char *cs, const char *type, uint32_t bg)
{
    acinfo_t tmp = {};
    tmp.kind = ACI_AIRCRAFT;
    tmp.key = icao;
    tmp.state = ACI_LOADING;
    char url[160], photo[200] = "";
    char csq[12];
    urlenc(cs, csq, sizeof(csq));
    snprintf(url, sizeof(url), "https://api.adsbdb.com/v0/aircraft/%06lx%s%s", (unsigned long)icao,
             cs[0] ? "?callsign=" : "", csq);
    https_resp_t r = {};
    bool any = false, route = false;
    if (https_request(c, url, nullptr, nullptr, nullptr, JSON_MAX, &r) && r.body) {
        /* {"response":{"aircraft":{...},"flightroute":{...}}} or {"response":"unknown aircraft"} */
        const char *b = r.body, *e = r.body + r.len, *rb, *re, *ob, *oe;
        if (r.status == 200 && jobj(b, e, "response", &rb, &re)) {
            if (jobj(rb, re, "aircraft", &ob, &oe)) {
                jget(ob, oe, "type", tmp.model, sizeof(tmp.model));
                jget(ob, oe, "manufacturer", tmp.maker, sizeof(tmp.maker));
                jget(ob, oe, "registered_owner", tmp.owner, sizeof(tmp.owner));
                jget(ob, oe, "registered_owner_country_name", tmp.owner_country, sizeof(tmp.owner_country));
                jget(ob, oe, "url_photo_thumbnail", photo, sizeof(photo));
                any = true;
            }
            route = parse_route(rb, re, tmp);
        }
    } else {
        snprintf(tmp.msg, sizeof(tmp.msg), "adsbdb.com did not answer (HTTP %d)", r.status);
    }
    free(r.body);
    r = {};
    /* aircraft unknown there: the route may still be known by callsign */
    if (!route && cs[0] && !stale(seq)) {
        snprintf(url, sizeof(url), "https://api.adsbdb.com/v0/callsign/%s", csq);
        if (https_request(c, url, nullptr, nullptr, nullptr, JSON_MAX, &r) && r.status == 200 && r.body) {
            const char *rb, *re;
            if (jobj(r.body, r.body + r.len, "response", &rb, &re)) route = parse_route(rb, re, tmp);
        }
    }
    any = any || route;
    if (!any && !tmp.msg[0]) snprintf(tmp.msg, sizeof(tmp.msg), "Not in the adsbdb.com database");
    free(r.body);
    if (stale(seq)) return;
    publish(seq, tmp);

    /* a photo of this very aircraft, else the type's Wikipedia picture */
    bool pic = photo[0] && fetch_picture(c, seq, photo, bg, "Photo: airport-data.com");
    if (stale(seq)) return;
    const ac_type_t *t = actype_find(type);
    if (t) {
        char title[64], thumb[220];
        actype_wiki_title(t, title, sizeof(title));
        if (wiki_summary(c, title, tmp, thumb, sizeof(thumb))) any = true;
        if (stale(seq)) return;
        publish(seq, tmp);
        if (!pic && thumb[0]) fetch_picture(c, seq, thumb, bg, "Picture: Wikipedia");
    }
    if (stale(seq)) return;
    tmp.state = any || t ? ACI_DONE : ACI_FAIL;
    publish(seq, tmp);
}

static void serve_sat(https_conn_t *c, uint32_t seq, uint32_t norad, bool starlink, uint32_t bg)
{
    acinfo_t tmp = {};
    tmp.kind = ACI_SAT;
    tmp.key = norad;
    tmp.state = ACI_LOADING;
    const sat_info_t *si = satinfo_find(norad, starlink);
    char thumb[220] = "";
    bool ok = si && wiki_summary(c, si->wiki, tmp, thumb, sizeof(thumb));
    if (stale(seq)) return;
    if (si && !ok) snprintf(tmp.msg, sizeof(tmp.msg), "Wikipedia did not answer");
    publish(seq, tmp);
    if (thumb[0]) fetch_picture(c, seq, thumb, bg, "Picture: Wikipedia");
    if (stale(seq)) return;
    tmp.state = ok || !si ? ACI_DONE : ACI_FAIL;
    publish(seq, tmp);
}

bool acinfo_service(https_conn_t *conn)
{
    lock();
    if (s_req.seq == s_served) {
        unlock();
        return false;
    }
    s_served = s_req.seq;
    uint32_t seq = s_req.seq;
    uint8_t kind = s_req.kind;
    uint32_t key = s_req.key, bg = s_req.bg;
    char cs[9], type[5];
    strlcpy(cs, s_req.callsign, sizeof(cs));
    strlcpy(type, s_req.type, sizeof(type));
    bool starlink = s_req.starlink;
    unlock();
    if (kind == ACI_AIRCRAFT) serve_aircraft(conn, seq, key, cs, type, bg);
    else if (kind == ACI_SAT) serve_sat(conn, seq, key, starlink, bg);
    else return false;
    return true;
}
