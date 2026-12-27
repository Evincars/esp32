#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "app_settings.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "flights.h"
#include "maptiles.h"
#include "resman.h"
#include "ui.h"
#include "esp_attr.h"

#define MAP_W 320
#define MAP_H UI_CONTENT_H
#define BTN 30
#define HIT_PX 20       /* tap radius for picking an aircraft */
#define LABEL_MAX 30    /* above this many aircraft only the selected one is labelled */
#define VECTOR_S 60     /* velocity vector length: where it will be in a minute */
#define GLIDE_S 4.0f    /* a new report slides an aircraft over this long instead of jumping */
#define ZOOM_SAVE_TICKS 12 /* zoom written to NVS ~3 s after the last change */
#define ALERT_N 64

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
    int zoom, style;
    bool view_changed;
    uint32_t zoom_tick; /* tick of the last zoom change, 0 = saved */
    uint32_t ticks;
    bool start_failed;
} S EXT_RAM_BSS_ATTR;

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
        int a = std::clamp<int>(f.alt_ft, -9999, 99999);
        if (a >= 10000) snprintf(b, n, "FL%03d", (a + 50) / 100);
        else snprintf(b, n, "%d ft", a);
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

/* radius (nm) the current view needs: its half diagonal */
static int view_radius_nm(void)
{
    flights_status_t st;
    flights_status(&st);
    double lat = st.have_loc ? st.lat : 50;
    double half_diag_px = sqrt((MAP_W / 2.0) * (MAP_W / 2.0) + (MAP_H / 2.0) * (MAP_H / 2.0));
    double km = half_diag_px * map_m_per_px(lat, S.zoom) / 1000.0;
    return std::clamp((int)(km / 1.852) + 1, 5, FL_RADIUS_MAX_NM);
}

/* Projection of the frame on screen (same origin the worker used), falling
   back to the requested view before the first frame exists. */
