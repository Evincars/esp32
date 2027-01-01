#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/time.h>

#include "app_settings.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "acinfo.h"
#include "flights.h"
#include "maptiles.h"
#include "resman.h"
#include "sats.h"
#include "ui.h"
#include "units.h"
#include "esp_attr.h"
#include "wifi_mgr.h"

#define MAP_W 320
#define MAP_H UI_CONTENT_H
#define BTN 26
#define HIT_PX 20       /* tap radius for picking an aircraft */
#define LABEL_MAX 30    /* above this many aircraft only the selected one is labelled */
#define VECTOR_S 60     /* velocity vector length: where it will be in a minute */
#define GLIDE_S 4.0f    /* a new report slides an aircraft over this long instead of jumping */
#define ZOOM_SAVE_TICKS 12 /* zoom written to NVS ~3 s after the last change */
#define ALERT_N 64
#define DRAG_START_PX 8 /* finger travel before a press becomes a pan (resistive panels jitter) */
#define REFETCH_TICKS 4 /* ask adsb.lol ~1 s after a pan ends, if the view left the covered area */
#define SAT_COL 0xff5fb8 /* satellites: pink, away from the altitude ramp */

/* one glide offset per aircraft of the current list (same order) */
typedef struct {
    float dlat, dlon;
} glide_t;

static struct {
    lv_obj_t *content, *img, *overlay, *status, *credit, *center, *card, *card_l1, *card_l2, *card_l3;
    lv_image_dsc_t dsc[2];
    int dsc_next;
    fl_frame_t frame;
    bool have_frame;
    flight_t *list; /* FL_MAX, PSRAM */
    flight_t *next; /* FL_MAX, PSRAM: the fetch being compared with `list` */
    glide_t *glide; /* FL_MAX, PSRAM */
    int n;
    int64_t fetched_us;
    uint32_t sel;   /* selected ICAO, 0 = none */
    uint32_t sel_sat; /* selected satellite (NORAD), 0 = none */
    int zoom, style;
    bool view_changed;
    uint32_t zoom_tick; /* tick of the last zoom change, 0 = saved */
    uint32_t ticks;
    bool start_failed;
    lv_obj_t *home_btn;
    int img_scale;        /* current scale of the map image (256 = 1:1) */
    /* panning: press, then drag the map */
    struct {
        bool down, moved;
        lv_point_t p0;
        double cx0, cy0;  /* view centre (world px) when the press started */
    } drag;
    uint32_t refetch_tick; /* 0 = none pending */
    /* satellites (copied from the worker) */
    sat_pos_t *sats;      /* SAT_MAX, PSRAM */
    int nsats;
    int64_t sats_ms;
    sat_track_t *trk;     /* SAT_TRACK_MAX, PSRAM */
    int ntrk;
    uint32_t trk_gen;
} S EXT_RAM_BSS_ATTR;

/* where the map looks: kept while the firmware runs, so the keyboard or a
   trip to another screen does not throw the panned view away */
static struct {
    bool panned;
    double lat, lon;
} s_view = {false, 0, 0};

/* aircraft already announced (kept across visits of the screen, so leaving and
   coming back does not repeat them; an aircraft that leaves the list is
   forgotten and announced again when it returns) */
enum { AL_EMERG = 1, AL_WATCH = 2, AL_ZONE = 4 };
static struct {
    uint32_t icao;
    uint8_t kinds;
} s_alerted[ALERT_N] EXT_RAM_BSS_ATTR;

/* ---------------- helpers ---------------- */