static bool view_origin(double *ox, double *oy, int *z)
{
    if (S.have_frame) {
        *ox = S.frame.ox;
        *oy = S.frame.oy;
        *z = S.frame.z;
        return true;
    }
    flights_status_t st;
    flights_status(&st);
    if (!st.have_loc) return false;
    double x, y;
    map_world_px(st.lat, st.lon, S.zoom, &x, &y);
    *ox = floor(x) - MAP_W / 2;
    *oy = floor(y) - MAP_H / 2;
    *z = S.zoom;
    return true;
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

static void on_overlay_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_obj_t *obj = (lv_obj_t *)lv_event_get_target(e);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);

    double ox, oy;
    int z;
    if (!view_origin(&ox, &oy, &z)) return;
    flights_status_t st;
    flights_status(&st);
    if (!st.have_loc) return;

    auto project = [&](double lat, double lon, int32_t *sx, int32_t *sy) {
        double x, y;
        map_world_px(lat, lon, z, &x, &y);
        *sx = area.x1 + (int32_t)lround(x - ox);
        *sy = area.y1 + (int32_t)lround(y - oy);
    };

    /* range rings around you */
    int32_t hx, hy;
    project(st.lat, st.lon, &hx, &hy);
    double px_per_km = 1000.0 / map_m_per_px(st.lat, z);
    static const int STEPS[] = {1, 2, 5, 10, 20, 50, 100, 200, 500};
    int step = STEPS[8];
    for (int s : STEPS)
        if (s * px_per_km >= 45) {
            step = s;
            break;
        }
    lv_color_t ringc = light_map() ? lv_color_hex(0x5a6370) : UI_COL_ACCENT;
    for (int k = 1; k <= 4; k++) {
        int32_t r = (int32_t)(k * step * px_per_km);
        if (r > 300) break;
        draw_ring(layer, hx, hy, r, ringc, LV_OPA_40, 1);
        char b[12];
        snprintf(b, sizeof(b), "%d km", k * step);
        draw_text(layer, hx + 3, hy - r - 12, b, ringc);
    }
    /* your watch zone: the overflight list and the zone alerts use it */
    if (g_settings.fl_zone_km) {
        int32_t r = (int32_t)(g_settings.fl_zone_km * px_per_km);
        if (r >= 6 && r < 600) {
            lv_color_t zc = lv_color_hex(0xffb000);
            draw_ring(layer, hx, hy, r, zc, LV_OPA_70, 2);
            char b[16];
            snprintf(b, sizeof(b), "zone %d km", g_settings.fl_zone_km);
            draw_text(layer, hx - r * 7 / 10 - 30, hy + r * 7 / 10 + 2, b, zc);
        }
    }
    /* you: crosshair */
    lv_draw_line_dsc_t ld;
    lv_draw_line_dsc_init(&ld);
    ld.color = UI_COL_ACCENT;
    ld.width = 2;
    ld.p1.x = hx - 6; ld.p1.y = hy; ld.p2.x = hx + 6; ld.p2.y = hy;
    lv_draw_line(layer, &ld);
    ld.p1.x = hx; ld.p1.y = hy - 6; ld.p2.x = hx; ld.p2.y = hy + 6;
    lv_draw_line(layer, &ld);

    float dt = since_fetch_s();
    bool labels = g_settings.fl_labels && S.n <= LABEL_MAX;
    lv_color_t txt = ink();

    for (int pass = 0; pass < 2; pass++) { /* selected aircraft last, on top */
        for (int i = 0; i < S.n; i++) {
            const flight_t &f = S.list[i];
            bool sel = f.icao == S.sel;
            if ((pass == 1) != sel || hidden(f)) continue;
            double lat, lon;
            float trk;
            dead_reckon(i, dt, &lat, &lon, &trk);
            int32_t x, y;
            project(lat, lon, &x, &y);
            if (x < area.x1 - 20 || x > area.x2 + 20 || y < area.y1 - 20 || y > area.y2 + 20) continue;
            lv_color_t col = alt_color(f);
            bool watched = fl_watch_match(f, g_settings.fl_watch);

            if (f.has_track && !f.ground && f.gs_kt >= 30) {
                /* where it will be in a minute (same path, glide included) */
                double la2, lo2;
                dead_reckon(i, dt + VECTOR_S, &la2, &lo2);
                int32_t x2, y2;
                project(la2, lo2, &x2, &y2);
                lv_draw_line_dsc_t v;
                lv_draw_line_dsc_init(&v);
                v.color = col;
                v.width = 1;
                v.opa = LV_OPA_70;
                v.p1.x = x; v.p1.y = y; v.p2.x = x2; v.p2.y = y2;
                lv_draw_line(layer, &v);
            }
            if (watched && !sel) draw_ring(layer, x, y, 11, lv_color_hex(0xffb000), LV_OPA_COVER, 2);
            if (sel) {
                draw_ring(layer, x, y, 12, UI_COL_ACCENT, LV_OPA_COVER, 2);
                if (f.cpa_s > 0) {
                    /* dashed line to the closest point of approach */
                    double t = f.cpa_s - dt;
                    if (t > 0) {
                        double la2, lo2;
                        double d = f.gs_kt * 0.514444 * std::min(t, 3600.0);
                        double tr = f.track * M_PI / 180.0;
                        la2 = lat + d * cos(tr) / 111320.0;
                        lo2 = lon + d * sin(tr) / (111320.0 * cos(lat * M_PI / 180.0));
                        int32_t x2, y2;
                        project(la2, lo2, &x2, &y2);
                        lv_draw_line_dsc_t v;
                        lv_draw_line_dsc_init(&v);
                        v.color = UI_COL_ACCENT;
                        v.width = 1;
                        v.dash_width = 4;
                        v.dash_gap = 3;
                        v.p1.x = x; v.p1.y = y; v.p2.x = x2; v.p2.y = y2;
                        lv_draw_line(layer, &v);
                        draw_ring(layer, x2, y2, 3, UI_COL_ACCENT, LV_OPA_COVER, 2);
                    }
                }
            }
            if (f.has_track && !f.ground) {
                draw_plane(layer, x, y, trk, col, sel);
            } else {
                lv_draw_rect_dsc_t r;
                lv_draw_rect_dsc_init(&r);
                r.bg_color = col;
                r.radius = LV_RADIUS_CIRCLE;
                lv_area_t a = {x - 3, y - 3, x + 3, y + 3};
                lv_draw_rect(layer, &r, &a);
            }
            if (labels || sel || watched) {
                char nb[10], ab[16], line[32];
                fmt_alt(ab, sizeof(ab), f);
                snprintf(line, sizeof(line), "%s %s", name_of(f, nb, sizeof(nb)), ab);
                draw_text(layer, x + 8, y + 2, line, sel ? UI_COL_ACCENT : txt);
            }
        }
    }
}

/* ---------------- selection card ---------------- */

static void update_card(void)
{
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
    char vr[16] = "";
    if (!f->ground && fabsf(f->vrate_fpm) >= 300) snprintf(vr, sizeof(vr), "  %+d fpm", (int)f->vrate_fpm);
    lv_label_set_text_fmt(S.card_l2, "%s  %d kt  %.1f km %s%s", ab, (int)f->gs_kt, f->dist_km, compass(f->brg), vr);
    if (f->cpa_s > 0) {
        float t = f->cpa_s - since_fetch_s();
        char tb[16];
        fmt_dur(tb, sizeof(tb), std::max(t, 0.0f));
        float elev = f->alt_ft != FL_ALT_NONE && !f->ground
                         ? atan2f(f->alt_ft * 0.3048f / 1000.0f, std::max(f->cpa_km, 0.05f)) * 180.0f / (float)M_PI
                         : 0;
        lv_label_set_text_fmt(S.card_l3, "Closest in %s: %.1f km %s, %d\xC2\xB0 up%s%s", tb, f->cpa_km,
                              compass(f->cpa_brg), (int)elev, f->squawk[0] ? "  sq " : "", f->squawk);
    } else {
        lv_label_set_text_fmt(S.card_l3, "%s%s%s", f->ground ? "On the ground" : "Moving away / no track",
                              f->squawk[0] ? "  sq " : "", f->squawk);
    }
}

static void on_overlay_click(lv_event_t *e)
{
    lv_obj_t *obj = (lv_obj_t *)lv_event_get_target(e);
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    double ox, oy;
    int z;
    if (!view_origin(&ox, &oy, &z)) return;
    float dt = since_fetch_s();
    int best = -1;
    int32_t best_d2 = HIT_PX * HIT_PX;
    for (int i = 0; i < S.n; i++) {
        if (hidden(S.list[i])) continue;
        double lat, lon, x, y;
        dead_reckon(i, dt, &lat, &lon);
        map_world_px(lat, lon, z, &x, &y);
        int32_t dx = area.x1 + (int32_t)lround(x - ox) - p.x, dy = area.y1 + (int32_t)lround(y - oy) - p.y;
        int32_t d2 = dx * dx + dy * dy;
        if (d2 < best_d2) {
            best_d2 = d2;
            best = i;
        }
    }
    S.sel = best >= 0 ? S.list[best].icao : 0;
    update_card();
    lv_obj_invalidate(S.overlay);
}

/* ---------------- sheets ---------------- */

static void on_row_pick(lv_event_t *e)
{
    S.sel = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    ui_sheet_close((lv_obj_t *)lv_event_get_target(e));
    update_card();
    lv_obj_invalidate(S.overlay);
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
        snprintf(right, sizeof(right), "%s  %.0f km %s", ab, f.dist_km, compass(f.brg));
        const char *al = fl_airline(f.flight);
        snprintf(sub, sizeof(sub), "%s%s%s%s%d kt%s", al, al[0] ? "  " : "", f.reg, f.reg[0] ? "  " : "",
                 (int)f.gs_kt, f.emergency ? "  EMERGENCY" : "");
        list_row(body, f.icao, left, right, sub, alt_color(f));
    }
    if (shown == 0) ui_label(body, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "Only aircraft on the ground (hidden).");
    if (left_out) {
        char b[48];
        snprintf(b, sizeof(b), "+ %d more (zoom in)", left_out);
        ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, b);
    }
}

static int cmp_cpa(const void *a, const void *b)
{
    float ta = ((const flight_t *)a)->cpa_s, tb = ((const flight_t *)b)->cpa_s;
    return ta < tb ? -1 : ta > tb;
}