static const char *compass(float deg)
{
    static const char *D[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    int i = (int)((deg + 22.5f) / 45.0f) & 7;
    return D[i];
}

static void fmt_alt(char *b, size_t n, const flight_t &f)
{
    if (f.ground) snprintf(b, n, "ground");
    else if (f.alt_ft == FL_ALT_NONE) snprintf(b, n, "alt ?");
    else {
        u_alt_ft(b, n, std::clamp<int>(f.alt_ft, -9999, 99999));
    }
}

static const char *name_of(const flight_t &f, char *b, size_t n)
{
    if (f.flight[0]) return f.flight;
    if (f.reg[0]) return f.reg;
    snprintf(b, n, "%06lX", (unsigned long)f.icao);
    return b;
}

static void fmt_dur(char *b, size_t n, float s)
{
    int t = std::clamp((int)(s + 0.5f), 0, 99 * 3600);
    if (t >= 3600) snprintf(b, n, "%dh%02d", t / 3600, t / 60 % 60);
    else snprintf(b, n, "%d:%02d", t / 60, t % 60);
}

/* altitude ramp: amber (low) - green - cyan - violet (cruise) */
static lv_color_t alt_color(const flight_t &f)
{
    if (f.emergency) return UI_COL_BAD;
    if (f.ground) return lv_color_hex(0x9aa0a6);
    if (f.alt_ft == FL_ALT_NONE) return lv_color_hex(0xd0d4da);
    static const struct { int ft; uint32_t c; } R[] = {
        {0, 0xffb000}, {10000, 0x3ccb8b}, {25000, 0x4cc3ff}, {40000, 0xc58bff}};
    int a = std::max<int>(0, f.alt_ft);
    for (int i = 1; i < 4; i++) {
        if (a <= R[i].ft) {
            int mix = (a - R[i - 1].ft) * 255 / (R[i].ft - R[i - 1].ft);
            return lv_color_mix(lv_color_hex(R[i].c), lv_color_hex(R[i - 1].c), (uint8_t)mix);
        }
    }
    return lv_color_hex(R[3].c);
}

static bool light_map(void)
{
    return S.style == MAP_STYLE_LIGHT || S.style == MAP_STYLE_OSM;
}

static lv_color_t ink(void)
{
    return light_map() ? lv_color_hex(0x1b1f24) : UI_COL_TEXT;
}

static uint16_t bg565(void)
{
    lv_color_t c = UI_COL_BG;
    return map_rgb565(c.red, c.green, c.blue);
}

static bool view_center(double *lat, double *lon);

/* radius (nm) the current view needs: its half diagonal */
static int view_radius_nm(void)
{
    double lat = 50, lon = 0;
    view_center(&lat, &lon);
    double half_diag_px = sqrt((MAP_W / 2.0) * (MAP_W / 2.0) + (MAP_H / 2.0) * (MAP_H / 2.0));
    double km = half_diag_px * map_m_per_px(lat, S.zoom) / 1000.0;
    return std::clamp((int)(km / 1.852) + 1, 5, FL_RADIUS_MAX_NM);
}

/* Middle of the view: your location, or wherever the map was dragged to. */
static bool view_center(double *lat, double *lon)
{
    if (s_view.panned) {
        *lat = s_view.lat;
        *lon = s_view.lon;
        return true;
    }
    flights_status_t st;
    flights_status(&st);
    if (!st.have_loc) return false;
    *lat = st.lat;
    *lon = st.lon;
    return true;
}

/* World-pixel origin of the screen (same rule the worker renders frames with).
   The map image is moved / scaled to match it, so a pan or zoom shows at once
   and the new frame replaces it when the worker has drawn it. */
static bool view_origin(double *ox, double *oy, int *z)
{
    double lat, lon, x, y;
    if (!view_center(&lat, &lon)) return false;
    map_world_px(lat, lon, S.zoom, &x, &y);
    *ox = floor(x) - MAP_W / 2;
    *oy = floor(y) - MAP_H / 2;
    *z = S.zoom;
    return true;
}

static void place_image(void)
{
    double ox, oy;
    int z;
    if (!S.have_frame || !view_origin(&ox, &oy, &z)) return;
    int dz = z - S.frame.z;
    if (dz < -2 || dz > 2) {
        lv_obj_add_flag(S.img, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    double k = ldexp(1.0, dz);
    int scale = (int)(256 * k);
    if (scale != S.img_scale) {
        lv_image_set_scale(S.img, (uint32_t)scale);
        S.img_scale = scale;
    }
    lv_obj_set_pos(S.img, (int32_t)lround(S.frame.ox * k - ox), (int32_t)lround(S.frame.oy * k - oy));
    lv_obj_remove_flag(S.img, LV_OBJ_FLAG_HIDDEN);
}

static float since_fetch_s(void)
{
    if (!S.fetched_us) return 0;
    return (float)((esp_timer_get_time() - S.fetched_us) / 1000000.0);
}

/* Where list entry i is drawn `extra_s` seconds after the fetch: moved on from
   its report (bending with a reported turn), plus what is left of the glide
   from where it was drawn before this report came in. */
static void dead_reckon(int i, float extra_s, double *lat, double *lon, float *trk = nullptr)
{
    const flight_t &f = S.list[i];
    fl_position_at(f, f.age_s + extra_s, lat, lon, trk);
    float k = 1.0f - since_fetch_s() / GLIDE_S;
    if (k > 0 && S.glide) {
        *lat += S.glide[i].dlat * k;
        *lon += S.glide[i].dlon * k;
    }
}

static bool hidden(const flight_t &f)
{
    return g_settings.fl_hide_gnd && f.ground;
}

static const flight_t *find_sel(void)
{
    for (int i = 0; i < S.n; i++)
        if (S.list[i].icao == S.sel) return &S.list[i];
    return nullptr;
}

/* ---------------- overlay drawing ---------------- */

static void draw_plane(lv_layer_t *layer, int32_t cx, int32_t cy, float track, lv_color_t col, bool big)
{
    /* arrowhead pointing along the track: two triangles sharing the spine */
    const float sc = big ? 1.35f : 1.0f;
    const float P[4][2] = {{0, -7}, {-5, 6}, {0, 3}, {5, 6}};
    float s = sinf(track * (float)M_PI / 180.0f), c = cosf(track * (float)M_PI / 180.0f);
    int32_t X[4], Y[4];
    for (int i = 0; i < 4; i++) {
        float x = P[i][0] * sc, y = P[i][1] * sc;
        X[i] = cx + (int32_t)lroundf(x * c - y * s);
        Y[i] = cy + (int32_t)lroundf(x * s + y * c);
    }
    lv_draw_triangle_dsc_t t;
    lv_draw_triangle_dsc_init(&t);
    t.bg_color = col;
    t.bg_opa = LV_OPA_COVER;
    const int tris[2][3] = {{0, 1, 2}, {0, 2, 3}};
    for (auto &tr : tris) {
        for (int k = 0; k < 3; k++) {
            t.p[k].x = X[tr[k]];
            t.p[k].y = Y[tr[k]];
        }
        lv_draw_triangle(layer, &t);
    }
}

static void draw_ring(lv_layer_t *layer, int32_t cx, int32_t cy, int32_t r, lv_color_t col, lv_opa_t opa, int w)
{
    lv_draw_arc_dsc_t a;
    lv_draw_arc_dsc_init(&a);
    a.center.x = cx;
    a.center.y = cy;
    a.radius = (uint16_t)r;
    a.start_angle = 0;
    a.end_angle = 360;
    a.width = w;
    a.color = col;
    a.opa = opa;
    lv_draw_arc(layer, &a);
}

static void draw_text(lv_layer_t *layer, int32_t x, int32_t y, const char *txt, lv_color_t col,
                      const lv_font_t *font = &lv_font_montserrat_10)
{
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = font;
    d.color = col;
    d.text = txt;
    d.text_local = 1;
    lv_area_t a = {x, y, x + 90, y + 14};
    lv_draw_label(layer, &d, &a);
}

/* ---------------- the map scene ---------------- */
/* LVGL renders the screen in 20-line strips and calls the overlay's draw
   callback once per strip. Projecting 200 aircraft (double maths, done in
   software on this chip) and the satellite tracks in every strip took the
   whole LVGL core. So the scene is projected once (redraw() marks it stale,
   the first strip that draws rebuilds it) and each strip only draws what
   crosses it. Coordinates are relative to the overlay's top-left corner. */

enum { SC_VEC = 1, SC_ARROW = 2, SC_SEL = 4, SC_WATCH = 8, SC_LABEL = 16, SC_CPA = 32 };
typedef struct {
    uint32_t icao;
    int16_t x, y, vx, vy, cx, cy;
    float trk;
    lv_color_t col;
    uint8_t fl;
    char label[28];
} sc_ac_t;

enum { SS_BODY, SS_DOT, SS_EDGE };
typedef struct {
    int16_t x, y;            /* position (edge markers: the tip area) */
    int16_t t[6];            /* edge marker triangle */
    int16_t lx, ly;          /* label */
    lv_color_t col;
    uint8_t kind;
    bool sel;
    uint32_t norad;
    char label[24];
} sc_sat_t;

typedef struct {
    int16_t x0, y0, x1, y1;
    bool past;
} sc_seg_t;

#define SC_SEG_MAX (SAT_TRACK_MAX * SAT_TRACK_N)

static struct {
    bool dirty, have;
    int16_t hx, hy, zone_r;
    int nring;
    int16_t ring_r[4];
    char ring_lb[4][12];
    sc_ac_t *ac; /* FL_MAX, PSRAM */
    int nac;
    sc_sat_t *sat; /* SAT_MAX, PSRAM */
    int nsat;
    sc_seg_t *seg; /* SC_SEG_MAX, PSRAM */
    int nseg;
} SC EXT_RAM_BSS_ATTR;

static bool s_sats_in_view; /* something fast is on screen: redraw more often */

static void redraw(void)
{
    SC.dirty = true;
    if (S.overlay) lv_obj_invalidate(S.overlay);
}

static int16_t c16(double v)
{
    return (int16_t)std::clamp(lround(v), -30000L, 30000L);
}

/* Pulls a far-away line end closer along the same direction: at high zoom a
   minute of flight is thousands of pixels, and clamping x and y separately would
   turn the line. The start is on the screen, so nothing visible changes. */
static void shorten(double x0, double y0, double *x1, double *y1)
{
    double len = std::max(fabs(*x1 - x0), fabs(*y1 - y0));
    if (len <= 2000) return;
    *x1 = x0 + (*x1 - x0) * 2000 / len;
    *y1 = y0 + (*y1 - y0) * 2000 / len;
}

static int64_t unix_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* "ISS (ZARYA)" -> "ISS", "NOAA 20 (JPSS-1)" -> "NOAA 20" */
static void sat_short(const char *name, char *b, size_t n)
{
    size_t k = 0;
    for (const char *c = name; *c && k + 1 < n; c++) {
        if (*c == '(' || (*c == ' ' && c[1] == '(')) break;
        b[k++] = *c;
    }
    b[k] = 0;
}

/* moved on from the worker's last update (it refreshes them every 2 s) */
static void sat_now(const sat_pos_t &p, double dt, double *lat, double *lon)
{
    dt = std::clamp(dt, 0.0, 60.0);
    *lat = p.lat + p.dlat * dt;
    double lo = p.lon + p.dlon * dt;
    *lon = lo > 180 ? lo - 360 : lo < -180 ? lo + 360 : lo;
}

/* Liang-Barsky: cuts a segment to a rectangle; false when it misses it */
static bool clip_seg(double &x0, double &y0, double &x1, double &y1, double xmin, double ymin, double xmax, double ymax)
{
    double t0 = 0, t1 = 1, dx = x1 - x0, dy = y1 - y0;
    const double P[4] = {-dx, dx, -dy, dy}, Q[4] = {x0 - xmin, xmax - x0, y0 - ymin, ymax - y0};
    for (int i = 0; i < 4; i++) {
        if (P[i] == 0) {
            if (Q[i] < 0) return false;
            continue;
        }
        double r = Q[i] / P[i];
        if (P[i] < 0) {
            if (r > t1) return false;
            t0 = std::max(t0, r);
        } else {
            if (r < t0) return false;
            t1 = std::min(t1, r);
        }
    }
    double nx = x0 + t0 * dx, ny = y0 + t0 * dy;
    x1 = x0 + t1 * dx;
    y1 = y0 + t1 * dy;
    x0 = nx;
    y0 = ny;
    return true;
}

static void build_sats(double ox, double oy, int z)
{
    SC.nsat = SC.nseg = 0;
    s_sats_in_view = false;
    if (!g_settings.sat_on || !S.sats || !S.trk || !SC.sat || !SC.seg) return;
    lv_color_t sc = lv_color_hex(SAT_COL), dim = lv_color_mix(sc, lv_color_hex(0x30343a), 120);
    auto proj = [&](double lat, double lon, double *x, double *y) {
        map_world_px(lat, lon, z, x, y);
        *x -= ox;
        *y -= oy;
    };
    int64_t now_ms = unix_ms();

    /* ground tracks of the listed objects: faint behind, brighter ahead */
    for (int t = 0; t < S.ntrk; t++) {
        const sat_track_t &tr = S.trk[t];
        for (int k = 1; k < tr.n && SC.nseg < SC_SEG_MAX; k++) {
            if (fabsf(tr.pt[k][1] - tr.pt[k - 1][1]) > 180) continue; /* antimeridian */
            double x0, y0, x1, y1;
            proj(tr.pt[k - 1][0], tr.pt[k - 1][1], &x0, &y0);
            proj(tr.pt[k][0], tr.pt[k][1], &x1, &y1);
            if (!clip_seg(x0, y0, x1, y1, -4, -4, MAP_W + 4, MAP_H + 4)) continue;
            SC.seg[SC.nseg++] = {c16(x0), c16(y0), c16(x1), c16(y1),
                                 (tr.t0 + (int64_t)k * SAT_TRACK_STEP) * 1000 < now_ms};
        }
    }

    double dt = (now_ms - S.sats_ms) / 1000.0;
    const char *labelled[8];
    int nlab = 0;
    for (int i = 0; i < S.nsats && SC.nsat < SAT_MAX; i++) {
        const sat_pos_t &p = S.sats[i];
        double lat, lon, x, y;
        sat_now(p, dt, &lat, &lon);
        proj(lat, lon, &x, &y);
        bool in = x >= -10 && x <= MAP_W + 10 && y >= -10 && y <= MAP_H + 10;
        bool sel = S.sel_sat == p.norad;
        sc_sat_t s = {};
        s.col = p.sunlit ? sc : dim;
        s.norad = p.norad;
        s.sel = sel;
        s.x = c16(x);
        s.y = c16(y);
        if (p.kind == SAT_K_STARLINK) {
            if (!in) continue;
            s_sats_in_view = true;
            s.kind = SS_DOT;
            if (!p.sunlit) s.col = dim;
            else s.col = lv_color_white();
            bool seen = false;
            for (int k = 0; k < nlab && !seen; k++) seen = !strcmp(labelled[k], p.launch);
            if ((!seen && nlab < 8) || sel) {
                if (!seen && nlab < 8) labelled[nlab++] = p.launch;
                snprintf(s.label, sizeof(s.label), "Starlink train");
                s.lx = s.x + 5;
                s.ly = s.y + 2;
            }
            SC.sat[SC.nsat++] = s;
            continue;
        }
        char nm[16];
        sat_short(p.name, nm, sizeof(nm));
        if (p.el > 0) snprintf(s.label, sizeof(s.label), "%s %d\xC2\xB0", nm, (int)p.el);
        else snprintf(s.label, sizeof(s.label), "%s", nm);
        if (in) {
            s_sats_in_view = true;
            s.kind = SS_BODY;
            s.lx = s.x + 6;
            s.ly = s.y + 4;
            SC.sat[SC.nsat++] = s;
        } else if (p.el > 0) {
            /* above your horizon but off the map: a marker on the edge, pointing at it */
            double cx = MAP_W / 2.0, cy = MAP_H / 2.0, vx = x - cx, vy = y - cy;
            double len = sqrt(vx * vx + vy * vy);
            if (len < 1) continue;
            double kx = vx ? ((vx > 0 ? MAP_W - 10 : 10) - cx) / vx : 1e9;
            double ky = vy ? ((vy > 0 ? MAP_H - 10 : 10) - cy) / vy : 1e9;
            double k = std::min(fabs(kx), fabs(ky));
            double ex = cx + vx * k, ey = cy + vy * k, ux = vx / len, uy = vy / len;
            s.kind = SS_EDGE;
            s.x = c16(ex);
            s.y = c16(ey);
            s.t[0] = c16(ex + ux * 7);
            s.t[1] = c16(ey + uy * 7);
            s.t[2] = c16(ex - uy * 5);
            s.t[3] = c16(ey + ux * 5);
            s.t[4] = c16(ex + uy * 5);
            s.t[5] = c16(ey - ux * 5);
            s.lx = (int16_t)std::clamp((int)lround(ex - ux * 14) - 24, 2, MAP_W - 64);
            s.ly = (int16_t)std::clamp((int)lround(ey - uy * 14) - 6, 14, MAP_H - 26);
            SC.sat[SC.nsat++] = s;
        }
    }
}

static void build_scene(void)
{
    SC.dirty = false;
    SC.have = false;
    SC.nac = SC.nsat = SC.nseg = 0;
    double ox, oy;
    int z;
    if (!SC.ac || !view_origin(&ox, &oy, &z)) return;
    flights_status_t st;
    flights_status(&st);
    if (!st.have_loc) return;
    SC.have = true;

    auto project = [&](double lat, double lon, double *sx, double *sy) {
        map_world_px(lat, lon, z, sx, sy);
        *sx -= ox;
        *sy -= oy;
    };
    double hx, hy;
    project(st.lat, st.lon, &hx, &hy);
    SC.hx = c16(hx);
    SC.hy = c16(hy);
    double px_per_km = 1000.0 / map_m_per_px(st.lat, z);
    double px_per_unit = px_per_km * u_km_per_unit();
    static const int STEPS[] = {1, 2, 5, 10, 20, 50, 100, 200, 500};
    int step = STEPS[8];
    for (int s : STEPS)
        if (s * px_per_unit >= 45) {
            step = s;
            break;
        }
    SC.nring = 0;
    for (int k = 1; k <= 4; k++) {
        int32_t r = (int32_t)(k * step * px_per_unit);
        if (r > 300) break;
        SC.ring_r[SC.nring] = (int16_t)r;
        snprintf(SC.ring_lb[SC.nring], sizeof(SC.ring_lb[0]), "%d %s", k * step, u_dist_unit());
        SC.nring++;
    }
    int32_t zr = g_settings.fl_zone_km ? (int32_t)(g_settings.fl_zone_km * px_per_km) : 0;
    SC.zone_r = zr >= 6 && zr < 600 ? (int16_t)zr : 0;

    build_sats(ox, oy, z);

    float dt = since_fetch_s();
    bool labels = g_settings.fl_labels && S.n <= LABEL_MAX;
    for (int pass = 0; pass < 2; pass++) { /* selected aircraft last, on top */
        for (int i = 0; i < S.n && SC.nac < FL_MAX; i++) {
            const flight_t &f = S.list[i];
            bool sel = f.icao == S.sel;
            if ((pass == 1) != sel || hidden(f)) continue;
            double lat, lon, x, y;
            float trk;
            dead_reckon(i, dt, &lat, &lon, &trk);
            project(lat, lon, &x, &y);
            if (x < -20 || x > MAP_W + 20 || y < -20 || y > MAP_H + 20) continue;
            sc_ac_t &a = SC.ac[SC.nac++];
            a.icao = f.icao;
            a.x = c16(x);
            a.y = c16(y);
            a.vx = a.cx = a.x;
            a.vy = a.cy = a.y;
            a.trk = trk;
            a.col = alt_color(f);
            a.fl = 0;
            bool watched = fl_watch_match(f, g_settings.fl_watch);
            if (f.has_track && !f.ground && f.gs_kt >= 30) {
                /* where it will be in a minute (same path, glide included) */
                double la2, lo2, x2, y2;
                dead_reckon(i, dt + VECTOR_S, &la2, &lo2);
                project(la2, lo2, &x2, &y2);
                shorten(x, y, &x2, &y2);
                a.vx = c16(x2);
                a.vy = c16(y2);
                a.fl |= SC_VEC;
            }
            if (f.has_track && !f.ground) a.fl |= SC_ARROW;
            if (watched) a.fl |= SC_WATCH;
            if (sel) {
                a.fl |= SC_SEL;
                double t = f.cpa_s - dt;
                if (f.cpa_s > 0 && t > 0) {
                    /* dashed line to the closest point of approach */
                    double d = f.gs_kt * 0.514444 * std::min(t, 3600.0), tr = f.track * M_PI / 180.0, x2, y2;
                    project(lat + d * cos(tr) / 111320.0, lon + d * sin(tr) / (111320.0 * cos(lat * M_PI / 180.0)), &x2,
                            &y2);
                    shorten(x, y, &x2, &y2);
                    a.cx = c16(x2);
                    a.cy = c16(y2);
                    a.fl |= SC_CPA;
                }
            }
            a.label[0] = 0;
            if (labels || sel || watched) {
                char nb[10], ab[16];
                fmt_alt(ab, sizeof(ab), f);
                snprintf(a.label, sizeof(a.label), "%s %s", name_of(f, nb, sizeof(nb)), ab);
                a.fl |= SC_LABEL;
            }
        }
    }
}

/* does the box (overlay-relative, inclusive) cross the strip being drawn? */
static bool crosses(const lv_area_t &clip, const lv_area_t &area, int32_t x1, int32_t y1, int32_t x2, int32_t y2)
{
    return area.x1 + x2 >= clip.x1 && area.x1 + x1 <= clip.x2 && area.y1 + y2 >= clip.y1 && area.y1 + y1 <= clip.y2;
}

/* does a circle outline (centre overlay-relative) pass through the strip? A
   big ring fully around the strip would otherwise be masked pixel by pixel */
static bool ring_crosses(const lv_area_t &clip, const lv_area_t &area, int32_t cx, int32_t cy, int32_t r, int32_t w)
{
    int64_t x = area.x1 + cx, y = area.y1 + cy;
    int64_t nx = std::clamp<int64_t>(x, clip.x1, clip.x2) - x, ny = std::clamp<int64_t>(y, clip.y1, clip.y2) - y;
    int64_t fx = std::max(llabs(clip.x1 - x), llabs(clip.x2 - x)), fy = std::max(llabs(clip.y1 - y), llabs(clip.y2 - y));
    int64_t ro = r + w + 1, ri = std::max<int64_t>(0, r - w - 1);
    return nx * nx + ny * ny <= ro * ro && fx * fx + fy * fy >= ri * ri;
}

static void on_overlay_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_obj_t *obj = (lv_obj_t *)lv_event_get_target(e);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    if (SC.dirty) build_scene();
    if (!SC.have) return;
    const lv_area_t clip = layer->_clip_area;
    const int32_t X = area.x1, Y = area.y1;
    lv_color_t txt = ink();

    /* range rings and your watch zone */
    lv_color_t ringc = light_map() ? lv_color_hex(0x5a6370) : UI_COL_ACCENT;
    for (int k = 0; k < SC.nring; k++) {
        int32_t r = SC.ring_r[k];
        if (ring_crosses(clip, area, SC.hx, SC.hy, r, 1)) draw_ring(layer, X + SC.hx, Y + SC.hy, r, ringc, LV_OPA_40, 1);
        if (crosses(clip, area, SC.hx, SC.hy - r - 12, SC.hx + 60, SC.hy - r + 2))
            draw_text(layer, X + SC.hx + 3, Y + SC.hy - r - 12, SC.ring_lb[k], ringc);
    }
    if (SC.zone_r) {
        int32_t r = SC.zone_r;
        lv_color_t zc = lv_color_hex(0xffb000);
        if (ring_crosses(clip, area, SC.hx, SC.hy, r, 2))
            draw_ring(layer, X + SC.hx, Y + SC.hy, r, zc, LV_OPA_70, 2);
        int32_t lx = SC.hx - r * 7 / 10 - 30, ly = SC.hy + r * 7 / 10 + 2;
        if (crosses(clip, area, lx, ly, lx + 90, ly + 14)) {
            char b[24], d[16];
            u_dist(d, sizeof(d), g_settings.fl_zone_km, -1);
            snprintf(b, sizeof(b), "zone %s", d);
            draw_text(layer, X + lx, Y + ly, b, zc);
        }
    }
    /* you: crosshair */
    if (crosses(clip, area, SC.hx - 7, SC.hy - 7, SC.hx + 7, SC.hy + 7)) {
        lv_draw_line_dsc_t ld;
        lv_draw_line_dsc_init(&ld);
        ld.color = UI_COL_ACCENT;
        ld.width = 2;
        ld.p1.x = X + SC.hx - 6; ld.p1.y = Y + SC.hy; ld.p2.x = X + SC.hx + 6; ld.p2.y = Y + SC.hy;
        lv_draw_line(layer, &ld);
        ld.p1.x = X + SC.hx; ld.p1.y = Y + SC.hy - 6; ld.p2.x = X + SC.hx; ld.p2.y = Y + SC.hy + 6;
        lv_draw_line(layer, &ld);
    }

    /* satellites: tracks, then the objects */
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = lv_color_hex(SAT_COL);
    for (int i = 0; i < SC.nseg; i++) {
        const sc_seg_t &s = SC.seg[i];
        if (!crosses(clip, area, std::min(s.x0, s.x1) - 2, std::min(s.y0, s.y1) - 2, std::max(s.x0, s.x1) + 2,
                     std::max(s.y0, s.y1) + 2))
            continue;
        d.opa = s.past ? LV_OPA_30 : LV_OPA_70;
        d.width = s.past ? 1 : 2;
        d.p1.x = X + s.x0; d.p1.y = Y + s.y0; d.p2.x = X + s.x1; d.p2.y = Y + s.y1;
        lv_draw_line(layer, &d);
    }
    lv_draw_rect_dsc_t r;
    lv_draw_rect_dsc_init(&r);
    for (int i = 0; i < SC.nsat; i++) {
        const sc_sat_t &s = SC.sat[i];
        if (s.kind == SS_DOT) {
            if (crosses(clip, area, s.x - 2, s.y - 2, s.x + 2, s.y + 2)) {
                r.bg_color = s.col;
                r.radius = LV_RADIUS_CIRCLE;
                lv_area_t a = {X + s.x - 2, Y + s.y - 2, X + s.x + 2, Y + s.y + 2};
                lv_draw_rect(layer, &r, &a);
            }
        } else if (s.kind == SS_BODY) {
            if (crosses(clip, area, s.x - 13, s.y - 13, s.x + 13, s.y + 13)) {
                lv_draw_line_dsc_t pl;
                lv_draw_line_dsc_init(&pl);
                pl.color = s.col;
                pl.width = 3;
                pl.p1.x = X + s.x - 9; pl.p1.y = Y + s.y; pl.p2.x = X + s.x + 9; pl.p2.y = Y + s.y;
                lv_draw_line(layer, &pl);
                r.bg_color = s.col;
                r.radius = 1;
                lv_area_t a = {X + s.x - 3, Y + s.y - 3, X + s.x + 3, Y + s.y + 3};
                lv_draw_rect(layer, &r, &a);
                if (s.sel) draw_ring(layer, X + s.x, Y + s.y, 12, UI_COL_ACCENT, LV_OPA_COVER, 2);
            }
        } else {
            if (crosses(clip, area, s.x - 8, s.y - 8, s.x + 8, s.y + 8)) {
                lv_draw_triangle_dsc_t tr;
                lv_draw_triangle_dsc_init(&tr);
                tr.bg_color = s.col;
                tr.bg_opa = LV_OPA_COVER;
                for (int k = 0; k < 3; k++) {
                    tr.p[k].x = X + s.t[2 * k];
                    tr.p[k].y = Y + s.t[2 * k + 1];
                }
                lv_draw_triangle(layer, &tr);
            }
        }
        if (s.label[0] && crosses(clip, area, s.lx, s.ly, s.lx + 90, s.ly + 14))
            draw_text(layer, X + s.lx, Y + s.ly, s.label, s.sel ? UI_COL_ACCENT : s.col);
    }

    /* aircraft */
    for (int i = 0; i < SC.nac; i++) {
        const sc_ac_t &a = SC.ac[i];
        bool sel = a.fl & SC_SEL;
        int32_t bx1 = std::min({(int32_t)a.x - 14, (int32_t)a.vx, (int32_t)a.cx - 4});
        int32_t by1 = std::min({(int32_t)a.y - 14, (int32_t)a.vy, (int32_t)a.cy - 4});
        int32_t bx2 = std::max({(int32_t)a.x + (a.fl & SC_LABEL ? 100 : 14), (int32_t)a.vx, (int32_t)a.cx + 4});
        int32_t by2 = std::max({(int32_t)a.y + 16, (int32_t)a.vy, (int32_t)a.cy + 4});
        if (!crosses(clip, area, bx1, by1, bx2, by2)) continue;
        int32_t x = X + a.x, y = Y + a.y;
        if (a.fl & SC_VEC) {
            lv_draw_line_dsc_t v;
            lv_draw_line_dsc_init(&v);
            v.color = a.col;
            v.width = 1;
            v.opa = LV_OPA_70;
            v.p1.x = x; v.p1.y = y; v.p2.x = X + a.vx; v.p2.y = Y + a.vy;
            lv_draw_line(layer, &v);
        }
        if ((a.fl & SC_WATCH) && !sel) draw_ring(layer, x, y, 11, lv_color_hex(0xffb000), LV_OPA_COVER, 2);
        if (sel) {
            draw_ring(layer, x, y, 12, UI_COL_ACCENT, LV_OPA_COVER, 2);
            if (a.fl & SC_CPA) {
                lv_draw_line_dsc_t v;
                lv_draw_line_dsc_init(&v);
                v.color = UI_COL_ACCENT;
                v.width = 1;
                v.dash_width = 4;
                v.dash_gap = 3;
                v.p1.x = x; v.p1.y = y; v.p2.x = X + a.cx; v.p2.y = Y + a.cy;
                lv_draw_line(layer, &v);
                draw_ring(layer, X + a.cx, Y + a.cy, 3, UI_COL_ACCENT, LV_OPA_COVER, 2);
            }
        }
        if (a.fl & SC_ARROW) {
            draw_plane(layer, x, y, a.trk, a.col, sel);
        } else {
            r.bg_color = a.col;
            r.radius = LV_RADIUS_CIRCLE;
            lv_area_t ar = {x - 3, y - 3, x + 3, y + 3};
            lv_draw_rect(layer, &r, &ar);
        }
        if (a.fl & SC_LABEL) draw_text(layer, x + 8, y + 2, a.label, sel ? UI_COL_ACCENT : txt);
    }
}

/* ---------------- selection card ---------------- */

static void fmt_when(char *b, size_t n, int64_t t);
static void fmt_hm(char *b, size_t n, int64_t t);

/* the selected satellite: what it is, where, and its next pass */
static bool update_sat_card(void)
{
    const sat_pos_t *p = nullptr;
    for (int i = 0; i < S.nsats && !p; i++)
        if (S.sats[i].norad == S.sel_sat) p = &S.sats[i];
    if (!p) return false;
    lv_obj_remove_flag(S.card, LV_OBJ_FLAG_HIDDEN);
    const char *what = sats_describe(p->norad);
    if (p->kind == SAT_K_STARLINK) lv_label_set_text_fmt(S.card_l1, "%s  launched %s", p->name, p->launch);
    else lv_label_set_text_fmt(S.card_l1, "%s  #%lu  %s", p->name, (unsigned long)p->norad, what);
    float v = sqrtf(398600.4f / (6371.0f + p->alt_km));
    char sa[16], sv[16];
    u_dist(sa, sizeof(sa), p->alt_km, 0);
    u_speed_kmh(sv, sizeof(sv), v * 3600.0);
    lv_label_set_text_fmt(S.card_l2, "alt %s  %s  %s", sa, sv, p->sunlit ? "in sunlight" : "in Earth's shadow");
    if (p->el > 0) {
        lv_label_set_text_fmt(S.card_l3, "Above you now: %d\xC2\xB0 high, look %s (%d\xC2\xB0)%s", (int)p->el,
                              sats_compass(p->az), (int)p->az, p->sunlit ? "" : " - dark, not visible");
        return true;
    }
    sat_pass_t ps[SAT_PASS_MAX];
    int n = sats_passes(ps, SAT_PASS_MAX);
    const sat_pass_t *nx = nullptr, *nv = nullptr;
    for (int i = 0; i < n; i++) {
        bool same = p->kind == SAT_K_STARLINK ? ps[i].kind == SAT_K_STARLINK && strstr(ps[i].name, p->launch)
                                               : ps[i].norad == p->norad;
        if (!same) continue;
        if (!nx) nx = &ps[i];
        if (!nv && ps[i].visible) nv = &ps[i];
    }
    char w1[24], w2[24];
    if (nv) {
        fmt_when(w1, sizeof(w1), nv->vis_start);
        lv_label_set_text_fmt(S.card_l3, "Visible %s, up to %d\xC2\xB0, %s to %s", w1, (int)nv->vis_max_el,
                              sats_compass(nv->vis_az0), sats_compass(nv->vis_az1));
    } else if (nx) {
        fmt_when(w2, sizeof(w2), nx->aos);
        lv_label_set_text_fmt(S.card_l3, "Next pass %s, max %d\xC2\xB0 (not visible)", w2, (int)nx->max_el);
    } else {
        lv_label_set_text(S.card_l3, "Below your horizon, no pass above 10\xC2\xB0 in 30 h");
    }
    return true;
}

static void update_card(void)
{
    if (S.sel_sat && update_sat_card()) return;
    const flight_t *f = S.sel ? find_sel() : nullptr;
    if (!f) {
        lv_obj_add_flag(S.card, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(S.card, LV_OBJ_FLAG_HIDDEN);
    char nb[10], ab[16];
    const char *al = fl_airline(f->flight);
    lv_label_set_text_fmt(S.card_l1, "%s%s  %s  %s%s%s", fl_watch_match(*f, g_settings.fl_watch) ? "* " : "",
                          name_of(*f, nb, sizeof(nb)), f->type[0] ? f->type : "?",
                          f->reg[0] && strcmp(f->reg, f->flight) ? f->reg : "", al[0] ? "  " : "", al);
    fmt_alt(ab, sizeof(ab), *f);
    char vr[20] = "", sp[16], dd[16];
    if (!f->ground && fabsf(f->vrate_fpm) >= 300) {
        vr[0] = vr[1] = ' ';
        u_vrate_fpm(vr + 2, sizeof(vr) - 2, f->vrate_fpm);
    }
    u_speed_kt(sp, sizeof(sp), f->gs_kt);
    u_dist(dd, sizeof(dd), f->dist_km);
    lv_label_set_text_fmt(S.card_l2, "%s  %s  %s %s%s", ab, sp, dd, compass(f->brg), vr);
    if (f->cpa_s > 0) {
        float t = f->cpa_s - since_fetch_s();
        char tb[16];
        fmt_dur(tb, sizeof(tb), std::max(t, 0.0f));
        float elev = f->alt_ft != FL_ALT_NONE && !f->ground
                         ? atan2f(f->alt_ft * 0.3048f / 1000.0f, std::max(f->cpa_km, 0.05f)) * 180.0f / (float)M_PI
                         : 0;
        char cd[16];
        u_dist(cd, sizeof(cd), f->cpa_km);
        lv_label_set_text_fmt(S.card_l3, "Closest in %s: %s %s, %d\xC2\xB0 up%s%s", tb, cd, compass(f->cpa_brg),
                              (int)elev, f->squawk[0] ? "  sq " : "", f->squawk);
    } else {
        lv_label_set_text_fmt(S.card_l3, "%s%s%s", f->ground ? "On the ground" : "Moving away / no track",
                              f->squawk[0] ? "  sq " : "", f->squawk);
    }
}

/* tap: the nearest aircraft or satellite drawn in the current scene */
static void pick_at(lv_obj_t *obj, lv_point_t p)
{
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    int32_t px = p.x - area.x1, py = p.y - area.y1;
    int32_t best_d2 = HIT_PX * HIT_PX;
    uint32_t icao = 0, norad = 0;
    for (int i = 0; i < SC.nac; i++) {
        int32_t dx = SC.ac[i].x - px, dy = SC.ac[i].y - py, d2 = dx * dx + dy * dy;
        if (d2 < best_d2) {
            best_d2 = d2;
            icao = SC.ac[i].icao;
            norad = 0;
        }
    }
    for (int i = 0; i < SC.nsat; i++) {
        int32_t dx = SC.sat[i].x - px, dy = SC.sat[i].y - py, d2 = dx * dx + dy * dy;
        if (d2 < best_d2) {
            best_d2 = d2;
            norad = SC.sat[i].norad;
            icao = 0;
        }
    }
    S.sel = icao;
    S.sel_sat = norad;
    update_card();
    redraw();
}

/* After the view moved: ask adsb.lol again only if it now shows more than the
   last query covered (saves the 500/day anonymous quota on zoom-in / small pans). */
static void refetch_if_needed(void)
{
    double lat, lon;
    if (!view_center(&lat, &lon)) return;
    if (!flights_covers(s_view.panned ? lat : NAN, s_view.panned ? lon : NAN, view_radius_nm())) flights_refresh_now();
}

static void set_panned(bool on)
{
    s_view.panned = on;
    if (on) lv_obj_remove_flag(S.home_btn, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(S.home_btn, LV_OBJ_FLAG_HIDDEN);
}

/* Press and drag pans the map (the image follows the finger, the worker
   renders the new view once the finger lifts); a tap without moving picks the
   nearest aircraft. */
static void on_overlay_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t p = {0, 0};
    if (indev) lv_indev_get_point(indev, &p);
    if (code == LV_EVENT_PRESSED) {
        double lat, lon;
        S.drag.moved = false;
        S.drag.down = view_center(&lat, &lon);
        S.drag.p0 = p;
        if (S.drag.down) map_world_px(lat, lon, S.zoom, &S.drag.cx0, &S.drag.cy0);
    } else if (code == LV_EVENT_PRESSING) {
        if (!S.drag.down) return;
        int32_t dx = p.x - S.drag.p0.x, dy = p.y - S.drag.p0.y;
        if (!S.drag.moved && dx * dx + dy * dy < DRAG_START_PX * DRAG_START_PX) return;
        S.drag.moved = true;
        double lat, lon;
        map_latlon(S.drag.cx0 - dx, S.drag.cy0 - dy, S.zoom, &lat, &lon);
        s_view.lat = std::clamp(lat, -84.0, 84.0);
        s_view.lon = lon > 180 ? lon - 360 : lon < -180 ? lon + 360 : lon;
        set_panned(true);
        place_image();
        redraw();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (S.drag.down && S.drag.moved) S.refetch_tick = S.ticks + REFETCH_TICKS;
        S.drag.down = false;
    } else if (code == LV_EVENT_CLICKED) {
        if (!S.drag.moved) pick_at((lv_obj_t *)lv_event_get_target(e), p);
    }
}

static void on_home(lv_event_t *)
{
    set_panned(false);
    place_image();
    redraw();
    refetch_if_needed();
}

/* ---------------- "what is that?" info sheet ---------------- */

/* One sheet at a time: the aircraft or satellite selected on the map, with the
   built-in plain-language description, then whatever the worker looks up
   (adsbdb.com, Wikipedia, a photo) as it arrives. */
static struct {
    lv_obj_t *body;  /* nullptr when closed */
    uint32_t key;    /* ICAO or NORAD */
    bool sat;
    uint32_t gen;    /* acinfo generation shown */
    uint16_t *px;    /* picture (taken from acinfo), PSRAM */
    int pw, ph;
    lv_image_dsc_t dsc;
    flight_t f;      /* the aircraft as it was when the sheet opened */
    sat_pos_t sp;
    acinfo_t a;      /* latest lookup result */
} IN EXT_RAM_BSS_ATTR;

static const char GLOSSARY[] =
    "Callsign - the flight's radio name. Airlines use their 3-letter code and the flight number (RYR4TK = "
    "Ryanair), private planes their registration.\n\n"
    "Registration - the aircraft's number plate. The prefix is the country: OK- Czech Republic, OM- Slovakia, "
    "D- Germany, G- United Kingdom, N United States.\n\n"
    "Type code - 4 characters for the model: A20N = Airbus A320neo, B738 = Boeing 737-800, AT76 = ATR 72-600.\n\n"
    "ICAO address (hex) - the transponder's unique 24-bit number; it stays the same whatever the callsign.\n\n"
    "Squawk - 4-digit code set by air traffic control. 7700 = emergency, 7600 = radio failure, 7500 = "
    "hijacking, 7000 = flying by sight (VFR).\n\n"
    "Altitude - from air pressure; FL350 = flight level 350 = 35 000 ft (10.7 km).\n\n"
    "ADS-B - the aircraft itself broadcasts its GPS position about once a second; volunteers' receivers "
    "collect it (adsb.lol). MLAT = position worked out from the timing at several receivers.\n\n"
    "Closest approach - where the aircraft passes nearest to you if it keeps flying straight.";

static void info_free_photo(void)
{
    if (IN.px) {
        lv_image_cache_drop(&IN.dsc);
        free(IN.px);
    }
    IN.px = nullptr;
}

static void on_info_delete(lv_event_t *e)
{
    if (lv_event_get_target(e) != IN.body) return;
    IN.body = nullptr;
    info_free_photo();
    acinfo_cancel();
}

static void on_glossary(lv_event_t *) { ui_info("Radar words explained", GLOSSARY); }

static lv_obj_t *info_card(lv_obj_t *body)
{
    lv_obj_t *c = ui_card(body);
    lv_obj_set_size(c, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, 3, 0);
    lv_obj_set_style_pad_all(c, 8, 0);
    return c;
}

static lv_obj_t *info_text(lv_obj_t *parent, const lv_font_t *font, lv_color_t col, const char *txt)
{
    lv_obj_t *l = ui_label(parent, font, col, txt);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, LV_PCT(100));
    return l;
}

/* key on the left, value wrapping in the space on the right */
static void info_row(lv_obj_t *card, const char *key, const char *val)
{
    if (!val || !val[0]) return;
    lv_obj_t *row = lv_obj_create(card);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 6, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *k = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT_DIM, key);
    lv_obj_set_width(k, 74);
    lv_obj_t *v = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, val);
    lv_label_set_long_mode(v, LV_LABEL_LONG_WRAP);
    lv_obj_set_flex_grow(v, 1);
}

/* top block: picture (or a placeholder while it loads) beside the headline */
static lv_obj_t *info_head(lv_obj_t *body, const char *loading)
{
    lv_obj_t *top = lv_obj_create(body);
    lv_obj_remove_style_all(top);
    lv_obj_set_size(top, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(top, 8, 0);
    lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    if (IN.px) {
        IN.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        IN.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        IN.dsc.header.w = (uint32_t)IN.pw;
        IN.dsc.header.h = (uint32_t)IN.ph;
        IN.dsc.header.stride = (uint32_t)IN.pw * 2;
        IN.dsc.data = (const uint8_t *)IN.px;
        IN.dsc.data_size = (uint32_t)IN.pw * IN.ph * 2;
        lv_obj_t *img = lv_image_create(top);
        lv_image_set_src(img, &IN.dsc);
        lv_obj_set_style_radius(img, UI_RADIUS, 0);
        lv_obj_set_style_clip_corner(img, true, 0);
    } else {
        lv_obj_t *ph = lv_obj_create(top);
        lv_obj_remove_style_all(ph);
        lv_obj_set_size(ph, 120, 80);
        lv_obj_set_style_radius(ph, UI_RADIUS, 0);
        lv_obj_set_style_bg_color(ph, ui_col_neutral(1), 0);
        lv_obj_set_style_bg_opa(ph, LV_OPA_COVER, 0);
        lv_obj_t *l = ui_label(ph, &lv_font_montserrat_10, UI_COL_TEXT_DIM, loading);
        lv_obj_set_width(l, 110);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(l);
    }
    lv_obj_t *col = lv_obj_create(top);
    lv_obj_remove_style_all(col);
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 2, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    return col;
}

static void info_credit(lv_obj_t *body, const char *txt)
{
    lv_obj_t *l = info_text(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, txt);
    lv_obj_set_style_pad_top(l, 2, 0);
}

static const char *info_loading_text(void)
{
    if (!flights_running()) return "Radar is not running";
    if (IN.a.state == ACI_LOADING) return "Loading picture...";
    return "No picture";
}

static void build_aircraft_info(void)
{
    const flight_t &f = IN.f;
    const acinfo_t &a = IN.a;
    const ac_type_t *t = actype_find(f.type);
    lv_obj_t *body = IN.body;

    /* headline */
    lv_obj_t *col = info_head(body, info_loading_text());
    char nb[12];
    info_text(col, &lv_font_montserrat_16, UI_COL_ACCENT, name_of(f, nb, sizeof(nb)));
    const char *al = a.airline[0] ? a.airline : fl_airline(f.flight);
    if (al[0]) info_text(col, &lv_font_montserrat_12, UI_COL_TEXT, al);
    char b[96];
    snprintf(b, sizeof(b), "%s%s%s", t ? t->name : a.maker[0] ? a.maker : "", t || a.maker[0] ? "  " : "",
             f.type[0] ? f.type : "type unknown");
    info_text(col, &lv_font_montserrat_12, UI_COL_TEXT, b);
    const char *ctry = a.owner_country[0] ? a.owner_country : ac_reg_country(f.reg);
    if (f.reg[0]) {
        snprintf(b, sizeof(b), "%s%s%s", f.reg, ctry[0] ? " - " : "", ctry);
        info_text(col, &lv_font_montserrat_10, UI_COL_TEXT_DIM, b);
    }
    if (a.state == ACI_LOADING) info_text(col, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "looking it up...");

    /* what kind of aircraft */
    ui_caption(body, "WHAT IS IT");
    lv_obj_t *c = info_card(body);
    int cls = t ? (int)t->cls : (int)ACC_UNKNOWN;
    if (!t && !strcmp(f.cat, "A7")) cls = ACC_HELI;
    info_text(c, &lv_font_montserrat_14, UI_COL_TEXT, actype_class_name(cls));
    info_text(c, &lv_font_montserrat_12, UI_COL_TEXT_DIM, actype_class_text(cls));
    if (t && t->fact) info_text(c, &lv_font_montserrat_12, UI_COL_TEXT, t->fact);

    /* this flight */
    ui_caption(body, "THIS FLIGHT");
    c = info_card(body);
    info_row(c, "From", a.from);
    info_row(c, "To", a.to);
    if (!a.from[0] && !a.to[0])
        info_row(c, "Route", a.state == ACI_LOADING ? "looking it up..." : "unknown (not in the route database)");
    char v[40], w[24];
    if (f.ground) {
        info_row(c, "Altitude", "on the ground");
    } else {
        fmt_alt(v, sizeof(v), f);
        info_row(c, "Altitude", v);
    }
    u_speed_kt(v, sizeof(v), f.gs_kt);
    info_row(c, "Speed", v);
    if (!f.ground && fabsf(f.vrate_fpm) >= 150) {
        u_vrate_fpm(w, sizeof(w), f.vrate_fpm);
        snprintf(v, sizeof(v), "%s (%s)", f.vrate_fpm > 0 ? "climbing" : "descending", w);
        info_row(c, "Vertical", v);
    }
    u_dist(w, sizeof(w), f.dist_km);
    snprintf(v, sizeof(v), "%s %s of you", w, compass(f.brg));
    info_row(c, "Distance", v);
    if (f.squawk[0]) {
        const char *sqt = ac_squawk_text(f.squawk);
        size_t sl = strlen(f.squawk);
        if (!strncmp(sqt, f.squawk, sl) && !strncmp(sqt + sl, " = ", 3)) sqt += sl + 3; /* "7700 = EMERGENCY..." */
        snprintf(b, sizeof(b), "%s - %s", f.squawk, sqt);
        info_row(c, "Squawk", b);
    }

    /* the airframe */
    ui_caption(body, "THE AIRCRAFT");
    c = info_card(body);
    if (a.model[0]) {
        snprintf(b, sizeof(b), "%s%s%s", a.maker, a.maker[0] ? " " : "", a.model);
        info_row(c, "Model", b);
    }
    info_row(c, "Owner", a.owner);
    info_row(c, "Registered", ctry);
    const char *ct = ac_category_text(f.cat);
    if (ct[0]) {
        snprintf(b, sizeof(b), "%s (%s)", ct, f.cat);
        info_row(c, "Size class", b);
    }
    snprintf(b, sizeof(b), "%06lX%s", (unsigned long)f.icao, f.mlat ? "  (position by MLAT)" : "");
    info_row(c, "ICAO hex", b);
    if (a.msg[0]) info_text(c, &lv_font_montserrat_10, UI_COL_TEXT_DIM, a.msg);

    if (a.text[0]) {
        snprintf(b, sizeof(b), "ABOUT THE %s (WIKIPEDIA)", t ? "TYPE" : "AIRCRAFT");
        ui_caption(body, b);
        c = info_card(body);
        info_text(c, &lv_font_montserrat_12, UI_COL_TEXT, a.text);
    }

    lv_obj_t *gb = ui_button_outline(body, "What do these words mean?");
    lv_obj_set_width(gb, LV_PCT(100));
    lv_obj_add_event_cb(gb, on_glossary, LV_EVENT_CLICKED, nullptr);
    snprintf(b, sizeof(b), "Data: adsb.lol, adsbdb.com, Wikipedia%s%s", a.photo_credit[0] ? ". " : "",
             a.photo_credit);
    info_credit(body, b);
}

static void build_sat_info(void)
{
    const sat_pos_t &p = IN.sp;
    const acinfo_t &a = IN.a;
    bool starlink = p.kind == SAT_K_STARLINK;
    const sat_info_t *si = satinfo_find(p.norad, starlink);
    lv_obj_t *body = IN.body;

    lv_obj_t *col = info_head(body, info_loading_text());
    info_text(col, &lv_font_montserrat_16, lv_color_hex(SAT_COL), p.name);
    char b[96];
    if (starlink) snprintf(b, sizeof(b), "Starlink train, launched %s", p.launch);
    else snprintf(b, sizeof(b), "NORAD #%lu", (unsigned long)p.norad);
    info_text(col, &lv_font_montserrat_12, UI_COL_TEXT, b);
    const char *what = sats_describe(p.norad);
    if (what[0]) info_text(col, &lv_font_montserrat_10, UI_COL_TEXT_DIM, what);

    ui_caption(body, "WHAT IS IT");
    lv_obj_t *c = info_card(body);
    info_text(c, &lv_font_montserrat_12, UI_COL_TEXT, si ? si->text : satinfo_generic());

    /* where it is: live values from the latest positions */
    const sat_pos_t *now = nullptr;
    for (int i = 0; i < S.nsats && !now; i++)
        if (S.sats[i].norad == p.norad) now = &S.sats[i];
    if (!now) now = &p;
    ui_caption(body, "RIGHT NOW");
    c = info_card(body);
    char v[48], w[24];
    float r_km = 6371.0f + now->alt_km;
    u_dist(v, sizeof(v), now->alt_km, 0);
    info_row(c, "Height", v);
    u_speed_kmh(w, sizeof(w), sqrtf(398600.4f / r_km) * 3600.0);
    info_row(c, "Speed", w);
    float period_min = 2 * (float)M_PI * sqrtf(r_km * r_km * r_km / 398600.4f) / 60.0f;
    snprintf(v, sizeof(v), "%.0f min (%.1f times a day)", period_min, 1440.0f / period_min);
    info_row(c, "One orbit", v);
    info_row(c, "Light", now->sunlit ? "in sunlight (can shine)" : "in Earth's shadow (dark)");
    if (now->el > 0) {
        snprintf(v, sizeof(v), "%d\xC2\xB0 above the horizon, look %s", (int)now->el, sats_compass(now->az));
        info_row(c, "Above you", v);
    } else {
        info_row(c, "Above you", "no - below your horizon");
    }

    if (a.text[0]) {
        ui_caption(body, "FROM WIKIPEDIA");
        c = info_card(body);
        info_text(c, &lv_font_montserrat_12, UI_COL_TEXT, a.text);
    } else if (a.state == ACI_LOADING && si) {
        info_text(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "Loading the Wikipedia article...");
    }
    if (a.msg[0]) info_text(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, a.msg);
    info_credit(body, a.photo_credit[0] ? "Orbits: CelesTrak. Text and picture: Wikipedia" : "Orbits: CelesTrak");
}

static void info_rebuild(void)
{
    if (!IN.body) return;
    int32_t y = lv_obj_get_scroll_y(IN.body);
    lv_obj_clean(IN.body);
    if (IN.sat) build_sat_info();
    else build_aircraft_info();
    lv_obj_update_layout(IN.body);
    lv_obj_scroll_to_y(IN.body, y, LV_ANIM_OFF);
}

/* from the poll timer: new lookup results */
static void info_poll(void)
{
    if (!IN.body) return;
    acinfo_get(&IN.a);
    if (IN.a.gen == IN.gen || IN.a.key != IN.key) return;
    if (IN.a.has_photo) {
        int w = 0, h = 0;
        if (uint16_t *px = acinfo_take_photo(IN.key, &w, &h)) {
            info_free_photo();
            IN.px = px;
            IN.pw = w;
            IN.ph = h;
        }
        acinfo_get(&IN.a);
    }
    IN.gen = IN.a.gen;
    info_rebuild();
}

static void open_info(void)
{
    const flight_t *f = S.sel ? find_sel() : nullptr;
    const sat_pos_t *p = nullptr;
    for (int i = 0; i < S.nsats && S.sel_sat && !p; i++)
        if (S.sats[i].norad == S.sel_sat) p = &S.sats[i];
    if (!f && !p) return;
    /* an older sheet goes now (not async): its image must not outlive the picture */
    if (IN.body) lv_obj_delete(lv_obj_get_parent(IN.body));
    info_free_photo();
    IN.sat = p != nullptr;
    char title[40];
    if (p) {
        IN.sp = *p;
        IN.key = p->norad;
        snprintf(title, sizeof(title), "%s", p->name);
        acinfo_request_sat(p->norad, p->kind == SAT_K_STARLINK, g_pal->surface);
    } else {
        IN.f = *f;
        IN.key = f->icao;
        char nb[12];
        snprintf(title, sizeof(title), "%s - what is it?", name_of(*f, nb, sizeof(nb)));
        acinfo_request_aircraft(f->icao, f->flight, f->type, g_pal->surface);
    }
    IN.body = ui_sheet(S.content, title);
    lv_obj_add_event_cb(IN.body, on_info_delete, LV_EVENT_DELETE, nullptr);
    acinfo_get(&IN.a);
    IN.gen = IN.a.gen;
    info_rebuild();
}

static void on_info(lv_event_t *) { open_info(); }

/* ---------------- sheets ---------------- */

static void on_row_pick(lv_event_t *e)
{
    uint32_t v = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    /* ICAO addresses are 24 bit: the top bit marks a satellite (NORAD number) */
    S.sel = v & 0x80000000u ? 0 : v;
    S.sel_sat = v & 0x80000000u ? v & 0x7fffffffu : 0;
    ui_sheet_close((lv_obj_t *)lv_event_get_target(e));
    update_card();
    redraw();
}

static lv_obj_t *list_row(lv_obj_t *body, uint32_t icao, const char *left, const char *right, const char *sub,
                          lv_color_t dot)
{
    lv_obj_t *row = lv_button_create(body);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(row, UI_COL_CARD, 0);
    lv_obj_set_style_bg_color(row, UI_COL_CARD_HI, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, UI_RADIUS, 0);
    lv_obj_set_style_pad_all(row, 5, 0);
    /* altitude-coloured stripe on the left */
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_color(row, dot, 0);
    lv_obj_set_style_border_width(row, 3, 0);
    lv_obj_add_event_cb(row, on_row_pick, LV_EVENT_CLICKED, (void *)(uintptr_t)icao);
    lv_obj_t *l = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, left);
    lv_obj_align(l, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_t *r = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, right);
    lv_obj_align(r, LV_ALIGN_TOP_RIGHT, 0, 0);
    if (sub && sub[0]) {
        lv_obj_t *s = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, sub);
        lv_obj_align(s, LV_ALIGN_TOP_LEFT, 0, 16);
        lv_obj_set_height(row, 36);
    } else {
        lv_obj_set_height(row, 24);
    }
    return row;
}

static void on_list(lv_event_t *)
{
    lv_obj_t *body = ui_sheet(S.content, "Aircraft (nearest first)");
    lv_obj_set_style_pad_row(body, 4, 0);
    if (S.n == 0) {
        ui_label(body, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "No aircraft yet.");
        return;
    }
    int shown = 0, left_out = 0;
    for (int i = 0; i < S.n; i++) {
        const flight_t &f = S.list[i];
        if (hidden(f)) continue;
        if (shown == 60) {
            left_out++;
            continue;
        }
        shown++;
        char nb[10], ab[16], left[32], right[40], sub[64];
        fmt_alt(ab, sizeof(ab), f);
        bool w = fl_watch_match(f, g_settings.fl_watch);
        snprintf(left, sizeof(left), "%s%s  %s", w ? "* " : "", name_of(f, nb, sizeof(nb)), f.type);
        char dd[16], sp[16];
        u_dist(dd, sizeof(dd), f.dist_km, 0);
        u_speed_kt(sp, sizeof(sp), f.gs_kt);
        snprintf(right, sizeof(right), "%s  %s %s", ab, dd, compass(f.brg));
        const char *al = fl_airline(f.flight);
        snprintf(sub, sizeof(sub), "%s%s%s%s%s%s", al, al[0] ? "  " : "", f.reg, f.reg[0] ? "  " : "", sp,
                 f.emergency ? "  EMERGENCY" : "");
        list_row(body, f.icao, left, right, sub, alt_color(f));
    }
    if (shown == 0) ui_label(body, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "Only aircraft on the ground (hidden).");
    if (left_out) {
        char b[48];
        snprintf(b, sizeof(b), "+ %d more (zoom in)", left_out);
        ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, b);
    }
}