static void on_passes(lv_event_t *)
{
    lv_obj_t *body = ui_sheet(S.content, "Overflight prediction");
    lv_obj_set_style_pad_row(body, 4, 0);
    char it[200];
    snprintf(it, sizeof(it),
             "Aircraft whose current heading brings them within your %d km zone in the next 30 min, soonest first "
             "(straight-line estimate - turns and descents change it). Zone size: radar settings.",
             g_settings.fl_zone_km);
    lv_obj_t *intro = ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, it);
    lv_label_set_long_mode(intro, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(intro, LV_PCT(100));

    auto *tmp = (flight_t *)heap_caps_malloc(sizeof(flight_t) * FL_MAX, MALLOC_CAP_SPIRAM);
    if (!tmp) return;
    float dt = since_fetch_s();
    int m = 0;
    for (int i = 0; i < S.n; i++) {
        const flight_t &f = S.list[i];
        if (!hidden(f) && f.cpa_s > dt && f.cpa_s - dt < 1800 && f.cpa_km < g_settings.fl_zone_km) tmp[m++] = f;
    }
    qsort(tmp, m, sizeof(flight_t), cmp_cpa);
    if (m == 0) ui_label(body, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "Nothing heading your way right now.");
    for (int i = 0; i < m && i < 40; i++) {
        const flight_t &f = tmp[i];
        char nb[10], ab[16], tb[16], left[32], right[40], sub[56];
        fmt_alt(ab, sizeof(ab), f);
        fmt_dur(tb, sizeof(tb), f.cpa_s - dt);
        float elev = f.alt_ft != FL_ALT_NONE
                         ? atan2f(f.alt_ft * 0.3048f / 1000.0f, std::max(f.cpa_km, 0.05f)) * 180.0f / (float)M_PI
                         : 0;
        snprintf(left, sizeof(left), "in %s  %s", tb, name_of(f, nb, sizeof(nb)));
        snprintf(right, sizeof(right), "%.1f km %s", f.cpa_km, compass(f.cpa_brg));
        snprintf(sub, sizeof(sub), "%s %s  %d kt  %d\xC2\xB0 above horizon%s", f.type, ab, (int)f.gs_kt, (int)elev,
                 f.cpa_km < 2 ? "  OVERHEAD" : "");
        list_row(body, f.icao, left, right, sub, f.cpa_km < 2 ? UI_COL_BAD : alt_color(f));
    }
    free(tmp);
}

/* ---- settings sheet ---- */

static void on_manual_done(const char *text, void *)
{
    double lat, lon;
    if (text && (sscanf(text, "%lf , %lf", &lat, &lon) == 2 || sscanf(text, "%lf %lf", &lat, &lon) == 2) &&
        fabs(lat) <= 85 && fabs(lon) <= 180) {
        flights_set_manual(lat, lon);
        flights_persist();
        ui_toast("Location set", UI_COL_GOOD);
    } else if (text && text[0]) {
        ui_toast("Use: 50.0755, 14.4378", UI_COL_BAD);
    }
    ui_go(UI_SCR_FLIGHTS);
}

static void on_manual(lv_event_t *)
{
    flights_status_t st;
    flights_status(&st);
    char cur[40] = "";
    if (st.have_loc) snprintf(cur, sizeof(cur), "%.4f, %.4f", st.lat, st.lon);
    ui_text_input("Location (lat, lon)", "50.0755, 14.4378", cur, false, on_manual_done, nullptr, UI_SCR_FLIGHTS);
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
    ui_go(UI_SCR_FLIGHTS);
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
    lv_obj_invalidate(S.overlay);
}

static const uint8_t ZONES[] = {5, 10, 20, 30, 50, 100};

static void on_zone(lv_event_t *e)
{
    unsigned i = lv_dropdown_get_selected((lv_obj_t *)lv_event_get_target(e));
    if (i >= sizeof(ZONES)) return;
    g_settings.fl_zone_km = ZONES[i];
    app_settings_save();
    lv_obj_invalidate(S.overlay);
}

static void on_switch(lv_event_t *e)
{
    bool *v = (bool *)lv_event_get_user_data(e);
    *v = lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED);
    app_settings_save();
    lv_obj_invalidate(S.overlay);
}

static void on_watch_done(const char *text, void *)
{
    if (text) {
        strlcpy(g_settings.fl_watch, text, sizeof(g_settings.fl_watch));
        app_settings_save();
        ui_toast(text[0] ? "Watch list saved" : "Watch list cleared", UI_COL_GOOD);
    }
    ui_go(UI_SCR_FLIGHTS);
}

static void on_watch(lv_event_t *)
{
    ui_text_input("Watch list (comma separated)", "OK-TVS, CSA, RYR12, #4b1814", g_settings.fl_watch, false,
                  on_watch_done, nullptr, UI_SCR_FLIGHTS);
}