#define PASS_FAR_KM 100 /* overflight list: how far outside the watch zone still counts */

static bool cpa_in_zone(const flight_t &f) { return f.cpa_km < g_settings.fl_zone_km; }

/* the ones through the watch zone first, each group soonest first */
static int cmp_cpa(const void *a, const void *b)
{
    bool za = cpa_in_zone(*(const flight_t *)a), zb = cpa_in_zone(*(const flight_t *)b);
    if (za != zb) return za ? -1 : 1;
    float ta = ((const flight_t *)a)->cpa_s, tb = ((const flight_t *)b)->cpa_s;
    return ta < tb ? -1 : ta > tb;
}

/* "today 18:32" / "tomorrow 05:07" / "Wed 18:32" (local time) */
static void fmt_when(char *b, size_t n, int64_t t)
{
    time_t now = time(nullptr), tt = (time_t)t;
    struct tm a, c;
    localtime_r(&now, &a);
    localtime_r(&tt, &c);
    struct tm a0 = a, c0 = c;
    a0.tm_hour = c0.tm_hour = 12;
    a0.tm_min = c0.tm_min = a0.tm_sec = c0.tm_sec = 0;
    int days = (int)lround(difftime(mktime(&c0), mktime(&a0)) / 86400.0);
    char hm[8];
    strftime(hm, sizeof(hm), "%H:%M", &c);
    if (days == 0) snprintf(b, n, "today %s", hm);
    else if (days == 1) snprintf(b, n, "tomorrow %s", hm);
    else {
        char wd[8];
        strftime(wd, sizeof(wd), "%a", &c);
        snprintf(b, n, "%s %s", wd, hm);
    }
}

static void fmt_hm(char *b, size_t n, int64_t t)
{
    time_t tt = (time_t)t;
    struct tm c;
    localtime_r(&tt, &c);
    strftime(b, n, "%H:%M", &c);
}

static void pass_title(const sat_pass_t &p, char *b, size_t n)
{
    if (p.kind == SAT_K_STARLINK) snprintf(b, n, "%s (%d)", p.name, p.train);
    else snprintf(b, n, "%s", p.name);
}

static void sat_passes_section(lv_obj_t *body)
{
    if (!g_settings.sat_on) return;
    sats_status_t ss;
    sats_status(&ss);
    ui_caption(body, "SATELLITES - VISIBLE PASSES");
    auto *ps = (sat_pass_t *)heap_caps_malloc(sizeof(sat_pass_t) * SAT_PASS_MAX, MALLOC_CAP_SPIRAM);
    if (!ps) return;
    int n = sats_passes(ps, SAT_PASS_MAX), shown = 0;
    for (int i = 0; i < n; i++) {
        const sat_pass_t &p = ps[i];
        if (!p.visible) continue;
        char when[24], t1[8], left[64], right[24], sub[72], title[32];
        fmt_when(when, sizeof(when), p.vis_start);
        fmt_hm(t1, sizeof(t1), p.vis_end);
        pass_title(p, title, sizeof(title));
        snprintf(left, sizeof(left), "%s  %s", when, title);
        snprintf(right, sizeof(right), "max %d\xC2\xB0", (int)p.vis_max_el);
        snprintf(sub, sizeof(sub), "visible until %s, from %s to %s%s", t1, sats_compass(p.vis_az0),
                 sats_compass(p.vis_az1), p.vis_max_el >= g_settings.sat_min_el ? "  - worth a look" : "");
        list_row(body, 0x80000000u | p.norad, left, right, sub, lv_color_hex(SAT_COL));
        shown++;
    }
    if (!shown) {
        lv_obj_t *l = ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                               ss.passes_unix ? "No visible pass in the next 30 h: the passes fall in daylight or in "
                                                "the Earth's shadow."
                                              : ss.msg[0] ? ss.msg : "Predicting passes...");
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, LV_PCT(100));
    }
    if (n > 0) {
        ui_caption(body, "ALL PASSES ABOVE 10\xC2\xB0");
        int k = 0;
        for (int i = 0; i < n && k < 12; i++) {
            const sat_pass_t &p = ps[i];
            if (p.visible) continue;
            char when[24], t1[8], left[64], right[24], sub[72], title[32];
            fmt_when(when, sizeof(when), p.aos);
            fmt_hm(t1, sizeof(t1), p.los);
            pass_title(p, title, sizeof(title));
            snprintf(left, sizeof(left), "%s  %s", when, title);
            snprintf(right, sizeof(right), "max %d\xC2\xB0", (int)p.max_el);
            snprintf(sub, sizeof(sub), "until %s, %s to %s - not visible (daylight or shadow)", t1,
                     sats_compass(p.az_aos), sats_compass(p.az_los));
            list_row(body, 0x80000000u | p.norad, left, right, sub, UI_COL_BORDER);
            k++;
        }
    }
    free(ps);
    lv_obj_t *note = ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "Visible = the satellite is in sunlight while your sky is dark (Sun 6\xC2\xB0 below "
                              "the horizon), above 10\xC2\xB0. Orbits: CelesTrak, computed on the board (SGP4).");
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(note, LV_PCT(100));
}

static void on_passes(lv_event_t *)
{
    lv_obj_t *body = ui_sheet(S.content, "Overflights: aircraft, satellites");
    lv_obj_set_style_pad_row(body, 4, 0);
    char it[260], zd[16];
    u_dist(zd, sizeof(zd), g_settings.fl_zone_km, -1);
    snprintf(it, sizeof(it),
             "Aircraft whose current heading brings them closer in the next 30 min, soonest first: through your "
             "%s zone, then the ones passing farther away. Straight-line estimate - turns and descents change it. "
             "Zone size: radar settings.",
             zd);
    lv_obj_t *intro = ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, it);
    lv_label_set_long_mode(intro, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(intro, LV_PCT(100));

    auto *tmp = (flight_t *)heap_caps_malloc(sizeof(flight_t) * FL_MAX, MALLOC_CAP_SPIRAM);
    if (!tmp) return;
    float dt = since_fetch_s();
    int m = 0;
    for (int i = 0; i < S.n; i++) {
        const flight_t &f = S.list[i];
        /* the selected one always: its closest point is drawn on the map */
        if (!hidden(f) && f.cpa_s > dt && f.cpa_s - dt < 1800 &&
            (cpa_in_zone(f) || f.cpa_km < PASS_FAR_KM || f.icao == S.sel))
            tmp[m++] = f;
    }
    qsort(tmp, m, sizeof(flight_t), cmp_cpa);
    if (m == 0) ui_label(body, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "Nothing heading your way right now.");
    for (int i = 0; i < m && i < 40; i++) {
        const flight_t &f = tmp[i];
        if (!cpa_in_zone(f) && (i == 0 || cpa_in_zone(tmp[i - 1]))) {
            char cap[48];
            snprintf(cap, sizeof(cap), "PASSING OUTSIDE YOUR %s ZONE", zd);
            ui_caption(body, cap);
        }
        char nb[10], ab[16], tb[16], left[32], right[40], sub[80];
        fmt_alt(ab, sizeof(ab), f);
        fmt_dur(tb, sizeof(tb), f.cpa_s - dt);
        float elev = f.alt_ft != FL_ALT_NONE
                         ? atan2f(f.alt_ft * 0.3048f / 1000.0f, std::max(f.cpa_km, 0.05f)) * 180.0f / (float)M_PI
                         : 0;
        snprintf(left, sizeof(left), "in %s  %s", tb, name_of(f, nb, sizeof(nb)));
        char cd[16], sp[16];
        u_dist(cd, sizeof(cd), f.cpa_km);
        u_speed_kt(sp, sizeof(sp), f.gs_kt);
        snprintf(right, sizeof(right), "%s %s", cd, compass(f.cpa_brg));
        snprintf(sub, sizeof(sub), "%s %s  %s  %d\xC2\xB0 above horizon%s", f.type, ab, sp, (int)elev,
                 f.cpa_km < 2 ? "  OVERHEAD" : "");
        list_row(body, f.icao, left, right, sub, f.cpa_km < 2 ? UI_COL_BAD : alt_color(f));
    }
    free(tmp);
    sat_passes_section(body);
}

/* ---- settings sheet ---- */

static void on_settings(lv_event_t *);
static lv_obj_t *s_set_body; /* body of the open settings sheet, nullptr when closed */

static void on_set_body_delete(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_set_body) s_set_body = nullptr;
}

/* Builds the settings sheet again (values changed), at the same scroll
   position and without the entrance animation. */
static void settings_reopen(void)
{
    int32_t y = 0;
    if (s_set_body) {
        y = lv_obj_get_scroll_y(s_set_body);
        ui_sheet_close(s_set_body);
    }
    on_settings(nullptr);
    if (!s_set_body) return;
    lv_anim_delete(s_set_body, nullptr);
    lv_obj_set_style_opa(s_set_body, LV_OPA_COVER, 0);
    lv_obj_set_style_translate_y(s_set_body, 0, 0);
    lv_obj_update_layout(s_set_body);
    lv_obj_scroll_to_y(s_set_body, y, LV_ANIM_OFF);
}

/* A field typed on the keyboard from the settings sheet is done: one step back,
   to the sheet (showing the new value), not out of the settings. */
static void settings_back(void)
{
    ui_text_input_close();
    if (s_set_body) settings_reopen();
}

static void on_manual_done(const char *text, void *)
{
    double lat, lon;
    int used = 0;
    if (text && (sscanf(text, "%lf , %lf%n", &lat, &lon, &used) == 2 || sscanf(text, "%lf %lf%n", &lat, &lon, &used) == 2) &&
        fabs(lat) <= 85 && fabs(lon) <= 180) {
        flights_set_manual(lat, lon);
        flights_persist();
        s_view.panned = false;
        /* "50.0755, 14.4378 Praha": a name after the numbers saves it as a favourite */
        const char *name = text + used;
        while (*name == ' ' || *name == ',' || *name == ';') name++;
        if (*name) {
            if (fl_fav_add(name, lat, lon)) ui_toast("Location set and saved to favourites", UI_COL_GOOD);
            else ui_toast("Location set (favourites full - delete one)", UI_COL_ACCENT);
        } else {
            ui_toast("Location set", UI_COL_GOOD);
        }
    } else if (text && text[0]) {
        ui_toast("Use: 50.0755, 14.4378 (optional name after it)", UI_COL_BAD);
        return; /* keep the keyboard open to fix it */
    }
    settings_back();
}