static lv_obj_t *set_row(lv_obj_t *body, const char *title)
{
    lv_obj_t *row = ui_card(body);
    lv_obj_set_size(row, LV_PCT(100), 38);
    lv_obj_t *t = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, title);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 0, 0);
    return row;
}

static lv_obj_t *set_dropdown(lv_obj_t *row, const char *opts, int sel, int w)
{
    lv_obj_t *dd = lv_dropdown_create(row);
    lv_dropdown_set_options(dd, opts);
    lv_dropdown_set_selected(dd, sel);
    lv_obj_set_size(dd, w, 28);
    lv_obj_set_style_pad_ver(dd, 5, 0);
    lv_obj_set_style_radius(dd, 3, 0);
    lv_obj_set_style_bg_color(dd, UI_COL_CARD_HI, 0);
    lv_obj_set_style_border_color(dd, UI_COL_BORDER, 0);
    lv_obj_set_style_text_font(dd, &lv_font_montserrat_12, 0);
    lv_obj_align(dd, LV_ALIGN_RIGHT_MID, 0, 0);
    return dd;
}

static void on_settings(lv_event_t *)
{
    lv_obj_t *body = ui_sheet(S.content, "Radar settings");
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
            if (st.acc_m >= 2000) lv_label_set_text_fmt(ui_kv_row(card, "Accuracy"), "+/-%.0f km", st.acc_m / 1000);
            else lv_label_set_text_fmt(ui_kv_row(card, "Accuracy"), "+/-%.0f m", st.acc_m);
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
    lv_obj_set_height(b1, 30);
    lv_obj_add_event_cb(b1, on_locate, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *b2 = ui_button_outline(br, "Set by hand");
    lv_obj_set_flex_grow(b2, 1);
    lv_obj_set_height(b2, 30);
    lv_obj_add_event_cb(b2, on_manual, LV_EVENT_CLICKED, nullptr);

    ui_caption(body, "MAP AND DATA");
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
    lv_obj_set_size(sw, 40, 22);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
    if (g_settings.fl_labels) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, on_labels, LV_EVENT_VALUE_CHANGED, nullptr);

    auto add_switch = [&](const char *title, bool *v) {
        lv_obj_t *r = set_row(body, title);
        lv_obj_t *w = lv_switch_create(r);
        lv_obj_set_size(w, 40, 22);
        lv_obj_align(w, LV_ALIGN_RIGHT_MID, 0, 0);
        if (*v) lv_obj_add_state(w, LV_STATE_CHECKED);
        lv_obj_add_event_cb(w, on_switch, LV_EVENT_VALUE_CHANGED, v);
    };
    add_switch("Hide aircraft on the ground", &g_settings.fl_hide_gnd);

    ui_caption(body, "ZONE AND ALERTS");
    int zsel = 2;
    for (int i = 0; i < (int)sizeof(ZONES); i++)
        if (ZONES[i] == g_settings.fl_zone_km) zsel = i;
    lv_obj_add_event_cb(set_dropdown(set_row(body, "Watch zone radius"), "5 km\n10 km\n20 km\n30 km\n50 km\n100 km",
                                     zsel, 90),
                        on_zone, LV_EVENT_VALUE_CHANGED, nullptr);
    add_switch("Alerts (emergency, watched, zone)", &g_settings.fl_alerts);
    char wt[48];
    snprintf(wt, sizeof(wt), "Watch: %.24s%s", g_settings.fl_watch[0] ? g_settings.fl_watch : "none",
             strlen(g_settings.fl_watch) > 24 ? "..." : "");
    lv_obj_t *wr = set_row(body, wt);
    lv_obj_t *wb = ui_button_outline(wr, "Edit");
    lv_obj_set_size(wb, 70, 28);
    lv_obj_align(wb, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(wb, on_watch, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *kr = set_row(body, g_settings.fl_key[0] ? "API key: set" : "API key: none");
    lv_obj_t *kb = ui_button_outline(kr, "Edit");
    lv_obj_set_size(kb, 70, 28);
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
                              "when one is mounted.");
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
        char nb[10], ab[16];
        fmt_alt(ab, sizeof(ab), f);
        const char *name = name_of(f, nb, sizeof(nb));
        if (fresh & AL_EMERG) {
            if (prio < 3)
                snprintf(msg, sizeof(msg), "EMERGENCY %s squawk %s, %.0f km %s, %s", name,
                         f.squawk[0] ? f.squawk : "?", f.dist_km, compass(f.brg), ab);
            prio = 3;
            col = UI_COL_BAD;
        } else if (fresh & AL_WATCH) {
            if (prio < 2) {
                snprintf(msg, sizeof(msg), "Watched %s in range: %.0f km %s, %s", name, f.dist_km, compass(f.brg), ab);
                col = lv_color_hex(0xffb000);
                prio = 2;
            }
        } else if (++nzone && prio <= 1) {
            const char *al = fl_airline(f.flight);
            if (nzone == 1)
                snprintf(msg, sizeof(msg), "%s%s%s%s in your zone: %.1f km %s, %s", name, al[0] ? " (" : "", al,
                         al[0] ? ")" : "", f.dist_km, compass(f.brg), ab);
            else
                snprintf(msg, sizeof(msg), "%d aircraft entered your %d km zone", nzone, g_settings.fl_zone_km);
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
    if (!flights_running()) {
        /* retry every ~3 s: the user may have stopped something in the dialog */
        if (S.ticks % 12 == 1) {
            fl_start_t r = flights_start();
            if (r != FL_START_OK && !S.start_failed) show_start_failure(r);
            S.start_failed = r != FL_START_OK;
        }
    }
    flights_ui_active(true, view_radius_nm());
    flights_persist();
    flights_map_request(S.zoom, S.style, MAP_W, MAP_H, bg565());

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
        lv_obj_remove_flag(S.img, LV_OBJ_FLAG_HIDDEN);
        S.frame = meta;
        S.have_frame = true;
        lv_obj_invalidate(S.overlay);
    }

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
        lv_obj_invalidate(S.overlay);
    } else if (S.ticks % 4 == 0 || since_fetch_s() < GLIDE_S + 0.3f) {
        /* dead reckoning: let them move between queries (4x as often while
           they glide to a new report) */
        lv_obj_invalidate(S.overlay);
        if (S.sel && S.ticks % 4 == 0) update_card();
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
        int k = snprintf(line, sizeof(line), "%d aircraft  %d nm  %ds ago", st.count, st.radius_nm, age);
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
        flights_refresh_now(); /* the radius changed with the zoom */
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
    S.list = S.next = nullptr;
    S.glide = s_glide_old = nullptr;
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

    lv_obj_t *content = ui_screen_create("Flight radar", true);
    S.content = content;
    lv_obj_set_style_pad_all(content, 0, 0);
    lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(content, on_delete, LV_EVENT_DELETE, nullptr);

    S.img = lv_image_create(content);
    lv_obj_set_pos(S.img, 0, 0);
    lv_obj_set_size(S.img, MAP_W, MAP_H);
    lv_obj_add_flag(S.img, LV_OBJ_FLAG_HIDDEN);

    S.overlay = lv_obj_create(content);
    lv_obj_remove_style_all(S.overlay);
    lv_obj_set_pos(S.overlay, 0, 0);
    lv_obj_set_size(S.overlay, MAP_W, MAP_H);
    lv_obj_add_flag(S.overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(S.overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(S.overlay, on_overlay_draw, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_add_event_cb(S.overlay, on_overlay_click, LV_EVENT_CLICKED, nullptr);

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

    /* selected aircraft */
    S.card = ui_card(content);
    lv_obj_set_size(S.card, MAP_W - BTN - 16, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(S.card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(S.card, 4, 0);
    lv_obj_set_style_pad_row(S.card, 1, 0);
    lv_obj_set_style_bg_opa(S.card, LV_OPA_90, 0);
    lv_obj_align(S.card, LV_ALIGN_BOTTOM_LEFT, 4, -16);
    S.card_l1 = ui_label(S.card, &lv_font_montserrat_12, UI_COL_ACCENT, "");
    S.card_l2 = ui_label(S.card, &lv_font_montserrat_10, UI_COL_TEXT, "");
    S.card_l3 = ui_label(S.card, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_obj_add_flag(S.card, LV_OBJ_FLAG_HIDDEN);

    lv_timer_t *t = ui_screen_timer(content, poll, 250, nullptr);
    poll(t);
    return lv_obj_get_screen(content);
}