static void on_fav_use(lv_event_t *e)
{
    const fl_fav_t &f = g_settings.fl_fav[(int)(intptr_t)lv_event_get_user_data(e)];
    flights_set_manual(f.lat, f.lon);
    flights_persist();
    set_panned(false);
    char b[48];
    snprintf(b, sizeof(b), "Location: %s", f.name);
    ui_toast(b, UI_COL_GOOD);
    ui_sheet_close((lv_obj_t *)lv_event_get_target(e));
}

static void on_fav_del(lv_event_t *e)
{
    fl_fav_del((int)(intptr_t)lv_event_get_user_data(e));
    settings_reopen(); /* show the shorter list */
}

static void on_fav_save_done(const char *text, void *)
{
    flights_status_t st;
    flights_status(&st);
    if (text && text[0] && st.have_loc) {
        if (fl_fav_add(text, st.lat, st.lon)) ui_toast("Saved to favourites", UI_COL_GOOD);
        else ui_toast("Favourites are full - delete one first", UI_COL_BAD);
    }
    settings_back();
}

static void on_fav_save(lv_event_t *)
{
    flights_status_t st;
    flights_status(&st);
    if (!st.have_loc) {
        ui_toast("No location yet", UI_COL_BAD);
        return;
    }
    int used = 0;
    for (const fl_fav_t &f : g_settings.fl_fav) used += f.name[0] != 0;
    char def[20];
    if (st.city[0]) strlcpy(def, st.city, sizeof(def));
    else snprintf(def, sizeof(def), "Place %d", used + 1);
    ui_text_input("Name for this location", "e.g. Home", def, false, on_fav_save_done, nullptr, UI_SCR_FLIGHTS);
}

static void on_manual(lv_event_t *)
{
    flights_status_t st;
    flights_status(&st);
    char cur[40] = "";
    if (st.have_loc) snprintf(cur, sizeof(cur), "%.4f, %.4f", st.lat, st.lon);
    ui_text_input("Location: lat, lon [name]", "50.0755, 14.4378 Praha", cur, false, on_manual_done, nullptr,
                  UI_SCR_FLIGHTS);
}

static void on_locate(lv_event_t *e)
{
    flights_locate();
    ui_toast("Locating via nearby Wi-Fi...", UI_COL_ACCENT);
    ui_sheet_close((lv_obj_t *)lv_event_get_target(e));
}

static void on_key_done(const char *text, void *)
{
    if (text) {
        strncpy(g_settings.fl_key, text, sizeof(g_settings.fl_key) - 1);
        g_settings.fl_key[sizeof(g_settings.fl_key) - 1] = 0;
        app_settings_save();
        flights_refresh_now();
        ui_toast(text[0] ? "API key saved" : "API key cleared", UI_COL_GOOD);
    }
    settings_back();
}

static void on_key(lv_event_t *)
{
    ui_text_input("adsb.lol API key", "empty = anonymous (500/day)", g_settings.fl_key, false, on_key_done, nullptr,
                  UI_SCR_FLIGHTS);
}

static void on_style(lv_event_t *e)
{
    g_settings.fl_style = (uint8_t)lv_dropdown_get_selected((lv_obj_t *)lv_event_get_target(e));
    S.style = g_settings.fl_style;
    app_settings_save();
    S.view_changed = true;
}

static const uint8_t INTERVALS[] = {10, 15, 30, 60};

static void on_interval(lv_event_t *e)
{
    g_settings.fl_interval_s = INTERVALS[lv_dropdown_get_selected((lv_obj_t *)lv_event_get_target(e)) & 3];
    app_settings_save();
}

static void on_labels(lv_event_t *e)
{
    g_settings.fl_labels = lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED);
    app_settings_save();
    redraw();
}

static const uint8_t ZONES[] = {5, 10, 20, 30, 50, 100};

static void on_units(lv_event_t *e)
{
    lv_obj_t *dd = (lv_obj_t *)lv_event_get_target(e);
    unsigned i = lv_dropdown_get_selected(dd);
    if (i >= UNITS_N || i == g_settings.fl_units) return;
    g_settings.fl_units = (uint8_t)i;
    app_settings_save();
    redraw();
    /* the sheet's own labels (zone sizes) are in the old units: build it again */
    settings_reopen();
}

static void on_zone(lv_event_t *e)
{
    unsigned i = lv_dropdown_get_selected((lv_obj_t *)lv_event_get_target(e));
    if (i >= sizeof(ZONES)) return;
    g_settings.fl_zone_km = ZONES[i];
    app_settings_save();
    redraw();
}

static void on_switch(lv_event_t *e)
{
    bool *v = (bool *)lv_event_get_user_data(e);
    *v = lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED);
    app_settings_save();
    redraw();
}

static void on_sat_pick(lv_event_t *e)
{
    uint32_t bit = 1u << (uintptr_t)lv_event_get_user_data(e);
    if (lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED))
        g_settings.sat_pick |= bit;
    else
        g_settings.sat_pick &= ~bit;
    app_settings_save();
    sats_reload();
}

static void on_watch_done(const char *text, void *)
{
    if (text) {
        strlcpy(g_settings.fl_watch, text, sizeof(g_settings.fl_watch));
        app_settings_save();
        ui_toast(text[0] ? "Watch list saved" : "Watch list cleared", UI_COL_GOOD);
    }
    settings_back();
}

static void on_watch(lv_event_t *)
{
    ui_text_input("Watch list (comma separated)", "OK-TVS, CSA, RYR12, #4b1814", g_settings.fl_watch, false,
                  on_watch_done, nullptr, UI_SCR_FLIGHTS);
}

static const uint8_t SAT_ELS[] = {10, 20, 30, 45, 60};
static const uint8_t SAT_LEADS[] = {2, 5, 10, 15};

static void on_sat_el(lv_event_t *e)
{
    unsigned i = lv_dropdown_get_selected((lv_obj_t *)lv_event_get_target(e));
    if (i < sizeof(SAT_ELS)) g_settings.sat_min_el = SAT_ELS[i];
    app_settings_save();
}

static void on_sat_lead(lv_event_t *e)
{
    unsigned i = lv_dropdown_get_selected((lv_obj_t *)lv_event_get_target(e));
    if (i < sizeof(SAT_LEADS)) g_settings.sat_lead_min = SAT_LEADS[i];
    app_settings_save();
}

static void on_sat_ids_done(const char *text, void *)
{
    if (text) {
        /* keep digits and commas only */
        char clean[sizeof(g_settings.sat_ids)];
        size_t k = 0;
        for (const char *p = text; *p && k + 1 < sizeof(clean); p++)
            if ((*p >= '0' && *p <= '9') || (*p == ',' && k && clean[k - 1] != ',')) clean[k++] = *p;
        clean[k] = 0;
        strlcpy(g_settings.sat_ids, clean, sizeof(g_settings.sat_ids));
        app_settings_save();
        sats_reload();
        ui_toast("Satellite list saved - downloading orbits", UI_COL_GOOD);
    }
    settings_back();
}

static void on_sat_ids(lv_event_t *)
{
    ui_text_input("NORAD numbers, comma separated", "25544 = ISS, 48274 = Tiangong", g_settings.sat_ids, false,
                  on_sat_ids_done, nullptr, UI_SCR_FLIGHTS);
}

static lv_obj_t *set_row(lv_obj_t *body, const char *title)
{
    lv_obj_t *row = ui_card(body);
    lv_obj_set_size(row, LV_PCT(100), 32);
    lv_obj_t *t = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, title);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 0, 0);
    return row;
}

static lv_obj_t *set_dropdown(lv_obj_t *row, const char *opts, int sel, int w)
{
    lv_obj_t *dd = lv_dropdown_create(row);
    lv_dropdown_set_options(dd, opts);
    lv_dropdown_set_selected(dd, sel);
    lv_obj_set_size(dd, w, 24);
    lv_obj_set_style_pad_ver(dd, 4, 0);
    lv_obj_set_style_radius(dd, UI_RADIUS_S, 0);
    lv_obj_set_style_bg_color(dd, UI_COL_CARD_HI, 0);
    lv_obj_set_style_border_color(dd, UI_COL_BORDER, 0);
    lv_obj_set_style_text_font(dd, &lv_font_montserrat_12, 0);
    lv_obj_align(dd, LV_ALIGN_RIGHT_MID, 0, 0);
    return dd;
}

static void on_settings(lv_event_t *)
{
    lv_obj_t *body = ui_sheet(S.content, "Radar settings");
    s_set_body = body;
    lv_obj_add_event_cb(body, on_set_body_delete, LV_EVENT_DELETE, nullptr);
    lv_obj_set_style_pad_row(body, 5, 0);
    flights_status_t st;
    flights_status(&st);

    ui_caption(body, "YOUR LOCATION");
    lv_obj_t *card = ui_card(body);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_label_set_text(ui_kv_row(card, "Source"), st.have_loc ? flights_loc_src_name(st.src) : "not located");
    if (st.have_loc) {
        lv_label_set_text_fmt(ui_kv_row(card, "Position"), "%.4f, %.4f", st.lat, st.lon);
        if (st.acc_m > 0) {
            char ad[16];
            if (st.acc_m >= 2000) u_dist(ad, sizeof(ad), st.acc_m / 1000, 0);
            else if (units_mode() == UNITS_METRIC) snprintf(ad, sizeof(ad), "%.0f m", st.acc_m);
            else snprintf(ad, sizeof(ad), "%.0f ft", st.acc_m / 0.3048);
            lv_label_set_text_fmt(ui_kv_row(card, "Accuracy"), "+/-%s", ad);
        }
        if (st.city[0]) lv_label_set_text(ui_kv_row(card, "City"), st.city);
    }
    lv_obj_t *br = lv_obj_create(body);
    lv_obj_remove_style_all(br);
    lv_obj_set_size(br, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(br, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(br, 6, 0);
    lv_obj_t *b1 = ui_button(br, LV_SYMBOL_GPS " Locate (Wi-Fi)", UI_COL_ACCENT);
    lv_obj_set_flex_grow(b1, 1);
    lv_obj_set_height(b1, 26);
    lv_obj_add_event_cb(b1, on_locate, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *b2 = ui_button_outline(br, "Set by hand");
    lv_obj_set_flex_grow(b2, 1);
    lv_obj_set_height(b2, 26);
    lv_obj_add_event_cb(b2, on_manual, LV_EVENT_CLICKED, nullptr);

    ui_caption(body, "FAVOURITE LOCATIONS");
    int nfav = 0;
    for (int i = 0; i < FL_FAV_MAX; i++) {
        const fl_fav_t &f = g_settings.fl_fav[i];
        if (!f.name[0]) continue;
        nfav++;
        lv_obj_t *row = lv_button_create(body);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 32);
        lv_obj_set_style_bg_color(row, UI_COL_CARD, 0);
        lv_obj_set_style_bg_color(row, UI_COL_CARD_HI, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, UI_RADIUS, 0);
        lv_obj_set_style_pad_hor(row, 6, 0);
        lv_obj_add_event_cb(row, on_fav_use, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        bool here = st.have_loc && fabs(st.lat - f.lat) < 0.0005 && fabs(st.lon - f.lon) < 0.0005;
        lv_obj_t *l = ui_label(row, &lv_font_montserrat_12, here ? UI_COL_ACCENT : UI_COL_TEXT, f.name);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, -6);
        lv_obj_t *c = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
        lv_label_set_text_fmt(c, "%.4f, %.4f%s", f.lat, f.lon, here ? "  (in use)" : "");
        lv_obj_align(c, LV_ALIGN_LEFT_MID, 0, 8);
        lv_obj_t *x = ui_button_outline(row, LV_SYMBOL_TRASH);
        lv_obj_set_size(x, 36, 24);
        lv_obj_align(x, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_add_event_cb(x, on_fav_del, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    if (nfav < FL_FAV_MAX) {
        lv_obj_t *fs = ui_button_outline(body, LV_SYMBOL_PLUS " Save current location");
        lv_obj_set_size(fs, LV_PCT(100), 24);
        lv_obj_add_event_cb(fs, on_fav_save, LV_EVENT_CLICKED, nullptr);
    }
    if (!nfav) {
        lv_obj_t *h = ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                               "Tip: \"Set by hand\" takes a name after the numbers (50.08, 14.42 Praha) and "
                               "saves the place here.");
        lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(h, LV_PCT(100));
    }

    ui_caption(body, "MAP AND DATA");
    lv_obj_add_event_cb(set_dropdown(set_row(body, "Units"), "Metric (m, km/h)\nAviation (ft, kt)\nImperial (ft, mph)",
                                     units_mode(), 150),
                        on_units, LV_EVENT_VALUE_CHANGED, nullptr);
    char opts[64] = "";
    for (int i = 0; i < MAP_STYLE_COUNT; i++) {
        strcat(opts, maptiles_style_name(i));
        if (i + 1 < MAP_STYLE_COUNT) strcat(opts, "\n");
    }
    lv_obj_add_event_cb(set_dropdown(set_row(body, "Map tiles"), opts, S.style, 100), on_style,
                        LV_EVENT_VALUE_CHANGED, nullptr);
    int isel = 1;
    for (int i = 0; i < 4; i++)
        if (INTERVALS[i] == g_settings.fl_interval_s) isel = i;
    lv_obj_add_event_cb(set_dropdown(set_row(body, "Refresh every"), "10 s\n15 s\n30 s\n60 s", isel, 80),
                        on_interval, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_t *lr = set_row(body, "Callsign labels");
    lv_obj_t *sw = lv_switch_create(lr);
    lv_obj_set_size(sw, 36, 20);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
    if (g_settings.fl_labels) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, on_labels, LV_EVENT_VALUE_CHANGED, nullptr);

    auto add_switch = [&](const char *title, bool *v) {
        lv_obj_t *r = set_row(body, title);
        lv_obj_t *w = lv_switch_create(r);
        lv_obj_set_size(w, 36, 20);
        lv_obj_align(w, LV_ALIGN_RIGHT_MID, 0, 0);
        if (*v) lv_obj_add_state(w, LV_STATE_CHECKED);
        lv_obj_add_event_cb(w, on_switch, LV_EVENT_VALUE_CHANGED, v);
    };
    add_switch("Hide aircraft on the ground", &g_settings.fl_hide_gnd);

    ui_caption(body, "ZONE AND ALERTS");
    int zsel = 2;
    for (int i = 0; i < (int)sizeof(ZONES); i++)
        if (ZONES[i] == g_settings.fl_zone_km) zsel = i;
    char zopts[96] = "";
    for (int i = 0; i < (int)sizeof(ZONES); i++) {
        char d[16];
        u_dist(d, sizeof(d), ZONES[i], -1);
        if (i) strlcat(zopts, "\n", sizeof(zopts));
        strlcat(zopts, d, sizeof(zopts));
    }
    lv_obj_add_event_cb(set_dropdown(set_row(body, "Watch zone radius"), zopts, zsel, 90), on_zone,
                        LV_EVENT_VALUE_CHANGED, nullptr);
    add_switch("Alerts (emergency, watched, zone)", &g_settings.fl_alerts);
    char wt[48];
    snprintf(wt, sizeof(wt), "Watch: %.24s%s", g_settings.fl_watch[0] ? g_settings.fl_watch : "none",
             strlen(g_settings.fl_watch) > 24 ? "..." : "");
    lv_obj_t *wr = set_row(body, wt);
    lv_obj_t *wb = ui_button_outline(wr, "Edit");
    lv_obj_set_size(wb, 70, 24);
    lv_obj_align(wb, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(wb, on_watch, LV_EVENT_CLICKED, nullptr);

    ui_caption(body, "SATELLITES");
    add_switch("ISS & satellites on the map", &g_settings.sat_on);
    add_switch("Starlink trains (last 30 days)", &g_settings.sat_starlink);
    add_switch("Alert before a visible pass", &g_settings.sat_alerts);
    int esel = 2, lsel = 1;
    for (int i = 0; i < (int)sizeof(SAT_ELS); i++)
        if (SAT_ELS[i] == g_settings.sat_min_el) esel = i;
    for (int i = 0; i < (int)sizeof(SAT_LEADS); i++)
        if (SAT_LEADS[i] == g_settings.sat_lead_min) lsel = i;
    lv_obj_add_event_cb(set_dropdown(set_row(body, "Alert if higher than"),
                                     "10\xC2\xB0\n20\xC2\xB0\n30\xC2\xB0\n45\xC2\xB0\n60\xC2\xB0", esel, 70),
                        on_sat_el, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(set_dropdown(set_row(body, "Alert ahead"), "2 min\n5 min\n10 min\n15 min", lsel, 80),
                        on_sat_lead, LV_EVENT_VALUE_CHANGED, nullptr);
    for (int i = 0; i < SAT_CATALOG_N; i++) {
        lv_obj_t *r = set_row(body, SAT_CATALOG[i].name);
        lv_obj_align(lv_obj_get_child(r, 0), LV_ALIGN_TOP_LEFT, 0, -2);
        lv_obj_t *d = ui_label(r, &lv_font_montserrat_10, UI_COL_TEXT_DIM, SAT_CATALOG[i].what);
        lv_obj_align(d, LV_ALIGN_BOTTOM_LEFT, 0, 2);
        lv_obj_t *w = lv_switch_create(r);
        lv_obj_set_size(w, 36, 20);
        lv_obj_align(w, LV_ALIGN_RIGHT_MID, 0, 0);
        if (g_settings.sat_pick & (1u << i)) lv_obj_add_state(w, LV_STATE_CHECKED);
        lv_obj_add_event_cb(w, on_sat_pick, LV_EVENT_VALUE_CHANGED, (void *)(uintptr_t)i);
    }
    char it[48];
    snprintf(it, sizeof(it), "Extra NORAD: %.20s%s", g_settings.sat_ids[0] ? g_settings.sat_ids : "none",
             strlen(g_settings.sat_ids) > 20 ? "..." : "");
    lv_obj_t *ir = set_row(body, it);
    lv_obj_t *ib = ui_button_outline(ir, "Edit");
    lv_obj_set_size(ib, 70, 24);
    lv_obj_align(ib, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(ib, on_sat_ids, LV_EVENT_CLICKED, nullptr);
    sats_status_t ss;
    sats_status(&ss);
    if (ss.msg[0]) {
        lv_obj_t *sm = ui_label(body, &lv_font_montserrat_10, ss.msg_bad ? UI_COL_BAD : UI_COL_TEXT_DIM, ss.msg);
        lv_label_set_long_mode(sm, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(sm, LV_PCT(100));
    }

    ui_caption(body, "ADSB.LOL");
    lv_obj_t *kr = set_row(body, g_settings.fl_key[0] ? "API key: set" : "API key: none");
    lv_obj_t *kb = ui_button_outline(kr, "Edit");
    lv_obj_set_size(kb, 70, 24);
    lv_obj_align(kb, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(kb, on_key, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *q = ui_card(body);
    lv_obj_set_size(q, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(q, LV_FLEX_FLOW_COLUMN);
    if (st.quota_left >= 0) lv_label_set_text_fmt(ui_kv_row(q, "Quota left"), "%d requests", st.quota_left);
    else lv_label_set_text(ui_kv_row(q, "Quota left"), "unknown yet");
    if (st.quota_reset_s >= 0)
        lv_label_set_text_fmt(ui_kv_row(q, "Resets in"), "%dh %02dm", st.quota_reset_s / 3600, st.quota_reset_s / 60 % 60);
    lv_label_set_text_fmt(ui_kv_row(q, "Tile cache"), "%d tiles, %u KB", maptiles_cache_count(),
                          (unsigned)(maptiles_cache_bytes() / 1024));

    lv_obj_t *note = ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "Aircraft: adsb.lol (ODbL), asked only while this screen or the web dashboard is "
                              "open; anonymous use is 500 requests/day per IP. Locate sends the BSSIDs and signal "
                              "levels of nearby Wi-Fi (no SSIDs, no hidden or _nomap networks) to beaconDB; "
                              "falls back to IP geolocation (ipwho.is). The position sent to adsb.lol is rounded "
                              "to ~1 km. Map tiles (c) OpenStreetMap contributors; cached on the SD card "
                              "when one is mounted. Satellite orbits: CelesTrak, twice a day.");
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(note, LV_PCT(100));
}

/* ---------------- map buttons ---------------- */

static void apply_zoom(int dz)
{
    int z = std::clamp(S.zoom + dz, MAP_ZOOM_MIN, MAP_ZOOM_MAX);
    if (z == S.zoom) return;
    S.zoom = z;
    S.view_changed = true;
    S.zoom_tick = S.ticks ? S.ticks : 1;
    place_image();
    redraw();
}

static void on_zoom_in(lv_event_t *) { apply_zoom(+1); }
static void on_zoom_out(lv_event_t *) { apply_zoom(-1); }

static lv_obj_t *map_btn(lv_obj_t *parent, const char *sym, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, BTN, BTN);
    lv_obj_set_style_bg_color(b, UI_COL_CARD, 0);
    lv_obj_set_style_bg_color(b, UI_COL_CARD_HI, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_80, 0);
    lv_obj_set_style_border_color(b, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_radius(b, UI_RADIUS, 0);
    /* a resistive panel is least accurate near the edge, where these sit: let
       a tap a few pixels off (up to the screen edge) still count */
    lv_obj_set_ext_click_area(b, 4);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l = ui_label(b, &lv_font_montserrat_14, UI_COL_TEXT, sym);
    lv_obj_center(l);
    return b;
}

/* ---------------- new data: glide and alerts ---------------- */

/* S.next holds a fresh fetch: work out how far each aircraft jumps from where
   it is drawn now, so it can slide there instead (only small jumps: a big one
   is a different position source, better shown at once) */
static glide_t *s_glide_old;

static void compute_glide(int n_new)
{
    if (!S.glide) return;
    if (s_glide_old) memcpy(s_glide_old, S.glide, sizeof(glide_t) * S.n);
    float dt_old = since_fetch_s();
    float k_old = 1.0f - dt_old / GLIDE_S;
    for (int i = 0; i < n_new; i++) {
        const flight_t &f = S.next[i];
        S.glide[i] = {};
        if (!S.fetched_us) continue;
        for (int j = 0; j < S.n; j++) {
            if (S.list[j].icao != f.icao) continue;
            double la0, lo0, la1, lo1;
            fl_position_at(S.list[j], S.list[j].age_s + dt_old, &la0, &lo0, nullptr);
            if (k_old > 0 && s_glide_old) { /* it may still be gliding from the report before */
                la0 += s_glide_old[j].dlat * k_old;
                lo0 += s_glide_old[j].dlon * k_old;
            }
            fl_position_at(f, f.age_s, &la1, &lo1, nullptr);
            float dla = (float)(la0 - la1), dlo = (float)(lo0 - lo1);
            if (fabsf(dla) < 0.03f && fabsf(dlo) < 0.05f) S.glide[i] = {dla, dlo};
            break;
        }
    }
}

static uint8_t *alerted_kinds(uint32_t icao, bool add)
{
    int free_i = -1;
    for (int i = 0; i < ALERT_N; i++) {
        if (s_alerted[i].icao == icao && icao) return &s_alerted[i].kinds;
        if (!s_alerted[i].icao && free_i < 0) free_i = i;
    }
    if (!add) return nullptr;
    if (free_i < 0) free_i = (int)(esp_timer_get_time() / 1000 % ALERT_N); /* full: overwrite one */
    s_alerted[free_i] = {icao, 0};
    return &s_alerted[free_i].kinds;
}

static void check_alerts(void)
{
    /* forget aircraft that left the list */
    for (auto &a : s_alerted) {
        if (!a.icao) continue;
        bool there = false;
        for (int i = 0; i < S.n && !there; i++) there = S.list[i].icao == a.icao;
        if (!there) a = {};
    }
    if (!g_settings.fl_alerts) return;

    /* one toast per fetch: the most important news wins (emergency > watched
       > zone); several zone entries at once are summed up */
    char msg[128] = "";
    int prio = 0, nzone = 0;
    lv_color_t col = UI_COL_ACCENT;
    for (int i = 0; i < S.n; i++) {
        const flight_t &f = S.list[i];
        if (hidden(f)) continue;
        int kinds = 0;
        if (f.emergency) kinds |= AL_EMERG;
        if (fl_watch_match(f, g_settings.fl_watch)) kinds |= AL_WATCH;
        if (!f.ground && f.dist_km <= g_settings.fl_zone_km) kinds |= AL_ZONE;
        if (!kinds) continue;
        uint8_t *k = alerted_kinds(f.icao, true);
        int fresh = kinds & ~*k;
        *k |= (uint8_t)kinds;
        if (!fresh) continue;
        char nb[10], ab[16], dd[16], dd1[16], zd[16];
        fmt_alt(ab, sizeof(ab), f);
        u_dist(dd, sizeof(dd), f.dist_km, 0);
        u_dist(dd1, sizeof(dd1), f.dist_km);
        u_dist(zd, sizeof(zd), g_settings.fl_zone_km, -1);
        const char *name = name_of(f, nb, sizeof(nb));
        if (fresh & AL_EMERG) {
            if (prio < 3)
                snprintf(msg, sizeof(msg), "EMERGENCY %s squawk %s, %s %s, %s", name,
                         f.squawk[0] ? f.squawk : "?", dd, compass(f.brg), ab);
            prio = 3;
            col = UI_COL_BAD;
        } else if (fresh & AL_WATCH) {
            if (prio < 2) {
                snprintf(msg, sizeof(msg), "Watched %s in range: %s %s, %s", name, dd, compass(f.brg), ab);
                col = lv_color_hex(0xffb000);
                prio = 2;
            }
        } else if (++nzone && prio <= 1) {
            const char *al = fl_airline(f.flight);
            if (nzone == 1)
                snprintf(msg, sizeof(msg), "%s%s%s%s in your zone: %s %s, %s", name, al[0] ? " (" : "", al,
                         al[0] ? ")" : "", dd1, compass(f.brg), ab);
            else
                snprintf(msg, sizeof(msg), "%d aircraft entered your %s zone", nzone, zd);
            prio = 1;
        }
    }
    if (msg[0]) ui_toast(msg, col);
}

/* ---------------- poll ---------------- */

static void show_start_failure(fl_start_t r)
{
    if (r == FL_START_NO_INTERNAL) {
        ui_lowmem_dialog("the flight radar", RES_FLIGHTS);
    } else if (r == FL_START_NO_PSRAM) {
        char why[160];
        snprintf(why, sizeof(why),
                 "The flight radar needs ~2 MB of PSRAM (map frames, the adsb.lol answer, TLS); only %u KB are free.",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        ui_lowmem_dialog_msg("the flight radar", RES_FLIGHTS, why);
    } else {
        ui_toast("Could not start the radar task", UI_COL_BAD);
    }
}

static void poll(lv_timer_t *)
{
    S.ticks++;
    info_poll();
    if (!flights_running()) {
        /* retry every ~3 s: the user may have stopped something in the dialog */
        if (S.ticks % 12 == 1) {
            fl_start_t r = flights_start();
            if (r != FL_START_OK && !S.start_failed) show_start_failure(r);
            S.start_failed = r != FL_START_OK;
        }
    }
    bool dragging = S.drag.down && S.drag.moved;
    double vlat = s_view.panned ? s_view.lat : NAN, vlon = s_view.panned ? s_view.lon : NAN;
    flights_ui_active(true, view_radius_nm(), vlat, vlon);
    flights_persist();
    /* while a finger drags the map only the image moves; the new view is
       rendered when it lifts */
    if (!dragging) flights_map_request(S.zoom, S.style, MAP_W, MAP_H, bg565(), vlat, vlon);
    if (S.refetch_tick && (int32_t)(S.ticks - S.refetch_tick) >= 0 && !dragging) {
        S.refetch_tick = 0;
        refetch_if_needed();
    }

    /* satellites: positions every second (they move fast), tracks when they change */
    bool sats_moved = false;
    if (S.sats && S.ticks % 4 == 1) {
        int64_t at = 0;
        int n = g_settings.sat_on ? sats_positions(S.sats, SAT_MAX, &at) : 0;
        sats_moved = n != S.nsats || at != S.sats_ms;
        S.nsats = n;
        S.sats_ms = at;
        uint32_t gen = 0;
        sats_tracks(nullptr, 0, &gen);
        if (gen != S.trk_gen) {
            S.ntrk = sats_tracks(S.trk, SAT_TRACK_MAX, &S.trk_gen);
            sats_moved = true;
        }
    }

    /* new map frame? */
    const uint16_t *buf = nullptr;
    fl_frame_t meta;
    if (flights_map_frame(&buf, &meta) && (!S.have_frame || meta.gen != S.frame.gen)) {
        lv_image_dsc_t &d = S.dsc[S.dsc_next];
        S.dsc_next ^= 1;
        memset(&d, 0, sizeof(d));
        d.header.magic = LV_IMAGE_HEADER_MAGIC;
        d.header.cf = LV_COLOR_FORMAT_RGB565;
        d.header.w = meta.w;
        d.header.h = meta.h;
        d.header.stride = meta.w * 2;
        d.data_size = (uint32_t)meta.w * meta.h * 2;
        d.data = (const uint8_t *)buf;
        lv_image_set_src(S.img, &d);
        lv_image_set_pivot(S.img, 0, 0); /* scaled previews grow from the top-left corner */
        S.frame = meta;
        S.have_frame = true;
        redraw();
    }
    place_image(); /* follows pans, zooms and a moved location until the next frame */

    /* new aircraft data? (fetched into the spare list, compared, then swapped) */
    int64_t fetched = 0;
    int n = S.list && S.next ? flights_get(S.next, FL_MAX, &fetched) : 0;
    if (S.list && S.next && fetched != S.fetched_us) {
        compute_glide(n);
        std::swap(S.list, S.next);
        S.n = n;
        S.fetched_us = fetched;
        check_alerts();
        update_card();
        redraw();
    } else if (S.ticks % 4 == 0 || since_fetch_s() < GLIDE_S + 0.3f ||
               (s_sats_in_view && g_settings.sat_on && S.ticks % 2 == 0) || sats_moved) {
        /* dead reckoning: let them move between queries (more often while
           they glide to a new report, or while a satellite crosses the view) */
        redraw();
        if ((S.sel || S.sel_sat) && S.ticks % 4 == 0) update_card();
    }

    /* zoom: remembered a few seconds after the last change (not on every tap) */
    if (S.zoom_tick && S.ticks - S.zoom_tick >= ZOOM_SAVE_TICKS) {
        S.zoom_tick = 0;
        if (g_settings.fl_zoom != S.zoom) {
            g_settings.fl_zoom = (uint8_t)S.zoom;
            app_settings_save();
        }
    }

    flights_status_t st;
    flights_status(&st);
    const char *center = nullptr;
    if (!st.running) center = S.start_failed ? "Not enough memory - see the dialog" : "Starting...";
    else if (!st.online) center = "Connect to Wi-Fi with internet access";
    else if (!st.have_loc && st.locating) center = "Locating via nearby Wi-Fi...";
    else if (!st.have_loc) center = st.msg[0] ? st.msg : "Location unknown - open settings";
    else if (!st.updated_us && st.msg_bad) center = st.msg;
    if (center) {
        lv_label_set_text(S.center, center);
        lv_obj_remove_flag(S.center, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(S.center, LV_OBJ_FLAG_HIDDEN);
    }

    char line[96];
    if (st.updated_us) {
        int age = (int)((esp_timer_get_time() - st.updated_us) / 1000000);
        int inzone = 0;
        for (int i = 0; i < S.n; i++)
            inzone += !S.list[i].ground && S.list[i].dist_km <= g_settings.fl_zone_km;
        char rd[16];
        u_dist(rd, sizeof(rd), st.radius_nm * 1.852, 0);
        int k = snprintf(line, sizeof(line), "%d aircraft  %s  %ds ago", st.count, rd, age);
        if (inzone) k += snprintf(line + k, sizeof(line) - k, "  %d in zone", inzone);
        if (st.quota_left >= 0) k += snprintf(line + k, sizeof(line) - k, "  Q%d", st.quota_left);
        if (st.fetching) snprintf(line + k, sizeof(line) - k, "  " LV_SYMBOL_REFRESH);
        else if (st.rendering) snprintf(line + k, sizeof(line) - k, "  " LV_SYMBOL_IMAGE);
    } else {
        snprintf(line, sizeof(line), "%s", st.fetching ? "Asking adsb.lol..." : st.locating ? "Locating..." : "-");
    }
    if (st.updated_us && st.msg_bad) {
        lv_label_set_text(S.status, st.msg);
        lv_obj_set_style_text_color(S.status, UI_COL_BAD, 0);
    } else {
        lv_label_set_text(S.status, line);
        lv_obj_set_style_text_color(S.status, UI_COL_TEXT, 0);
    }

    char credit[64];
    snprintf(credit, sizeof(credit), "%s%sadsb.lol", maptiles_attribution(S.style),
             maptiles_attribution(S.style)[0] ? " | " : "");
    lv_label_set_text(S.credit, credit);
    if (S.view_changed) {
        S.view_changed = false;
        refetch_if_needed(); /* zooming out may need a wider query, zooming in does not */
    }
}

static void on_delete(lv_event_t *)
{
    flights_ui_active(false, 0);
    if (g_settings.fl_zoom != S.zoom) {
        g_settings.fl_zoom = (uint8_t)S.zoom;
        app_settings_save();
    }
    free(S.list);
    free(S.next);
    free(S.glide);
    free(s_glide_old);
    free(S.sats);
    free(S.trk);
    free(SC.ac);
    free(SC.sat);
    free(SC.seg);
    SC.ac = nullptr;
    SC.sat = nullptr;
    SC.seg = nullptr;
    SC.nac = SC.nsat = SC.nseg = 0;
    SC.have = false;
    S.list = S.next = nullptr;
    S.glide = s_glide_old = nullptr;
    S.sats = nullptr;
    S.trk = nullptr;
}

lv_obj_t *ui_flights_create(void)
{
    memset(&S, 0, sizeof(S));
    S.zoom = std::clamp<int>(g_settings.fl_zoom, MAP_ZOOM_MIN, MAP_ZOOM_MAX);
    S.style = g_settings.fl_style < MAP_STYLE_COUNT ? (int)g_settings.fl_style : (int)MAP_STYLE_DARK;
    S.list = (flight_t *)heap_caps_calloc(FL_MAX, sizeof(flight_t), MALLOC_CAP_SPIRAM);
    S.next = (flight_t *)heap_caps_calloc(FL_MAX, sizeof(flight_t), MALLOC_CAP_SPIRAM);
    S.glide = (glide_t *)heap_caps_calloc(FL_MAX, sizeof(glide_t), MALLOC_CAP_SPIRAM);
    s_glide_old = (glide_t *)heap_caps_calloc(FL_MAX, sizeof(glide_t), MALLOC_CAP_SPIRAM);
    S.sats = (sat_pos_t *)heap_caps_calloc(SAT_MAX, sizeof(sat_pos_t), MALLOC_CAP_SPIRAM);
    S.trk = (sat_track_t *)heap_caps_calloc(SAT_TRACK_MAX, sizeof(sat_track_t), MALLOC_CAP_SPIRAM);
    S.img_scale = 256;
    if (!SC.ac) SC.ac = (sc_ac_t *)heap_caps_calloc(FL_MAX, sizeof(sc_ac_t), MALLOC_CAP_SPIRAM);
    if (!SC.sat) SC.sat = (sc_sat_t *)heap_caps_calloc(SAT_MAX, sizeof(sc_sat_t), MALLOC_CAP_SPIRAM);
    if (!SC.seg) SC.seg = (sc_seg_t *)heap_caps_calloc(SC_SEG_MAX, sizeof(sc_seg_t), MALLOC_CAP_SPIRAM);
    SC.nac = SC.nsat = SC.nseg = 0;
    SC.have = false;
    SC.dirty = true;

    lv_obj_t *content = ui_screen_create("Flight radar", true);
    S.content = content;
    lv_obj_set_style_pad_all(content, 0, 0);
    lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(content, on_delete, LV_EVENT_DELETE, nullptr);

    S.img = lv_image_create(content);
    lv_obj_set_pos(S.img, 0, 0);
    lv_obj_set_size(S.img, MAP_W, MAP_H);
    lv_obj_add_flag(S.img, LV_OBJ_FLAG_HIDDEN);
    lv_image_set_antialias(S.img, false); /* zoom previews: nearest pixel is plenty and much faster */

    S.overlay = lv_obj_create(content);
    lv_obj_remove_style_all(S.overlay);
    lv_obj_set_pos(S.overlay, 0, 0);
    lv_obj_set_size(S.overlay, MAP_W, MAP_H);
    lv_obj_add_flag(S.overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(S.overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(S.overlay, on_overlay_draw, LV_EVENT_DRAW_MAIN, nullptr);
    for (lv_event_code_t c : {LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST, LV_EVENT_CLICKED})
        lv_obj_add_event_cb(S.overlay, on_overlay_event, c, nullptr);

    S.status = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT, "");
    lv_obj_set_pos(S.status, 4, 3);
    lv_obj_set_width(S.status, MAP_W - BTN - 14);
    lv_label_set_long_mode(S.status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_bg_color(S.status, UI_COL_BG, 0);
    lv_obj_set_style_bg_opa(S.status, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(S.status, 3, 0);

    S.credit = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_obj_align(S.credit, LV_ALIGN_BOTTOM_LEFT, 3, -1);
    lv_obj_set_style_bg_color(S.credit, UI_COL_BG, 0);
    lv_obj_set_style_bg_opa(S.credit, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(S.credit, 3, 0);

    S.center = ui_label(content, &lv_font_montserrat_12, UI_COL_TEXT, "");
    lv_obj_set_width(S.center, 230);
    lv_label_set_long_mode(S.center, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(S.center, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(S.center, UI_COL_CARD, 0);
    lv_obj_set_style_bg_opa(S.center, LV_OPA_90, 0);
    lv_obj_set_style_pad_all(S.center, 8, 0);
    lv_obj_set_style_radius(S.center, UI_RADIUS, 0);
    lv_obj_align(S.center, LV_ALIGN_CENTER, -BTN / 2, 0);
    lv_obj_add_flag(S.center, LV_OBJ_FLAG_HIDDEN);

    /* right-hand tool column */
    lv_obj_t *col = lv_obj_create(content);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, BTN, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 5, 0);
    lv_obj_align(col, LV_ALIGN_TOP_RIGHT, -4, 4);
    map_btn(col, LV_SYMBOL_PLUS, on_zoom_in);
    map_btn(col, LV_SYMBOL_MINUS, on_zoom_out);
    map_btn(col, LV_SYMBOL_LIST, on_list);
    map_btn(col, LV_SYMBOL_EYE_OPEN, on_passes);
    map_btn(col, LV_SYMBOL_SETTINGS, on_settings);

    /* back to your location after panning (bottom right corner, under the tools) */
    S.home_btn = map_btn(content, LV_SYMBOL_HOME, on_home);
    lv_obj_align(S.home_btn, LV_ALIGN_BOTTOM_RIGHT, -4, -4);
    if (!s_view.panned) lv_obj_add_flag(S.home_btn, LV_OBJ_FLAG_HIDDEN);

    /* selected aircraft */
    S.card = ui_card(content);
    lv_obj_set_size(S.card, MAP_W - BTN - 16, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(S.card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(S.card, 4, 0);
    lv_obj_set_style_pad_row(S.card, 1, 0);
    lv_obj_set_style_bg_opa(S.card, LV_OPA_90, 0);
    lv_obj_align(S.card, LV_ALIGN_BOTTOM_LEFT, 4, -16);
    lv_obj_set_style_pad_right(S.card, 26, 0); /* room for the "i" */
    S.card_l1 = ui_label(S.card, &lv_font_montserrat_12, UI_COL_ACCENT, "");
    S.card_l2 = ui_label(S.card, &lv_font_montserrat_10, UI_COL_TEXT, "");
    S.card_l3 = ui_label(S.card, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    for (lv_obj_t *l : {S.card_l1, S.card_l2, S.card_l3}) {
        lv_obj_set_width(l, LV_PCT(100));
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
    /* tap the card (or its "i") for the plain-language explanation */
    lv_obj_add_flag(S.card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(S.card, on_info, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *ib = lv_button_create(S.card);
    lv_obj_remove_style_all(ib);
    lv_obj_add_flag(ib, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(ib, 20, 20);
    lv_obj_set_style_radius(ib, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ib, UI_COL_ACCENT, 0);
    lv_obj_set_style_bg_opa(ib, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(ib, lv_color_darken(UI_COL_ACCENT, LV_OPA_20), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(ib, 6);
    lv_obj_align(ib, LV_ALIGN_RIGHT_MID, 22, 0);
    lv_obj_add_event_cb(ib, on_info, LV_EVENT_CLICKED, nullptr);
    lv_obj_center(ui_label(ib, &lv_font_montserrat_12, UI_COL_ON_FILL, "i"));
    lv_obj_add_flag(S.card, LV_OBJ_FLAG_HIDDEN);

    lv_timer_t *t = ui_screen_timer(content, poll, 250, nullptr);
    poll(t);
    return lv_obj_get_screen(content);
}

/* ---------------- satellite pass alerts (any screen) ---------------- */

static bool s_seen_running;

void ui_flights_kill(void)
{
    flights_stop();
    s_seen_running = true; /* the pass alerts must not start it again */
}

void ui_flights_bg_tick(void)
{
    static uint32_t n;
    bool &seen_running = s_seen_running;
    static struct {
        uint32_t norad;
        int64_t aos;
    } done[8] EXT_RAM_BSS_ATTR; /* passes already announced */
    static int done_next;
    if (++n % 5) return; /* every 5 s */
    if (!g_settings.sat_on || !g_settings.sat_alerts) return;

    /* The radar task computes the passes. Start it once for the alerts (it only
       asks adsb.lol while the radar is on screen); if it ran and was stopped
       (e.g. to free memory), leave it stopped until the radar is opened. */
    if (flights_running()) seen_running = true;
    else if (!seen_running && n >= 60 && n % 300 == 0 && wifi_mgr_state() == WIFI_ST_CONNECTED) flights_start();

    sat_pass_t p[6];
    int k = sats_passes(p, 6);
    int64_t now = time(nullptr);
    for (int i = 0; i < k; i++) {
        const sat_pass_t &a = p[i];
        if (!a.visible || a.vis_max_el < g_settings.sat_min_el) continue;
        if (now < a.vis_start - g_settings.sat_lead_min * 60 || now > a.vis_end) continue;
        bool already = false;
        for (auto &d : done) already = already || (d.norad == a.norad && llabs(d.aos - a.aos) < 600);
        if (already) continue;
        done[done_next] = {a.norad, a.aos};
        done_next = (done_next + 1) % 8;
        char title[32], t0[8], msg[140];
        pass_title(a, title, sizeof(title));
        fmt_hm(t0, sizeof(t0), a.vis_start);
        int mins = (int)((a.vis_start - now + 59) / 60);
        if (mins > 0)
            snprintf(msg, sizeof(msg), "%s visible in %d min (%s): from %s, up to %d\xC2\xB0, towards %s", title, mins, t0,
                     sats_compass(a.vis_az0), (int)a.vis_max_el, sats_compass(a.vis_az1));
        else
            snprintf(msg, sizeof(msg), "%s visible now: look %s, up to %d\xC2\xB0, towards %s", title,
                     sats_compass(a.vis_az0), (int)a.vis_max_el, sats_compass(a.vis_az1));
        ui_toast(msg, lv_color_hex(SAT_COL));
        break; /* one at a time */
    }
}
