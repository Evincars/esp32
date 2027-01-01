#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <strings.h>

#include "esp_heap_caps.h"
#define LODEPNG_NO_COMPILE_CPP
#include "libs/lodepng/lodepng.h"

#include "app_settings.h"
#include "bt_mgr.h"
#include "ftp_server.h"
#include "netid.h"
#include "netping.h"
#include "portscan.h"
#include "repeater.h"
#include "flights.h"
#include "rogue_ap.h"
#include "sdcard.h"
#include "sniffer.h"
#include "spectrum.h"
#include "ssh_server.h"
#include "sysmon.h"
#include "tvcast.h"
#include "time_sync.h"
#include "ui.h"
#include "web_server.h"
#include "wifi_attack.h"
#include "wifi_csi.h"
#include "wifi_ftm.h"
#include "wifi_hs.h"
#include "wifi_pwn.h"
#include "wifi_arp.h"
#include "wifi_mgr.h"
#include "wg_vpn.h"

#define COLS 2
#define GAP 4
#define TILE_H 46

typedef struct {
    const char *title;
    ui_screen_id_t target;
    const char *cat;        /* category header shown before this tile when it changes */
    bool disabled = false;  /* shown greyed out and not tappable (feature unavailable) */
} tile_def_t;

static const tile_def_t TILES[] = {
    {"Scanner", UI_SCR_SCANNER, "WI-FI"}, {"Channels", UI_SCR_CHANNELS, nullptr},
    {"Spectrum", UI_SCR_SPECTRUM, nullptr}, {"Network", UI_SCR_NETWORK, nullptr},
    {"Port scan", UI_SCR_PORTS, nullptr},   {"Ping", UI_SCR_PING, nullptr},
    {"Sniffer", UI_SCR_SNIFFER, nullptr},

    {"Deauth", UI_SCR_DEAUTH, "RF / ATTACKS"}, {"Beacon spam", UI_SCR_BEACON, nullptr},
    {"Handshake", UI_SCR_HANDSHAKE, nullptr},  {"Probe / Karma", UI_SCR_KARMA, nullptr},
    {"BLE spam", UI_SCR_BLESPAM, nullptr},     {"Pwnagotchi", UI_SCR_PWN, nullptr},
    {"ARP spoof", UI_SCR_ARP, nullptr},        {"Bad BLE", UI_SCR_BADBLE, nullptr},
    {"Rogue AP", UI_SCR_ROGUE, nullptr},       {"CSI Radar", UI_SCR_CSI, nullptr},

    {"Repeater", UI_SCR_REPEATER, "NETWORK TOOLS"}, {"MAC identity", UI_SCR_IDENTITY, nullptr},
    {"SSH", UI_SCR_SSH, nullptr},                   {"Web server", UI_SCR_WEB, nullptr},
    {"FTP server", UI_SCR_FTP, nullptr},          {"Flight radar", UI_SCR_FLIGHTS, nullptr},
    {"WireGuard VPN", UI_SCR_WG, nullptr},

    {"Bluetooth", UI_SCR_BLUETOOTH, "DEVICES"}, {"TV cast", UI_SCR_TVCAST, nullptr},
    {"SD card", UI_SCR_SDCARD, nullptr},        {"Files", UI_SCR_FILES, nullptr},

    {"System", UI_SCR_SYSTEM, "SYSTEM"}, {"Clock", UI_SCR_CLOCK, nullptr},
    {"Settings", UI_SCR_SETTINGS, nullptr}, {"About", UI_SCR_ABOUT, nullptr},
};
#define TILE_COUNT (int)(sizeof(TILES) / sizeof(TILES[0]))

static lv_obj_t *s_values[TILE_COUNT];
/* Per-tile stop button, shown on long-running services (flight radar, web, FTP,
   SSH, VPN) while they run, so the user can kill them straight from the dashboard. */
static lv_obj_t *s_stop_btn[TILE_COUNT];
/* Category body container per tile: tiles with the same category share one, so
   collapsing the header hides exactly those tiles. nullptr before the layout
   is built. */
static lv_obj_t *s_tile_bodies[TILE_COUNT];
/* Chevron label per category index; its text flips between ▸ (collapsed) and
   ▾ (expanded) so the dashboard tells you at a glance what's folded away. */
#define MAX_CATS 16
static lv_obj_t *s_cat_arrow[MAX_CATS];
static int s_cat_count;
static int32_t s_scroll_y; /* remember the dashboard scroll position across visits */
/* header button that folds or unfolds every category at once */
static lv_obj_t *s_collapse_all_btn;

static void on_menu_delete(lv_event_t *e)
{
    s_scroll_y = lv_obj_get_scroll_y((lv_obj_t *)lv_event_get_user_data(e));
}

/* which tiles carry a dashboard stop button */
static bool tile_has_stop(ui_screen_id_t t)
{
    return t == UI_SCR_FLIGHTS || t == UI_SCR_WEB || t == UI_SCR_FTP || t == UI_SCR_SSH || t == UI_SCR_WG;
}

static bool feature_running(ui_screen_id_t t)
{
    switch (t) {
    case UI_SCR_FLIGHTS: { flights_status_t st; flights_status(&st); return st.running; }
    case UI_SCR_WEB: return web_server_running();
    case UI_SCR_FTP: { ftp_stats_t st; ftp_server_stats(&st); return st.running; }
    case UI_SCR_SSH: return ssh_server_running();
    case UI_SCR_WG: return wg_running();
    default: return false;
    }
}

static void on_tile_stop(lv_event_t *e)
{
    lv_event_stop_bubbling(e); /* don't let the tap fall through and open the screen */
    ui_screen_id_t t = (ui_screen_id_t)(intptr_t)lv_event_get_user_data(e);
    const char *msg = "Stopped";
    switch (t) {
    case UI_SCR_FLIGHTS: ui_flights_kill(); msg = "Flight radar stopped"; break;
    case UI_SCR_WEB: web_server_stop(); msg = "Web server stopped"; break;
    case UI_SCR_FTP: ftp_server_stop(); msg = "FTP server stopped"; break;
    case UI_SCR_SSH: ssh_server_stop(); msg = "SSH server stopped"; break;
    case UI_SCR_WG: wg_stop(); msg = "WireGuard stopping"; break;
    default: break;
    }
    lv_obj_add_flag((lv_obj_t *)lv_event_get_target(e), LV_OBJ_FLAG_HIDDEN);
    ui_toast(msg, UI_COL_GOOD);
}

static void on_tile_clicked(lv_event_t *e)
{
    ui_go((ui_screen_id_t)(intptr_t)lv_event_get_user_data(e));
}

/* Live one-liner on the second line of each tile. */
static void set_value(int i, lv_color_t col, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_value(int i, lv_color_t col, const char *fmt, ...)
{
    if (!s_values[i]) return;
    char buf[32];
    va_list ap;
    va_start(ap, fmt);
    lv_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    lv_label_set_text(s_values[i], buf);
    lv_obj_set_style_text_color(s_values[i], col, 0);
}

static void apply_collapse(int cat, bool collapsed)
{
    if (cat < 0 || cat >= s_cat_count) return;
    /* flip the chevron */
    if (s_cat_arrow[cat]) lv_label_set_text(s_cat_arrow[cat], collapsed ? LV_SYMBOL_RIGHT : LV_SYMBOL_DOWN);
    /* walk the tiles in this category and show/hide their shared body */
    int c = -1;
    for (int i = 0; i < TILE_COUNT; i++) {
        if (TILES[i].cat) c++;
        if (c != cat) continue;
        lv_obj_t *body = s_tile_bodies[i];
        if (!body) continue;
        if (collapsed) lv_obj_add_flag(body, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(body, LV_OBJ_FLAG_HIDDEN);
    }
}

static uint32_t cat_mask(void)
{
    return s_cat_count >= 32 ? 0xFFFFFFFFu : ((1u << s_cat_count) - 1u);
}

static bool all_collapsed(void)
{
    uint32_t m = cat_mask();
    return (g_settings.menu_cat_collapsed & m) == m;
}

/* the header button shows what a tap would do: a down chevron offers "expand all"
   when everything is folded, an up chevron offers "collapse all" otherwise */
static void refresh_collapse_all_icon(void)
{
    if (!s_collapse_all_btn) return;
    lv_label_set_text(lv_obj_get_child(s_collapse_all_btn, 0),
                      all_collapsed() ? LV_SYMBOL_DOWN : LV_SYMBOL_UP);
}

static void on_cat_clicked(lv_event_t *e)
{
    int cat = (int)(intptr_t)lv_event_get_user_data(e);
    bool now_collapsed = !(g_settings.menu_cat_collapsed & (1u << cat));
    if (now_collapsed) g_settings.menu_cat_collapsed |= (1u << cat);
    else g_settings.menu_cat_collapsed &= ~(1u << cat);
    app_settings_save();
    apply_collapse(cat, now_collapsed);
    refresh_collapse_all_icon();
}

static void on_collapse_all(lv_event_t *)
{
    bool collapse = !all_collapsed(); /* fold everything unless it already is, then unfold */
    uint32_t m = cat_mask();
    if (collapse) g_settings.menu_cat_collapsed |= m;
    else g_settings.menu_cat_collapsed &= ~m;
    app_settings_save();
    for (int c = 0; c < s_cat_count; c++) apply_collapse(c, collapse);
    refresh_collapse_all_icon();
}

static void update(lv_timer_t *)
{
    lv_color_t dim = UI_COL_TEXT_DIM;
    for (int i = 0; i < TILE_COUNT; i++) {
        if (TILES[i].disabled) {
            set_value(i, dim, "unavailable");
            continue;
        }
        switch (TILES[i].target) {
        case UI_SCR_SCANNER: {
            int n = wifi_mgr_ap_count();
            if (n) set_value(i, dim, "%d APs", n);
            else set_value(i, dim, "%s", wifi_mgr_scanning() ? "scanning" : "-");
            break;
        }
        case UI_SCR_CHANNELS:
            set_value(i, dim, "2.4 GHz");
            break;
        case UI_SCR_SPECTRUM:
            if (spectrum_running()) set_value(i, UI_COL_ACCENT, "sweeping");
            else set_value(i, dim, "waterfall");
            break;
        case UI_SCR_NETWORK: {
            wifi_conn_info_t info;
            if (wifi_mgr_conn_info(&info)) set_value(i, UI_COL_GOOD, IPSTR, IP2STR(&info.ip.ip));
            else if (wifi_mgr_state() == WIFI_ST_CONNECTING) set_value(i, UI_COL_ACCENT, "joining");
            else set_value(i, dim, "offline");
            break;
        }
        case UI_SCR_PORTS: {
            ps_status_t st;
            portscan_status(&st);
            if (st.running) set_value(i, UI_COL_ACCENT, "%d/%d", st.ports_done, st.ports_total);
            else if (st.hosts_total) set_value(i, dim, "%d open", st.open_count);
            else set_value(i, dim, "idle");
            break;
        }
        case UI_SCR_SNIFFER: {
            sniff_stats_t st;
            sniffer_stats(&st);
            if (sniffer_running()) set_value(i, UI_COL_ACCENT, "%lu pkts", (unsigned long)st.total);
            else set_value(i, dim, "stopped");
            break;
        }
        case UI_SCR_PING: {
            netping_status_t st;
            netping_status(&st);
            if (st.error[0]) set_value(i, UI_COL_BAD, "error");
            else if (st.resolving) set_value(i, UI_COL_ACCENT, "resolving");
            else if (st.running) {
                unsigned loss = st.sent ? (unsigned)((st.sent - st.received) * 100 / st.sent) : 0;
                set_value(i, loss == 0 ? UI_COL_GOOD : loss < 50 ? UI_COL_ACCENT : UI_COL_BAD,
                          "%lu/%lu  %u%%", (unsigned long)st.received, (unsigned long)st.sent, loss);
            } else set_value(i, dim, "idle");
            break;
        }
        case UI_SCR_DEAUTH: {
            attack_status_t st;
            wifi_attack_deauth_status(&st);
            if (st.running) set_value(i, UI_COL_BAD, "%lu/s", (unsigned long)st.pps);
            else set_value(i, dim, "idle");
            break;
        }
        case UI_SCR_BEACON: {
            attack_status_t st;
            wifi_attack_beacon_status(&st);
            if (st.running) set_value(i, UI_COL_ACCENT, "%lu/s", (unsigned long)st.pps);
            else set_value(i, dim, "idle");
            break;
        }
        case UI_SCR_HANDSHAKE: {
            wifi_hs_status_t st;
            wifi_hs_status(&st);
            if (st.running) set_value(i, UI_COL_BAD, "ch%d %lu EAPOL", st.channel, (unsigned long)st.eapol);
            else set_value(i, dim, "capture");
            break;
        }
        case UI_SCR_KARMA: {
            attack_status_t st;
            wifi_attack_karma_status(&st);
            attack_status_t pp;
            wifi_attack_probe_status(&pp);
            if (st.running) set_value(i, UI_COL_BAD, "%d SSIDs", wifi_attack_karma_ssids());
            else if (pp.running) set_value(i, UI_COL_BAD, "probe %lu/s", (unsigned long)pp.pps);
            else set_value(i, dim, "lure");
            break;
        }
        case UI_SCR_BLESPAM:
            if (bt_spam_running()) set_value(i, UI_COL_BAD, "%s", BT_SPAM_NAMES[bt_spam_mode()]);
            else set_value(i, dim, "off");
            break;
        case UI_SCR_PWN: {
            wifi_pwn_status_t st;
            wifi_pwn_status(&st);
            if (st.running) set_value(i, UI_COL_GOOD, "ch%d  %lu caught", st.channel, (unsigned long)st.eapol);
            else set_value(i, dim, "idle");
            break;
        }
        case UI_SCR_ARP: {
            wifi_arp_status_t st;
            wifi_arp_status(&st);
            if (st.running) set_value(i, UI_COL_BAD, "%lu sent", (unsigned long)st.packets);
            else set_value(i, dim, "mitm");
            break;
        }
        case UI_SCR_BADBLE: {
            badble_status_t st;
            bt_badble_status(&st);
            if (st.active) set_value(i, UI_COL_BAD, "%s", bt_badble_state_str(st.state));
            else set_value(i, dim, "hid");
            break;
        }
        case UI_SCR_ROGUE: {
            rogue_status_t st;
            rogue_ap_status(&st);
            if (st.running) set_value(i, UI_COL_BAD, "%d cli %d cap", st.clients, st.cred_count);
            else set_value(i, dim, "off");
            break;
        }
        case UI_SCR_CSI: {
            csi_status_t st;
            wifi_csi_status(&st);
            if (st.running && st.calibrating) set_value(i, UI_COL_ACCENT, "calibrating %d%%", st.calib_pct);
            else if (st.running)
                set_value(i, st.moving ? UI_COL_BAD : st.present ? UI_COL_ACCENT : UI_COL_GOOD, "%s  %d Hz",
                          st.moving ? "motion" : st.present ? "present" : "empty", st.rate_hz);
            else set_value(i, dim, "off");
            break;
        }
        case UI_SCR_REPEATER: {
            repeater_status_t st;
            repeater_status(&st);
            if (st.running) set_value(i, UI_COL_GOOD, "%d cli", st.clients);
            else set_value(i, dim, "off");
            break;
        }
        case UI_SCR_IDENTITY:
            set_value(i, netid_spoofed() ? UI_COL_ACCENT : dim, "%s", netid_spoofed() ? "HP spoof" : "factory");
            break;
        case UI_SCR_BLUETOOTH:
            if (bt_connected()) set_value(i, UI_COL_GOOD, "connected");
            else if (bt_broadcast_running()) set_value(i, UI_COL_BAD, "broadcast");
            else if (bt_peripheral_running()) set_value(i, UI_COL_ACCENT, "advertising");
            else if (bt_scanning()) set_value(i, UI_COL_ACCENT, "%d scan", bt_scan_count());
            else set_value(i, dim, "idle");
            break;
        case UI_SCR_TVCAST: {
            char tv[40];
            ui_tvcast_selected_name(tv, sizeof(tv));
            if (tv[0]) set_value(i, UI_COL_GOOD, "%s", tv);
            else set_value(i, dim, "DIAL");
            break;
        }
        case UI_SCR_FLIGHTS: {
            flights_status_t st;
            flights_status(&st);
            if (!st.running) set_value(i, dim, "%s", st.have_loc ? "off" : "adsb.lol");
            else if (st.updated_us) set_value(i, UI_COL_GOOD, "%d aircraft", st.count);
            else if (st.locating) set_value(i, UI_COL_ACCENT, "locating");
            else set_value(i, dim, "idle");
            break;
        }
        case UI_SCR_WG: {
            wg_status_t st;
            wg_status(&st);
            if (!st.running) set_value(i, st.msg_bad ? UI_COL_BAD : dim, "%s", st.msg_bad ? "error" : "off");
            else if (st.stopping) set_value(i, dim, "stopping");
            else if (!st.up) set_value(i, st.msg_bad ? UI_COL_BAD : UI_COL_ACCENT, "%s", st.msg_bad ? "error" : "starting");
            else if (st.mode == WG_MODE_CLIENT)
                set_value(i, st.cl_handshake ? UI_COL_GOOD : UI_COL_ACCENT, "%s", st.cl_handshake ? "connected" : "connecting");
            else if (st.peers_up) set_value(i, UI_COL_GOOD, "%d/%d connected", st.peers_up, st.peers);
            else set_value(i, UI_COL_ACCENT, "listening, %d clients", st.peers);
            break;
        }
        case UI_SCR_SDCARD: {
            sd_status_t st;
            sdcard_status(&st);
            if (st.state == SD_ST_FORMATTING) set_value(i, UI_COL_ACCENT, "format %d%%", st.progress);
            else if (st.state == SD_ST_PROBING) set_value(i, UI_COL_ACCENT, "checking");
            else if (st.state == SD_ST_NO_CARD) set_value(i, dim, "no card");
            else if (st.state == SD_ST_ERROR) set_value(i, UI_COL_BAD, "error");
            else if (st.mounted) set_value(i, UI_COL_GOOD, "%s %.0f GB free", st.fs, st.free / 1e9);
            else if (st.state == SD_ST_READY) set_value(i, UI_COL_BAD, "%s", st.fs);
            else set_value(i, dim, "tap to check");
            break;
        }
        case UI_SCR_SSH:
            if (ssh_server_running()) set_value(i, ssh_server_clients() ? UI_COL_GOOD : UI_COL_ACCENT, ":%u%s",
                                                ssh_server_port(), ssh_server_clients() ? " conn" : "");
            else set_value(i, dim, "off");
            break;
        case UI_SCR_FTP: {
            ftp_stats_t st;
            ftp_server_stats(&st);
            if (st.running) set_value(i, st.active ? UI_COL_GOOD : UI_COL_ACCENT, ":%u%s", st.port,
                                      st.active ? " conn" : "");
            else set_value(i, dim, "off");
            break;
        }
        case UI_SCR_FILES:
            set_value(i, dim, "flash + SD");
            break;
        case UI_SCR_WEB:
            if (web_server_running()) set_value(i, UI_COL_GOOD, "on :80");
            else set_value(i, dim, "off");
            break;
        case UI_SCR_SYSTEM: {
            sysmon_t s;
            sysmon_get(&s);
            set_value(i, dim, "%d%%  %d\xC2\xB0""C", (int)((s.cpu[0] + s.cpu[1]) / 2), (int)s.temp_c);
            break;
        }
        case UI_SCR_CLOCK:
            if (time_sync_valid()) {
                time_t now = time(nullptr);
                struct tm tm;
                localtime_r(&now, &tm);
                set_value(i, dim, "%02d:%02d", tm.tm_hour, tm.tm_min);
            } else {
                set_value(i, dim, "not synced");
            }
            break;
        case UI_SCR_SETTINGS:
            set_value(i, dim, "%s", g_pal->name);
            break;
        default:
            set_value(i, dim, "Evincars");
            break;
        }
        if (s_stop_btn[i]) {
            if (feature_running(TILES[i].target)) lv_obj_remove_flag(s_stop_btn[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(s_stop_btn[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ---------------- dashboard wallpaper (procedural, no image assets) ---------------- */

const char *const UI_WALLPAPER_NAMES[UI_WALLPAPER_COUNT] = {
    "None", "Code", "Matrix", "Hex dump", "Circuit",
};

/* ---- image wallpapers: PNGs from /sdcard/wallpapers or /flash/wallpapers ---- */

int ui_wallpaper_images(char paths[][64], char names[][40], int max)
{
    const char *dirs[] = {"/sdcard/wallpapers", "/flash/wallpapers"};
    int n = 0;
    for (int di = 0; di < 2 && n < max; di++) {
        DIR *d = opendir(dirs[di]);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d)) && n < max) {
            const char *nm = e->d_name;
            int L = (int)strlen(nm);
            if (L < 5 || strcasecmp(nm + L - 4, ".png") != 0) continue;
            snprintf(paths[n], 64, "%s/%s", dirs[di], nm);
            int cl = L - 4;
            if (cl > 39) cl = 39;
            memcpy(names[n], nm, cl);
            names[n][cl] = 0;
            n++;
        }
        closedir(d);
    }
    return n;
}

/* Decoded image wallpaper, cached across dashboard rebuilds so it is read and
   decoded from disk only when the chosen file changes. */
static uint16_t *s_wp_px;
static lv_image_dsc_t s_wp_dsc;
static char s_wp_loaded[64];

static bool wp_load_image(const char *path)
{
    if (s_wp_px && strcmp(s_wp_loaded, path) == 0) return true; /* already cached */
    if (s_wp_px) { heap_caps_free(s_wp_px); s_wp_px = nullptr; }
    s_wp_loaded[0] = 0;

    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long fn = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fn <= 0 || fn > 2 * 1024 * 1024) { fclose(f); return false; }
    uint8_t *data = (uint8_t *)heap_caps_malloc((size_t)fn, MALLOC_CAP_SPIRAM);
    if (!data) { fclose(f); return false; }
    size_t rd = fread(data, 1, (size_t)fn, f);
    fclose(f);
    if (rd != (size_t)fn) { heap_caps_free(data); return false; }

    unsigned char *img = nullptr;
    unsigned tw = 0, th = 0;
    unsigned err = lodepng_decode24(&img, &tw, &th, data, (size_t)fn);
    heap_caps_free(data);
    auto *db = (lv_draw_buf_t *)img; /* LVGL's lodepng returns a draw buffer (see maptiles.cpp) */
    if (err || !db || !db->data || !tw || !th || db->data_size < (uint32_t)tw * th * 3) {
        if (db) lv_draw_buf_destroy(db);
        return false;
    }
    uint16_t *px = (uint16_t *)heap_caps_malloc((size_t)tw * th * 2, MALLOC_CAP_SPIRAM);
    if (!px) { lv_draw_buf_destroy(db); return false; }
    const uint8_t *s = db->data; /* packed RGB888, no row padding */
    for (uint32_t i = 0; i < (uint32_t)tw * th; i++, s += 3)
        px[i] = (uint16_t)(((s[0] & 0xF8) << 8) | ((s[1] & 0xFC) << 3) | (s[2] >> 3));
    lv_draw_buf_destroy(db);

    s_wp_px = px;
    memset(&s_wp_dsc, 0, sizeof(s_wp_dsc));
    s_wp_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_wp_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_wp_dsc.header.w = tw;
    s_wp_dsc.header.h = th;
    s_wp_dsc.header.stride = tw * 2;
    s_wp_dsc.data = (const uint8_t *)px;
    s_wp_dsc.data_size = (uint32_t)tw * th * 2;
    strlcpy(s_wp_loaded, path, sizeof(s_wp_loaded));
    return true;
}

static uint32_t wp_rnd(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s; }

static lv_obj_t *wp_label(lv_obj_t *wp, int x, int y, const char *txt, lv_color_t col, lv_opa_t opa)
{
    lv_obj_t *l = lv_label_create(wp);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(l, col, 0);
    lv_obj_set_style_text_opa(l, opa, 0);
    lv_label_set_text(l, txt);
    lv_obj_set_pos(l, x, y);
    return l;
}

/* A faint backdrop drawn behind the (slightly translucent) tiles. Built from a
   handful of LVGL labels / thin rectangles so it costs no image memory. */
static void build_wallpaper(lv_obj_t *scr)
{
    /* an image wallpaper, if one is set and decodes, wins over the procedural styles */
    if (g_settings.wallpaper_img[0] && wp_load_image(g_settings.wallpaper_img)) {
        lv_obj_t *im = lv_image_create(scr);
        lv_image_set_src(im, &s_wp_dsc);
        lv_obj_set_pos(im, 0, 0);
        lv_obj_remove_flag(im, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_move_background(im);
        return;
    }

    int style = g_settings.wallpaper;
    if (style <= 0 || style >= UI_WALLPAPER_COUNT) return;

    lv_obj_t *wp = lv_obj_create(scr);
    lv_obj_remove_style_all(wp);
    lv_obj_set_pos(wp, 0, UI_HEADER_H);
    lv_obj_set_size(wp, 320, UI_CONTENT_H);
    lv_obj_remove_flag(wp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(wp, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_clip_corner(wp, true, 0);

    uint32_t s = 0xC0FFEEu ^ (uint32_t)style;

    if (style == 1) { /* Code */
        static const char *CODE[] = {
            "for (int i = 0; i < n; i++) {", "wifi_scan_start(&cfg);", "if (rssi > -70) connect();",
            "esp_now_send(peer, buf, len);", "pkt_dissect(&p, layers);", "return ESP_OK;",
            "xTaskCreate(worker, 4096);", "heap_caps_malloc(sz, CAP);", "} else { retry(); }",
            "const char *ssid = ap.ssid;", "lv_obj_t *scr = active();", "memcpy(dst, src, n);",
            "0x3C6759  A320  DLH03C", "vTaskDelay(pdMS_TO_TICKS(20));", "flights_poll(now_us);",
            "#define TILE_H 46", "while (sniffer_running()) {", "sgp4(tle, t, &pos);",
        };
        const int NC = (int)(sizeof(CODE) / sizeof(CODE[0]));
        lv_color_t cols[] = {UI_COL_TEXT_DIM, UI_COL_ACCENT, UI_COL_GOOD};
        for (int y = 2, k = 0; y < UI_CONTENT_H - 10; y += 14, k++) {
            const char *line = CODE[wp_rnd(&s) % NC];
            int x = 4 + (int)(wp_rnd(&s) % 4) * 12;
            wp_label(wp, x, y, line, cols[k % 3], LV_OPA_30);
        }
    } else if (style == 2) { /* Matrix */
        static const char GL[] = "0123456789ABCDEF<>/=+*";
        for (int x = 2; x < 316; x += 15) {
            char buf[40];
            int len = 5 + (int)(wp_rnd(&s) % 10);
            int p = 0;
            for (int j = 0; j < len && p < (int)sizeof(buf) - 2; j++) {
                buf[p++] = GL[wp_rnd(&s) % (sizeof(GL) - 1)];
                if (j < len - 1) buf[p++] = '\n';
            }
            buf[p] = 0;
            int y = (int)(wp_rnd(&s) % 50);
            wp_label(wp, x, y, buf, UI_COL_GOOD, LV_OPA_30);
        }
    } else if (style == 3) { /* Hex dump */
        uint32_t addr = 0x3FFB0000u;
        for (int y = 2; y < UI_CONTENT_H - 10; y += 14) {
            char buf[56];
            int p = snprintf(buf, sizeof(buf), "%06lX  ", (unsigned long)(addr & 0xFFFFFF));
            for (int b = 0; b < 11; b++) p += snprintf(buf + p, sizeof(buf) - p, "%02lX ", (unsigned long)(wp_rnd(&s) & 0xFF));
            wp_label(wp, 4, y, buf, UI_COL_TEXT_DIM, LV_OPA_30);
            addr += 0x10;
        }
    } else if (style == 4) { /* Circuit */
        for (int x = 0; x <= 320; x += 40) {
            lv_obj_t *v = lv_obj_create(wp);
            lv_obj_remove_style_all(v);
            lv_obj_set_pos(v, x, 0);
            lv_obj_set_size(v, 1, UI_CONTENT_H);
            lv_obj_set_style_bg_color(v, UI_COL_BORDER, 0);
            lv_obj_set_style_bg_opa(v, LV_OPA_40, 0);
        }
        for (int y = 0; y <= UI_CONTENT_H; y += 36) {
            lv_obj_t *h = lv_obj_create(wp);
            lv_obj_remove_style_all(h);
            lv_obj_set_pos(h, 0, y);
            lv_obj_set_size(h, 320, 1);
            lv_obj_set_style_bg_color(h, UI_COL_BORDER, 0);
            lv_obj_set_style_bg_opa(h, LV_OPA_40, 0);
        }
        for (int i = 0; i < 10; i++) { /* solder nodes on the grid intersections */
            lv_obj_t *node = lv_obj_create(wp);
            lv_obj_remove_style_all(node);
            lv_obj_set_size(node, 5, 5);
            lv_obj_set_pos(node, (int)(wp_rnd(&s) % 8) * 40 - 2, (int)(wp_rnd(&s) % 6) * 36 - 2);
            lv_obj_set_style_radius(node, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(node, UI_COL_ACCENT, 0);
            lv_obj_set_style_bg_opa(node, LV_OPA_50, 0);
        }
    }

    lv_obj_move_background(wp); /* sit behind the header and the tile grid */
}

lv_obj_t *ui_menu_create(void)
{
    lv_obj_t *content = ui_screen_create("WiFi Toolkit", false);
    /* vertical scrolling grid of tiles */
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(content, GAP, 0);
    lv_obj_set_style_pad_column(content, GAP, 0);

    s_collapse_all_btn = nullptr;
    for (int i = 0; i < MAX_CATS; i++) s_cat_arrow[i] = nullptr;
    for (int i = 0; i < TILE_COUNT; i++) {
        s_values[i] = nullptr;
        s_tile_bodies[i] = nullptr;
        s_stop_btn[i] = nullptr;
    }

    /* a collapse/expand-all button in the top-right of the header */
    lv_obj_t *scr = lv_obj_get_screen(content);
    lv_obj_t *hdr = lv_obj_get_child(scr, 0);
    if (hdr) {
        lv_obj_t *cbtn = lv_button_create(hdr);
        lv_obj_remove_style_all(cbtn);
        lv_obj_set_size(cbtn, 26, 18);
        lv_obj_set_style_bg_color(cbtn, ui_col_neutral(1), 0);
        lv_obj_set_style_bg_color(cbtn, ui_col_neutral(2), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(cbtn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(cbtn, UI_RADIUS_S, 0);
        lv_obj_set_ext_click_area(cbtn, 6);
        lv_obj_add_event_cb(cbtn, on_collapse_all, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *ci = ui_label(cbtn, &lv_font_montserrat_12, UI_COL_ACCENT, LV_SYMBOL_UP);
        lv_obj_center(ci);
        s_collapse_all_btn = cbtn;
    }

    const int tile_w = (320 - 2 * 6 - (COLS - 1) * GAP) / COLS;
    int cat_idx = -1;

    for (int i = 0; i < TILE_COUNT; i++) {
        if (TILES[i].cat) {
            cat_idx++;
            /* full-width category header: tap to collapse/expand */
            lv_obj_t *hdr = lv_button_create(content);
            lv_obj_remove_style_all(hdr);
            lv_obj_set_width(hdr, LV_PCT(100));
            lv_obj_set_height(hdr, 22);
            /* gap before a new category sits OUTSIDE the box (margin, not padding),
               so the press highlight hugs the text instead of leaving the label
               glued to the bottom edge with a bare top gap */
            lv_obj_set_style_margin_top(hdr, i ? 8 : 0, 0);
            lv_obj_set_style_radius(hdr, UI_RADIUS_S, 0);
            lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
            /* press feedback so it reads as a tappable heading (fold / unfold) */
            lv_obj_set_style_bg_color(hdr, ui_col_neutral(1), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, LV_STATE_PRESSED);
            lv_obj_set_ext_click_area(hdr, 3);
            lv_obj_add_event_cb(hdr, on_cat_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)cat_idx);

            lv_obj_t *arrow = ui_label(hdr, &lv_font_montserrat_10, UI_COL_ACCENT, LV_SYMBOL_DOWN);
            lv_obj_align(arrow, LV_ALIGN_LEFT_MID, 0, 0);
            s_cat_arrow[cat_idx] = arrow;

            lv_obj_t *cap = ui_label(hdr, &lv_font_montserrat_12, UI_COL_ACCENT, TILES[i].cat);
            lv_obj_align(cap, LV_ALIGN_LEFT_MID, 14, 0);
        }
        lv_obj_t *tile = lv_button_create(content);
        lv_obj_remove_style_all(tile);
        lv_obj_set_size(tile, tile_w, TILE_H);
        lv_obj_set_style_bg_color(tile, UI_COL_CARD, 0);
        lv_obj_set_style_bg_color(tile, UI_COL_CARD_HI, LV_STATE_PRESSED);
        /* translucent when a wallpaper is on, so it shows through: a touch more for a
           photo wallpaper (which is worth seeing) than for the faint procedural ones */
        lv_obj_set_style_bg_opa(tile, g_settings.wallpaper_img[0] ? 212 : g_settings.wallpaper ? 236 : LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(tile, UI_COL_BORDER, 0);
        lv_obj_set_style_border_color(tile, UI_COL_ACCENT, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(tile, 1, 0);
        lv_obj_set_style_radius(tile, UI_RADIUS, 0);
        lv_obj_set_style_pad_hor(tile, 8, 0);
        if (TILES[i].disabled) {
            /* greyed out and not tappable: the feature is unavailable */
            lv_obj_set_style_opa(tile, LV_OPA_40, 0);
            lv_obj_remove_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        } else {
            lv_obj_add_event_cb(tile, on_tile_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)TILES[i].target);
        }
        s_tile_bodies[i] = tile;

        lv_obj_t *title = ui_label(tile, &lv_font_montserrat_12, UI_COL_TEXT, TILES[i].title);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 5);
        s_values[i] = ui_label(tile, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
        lv_label_set_long_mode(s_values[i], LV_LABEL_LONG_DOT);
        lv_obj_set_width(s_values[i], tile_w - 16);
        lv_obj_align(s_values[i], LV_ALIGN_BOTTOM_LEFT, 0, -5);

        if (tile_has_stop(TILES[i].target) && !TILES[i].disabled) {
            /* kill switch for a running service, straight from the dashboard */
            lv_obj_t *b = lv_button_create(tile);
            lv_obj_remove_style_all(b);
            lv_obj_set_size(b, 24, 24);
            lv_obj_align(b, LV_ALIGN_RIGHT_MID, 2, 0);
            lv_obj_set_style_bg_color(b, UI_COL_BAD, 0);
            lv_obj_set_style_bg_opa(b, LV_OPA_20, 0);
            lv_obj_set_style_bg_opa(b, LV_OPA_60, LV_STATE_PRESSED);
            lv_obj_set_style_radius(b, UI_RADIUS_S, 0);
            lv_obj_set_ext_click_area(b, 8);
            lv_obj_t *bi = ui_label(b, &lv_font_montserrat_12, UI_COL_BAD, LV_SYMBOL_STOP);
            lv_obj_center(bi);
            lv_obj_add_event_cb(b, on_tile_stop, LV_EVENT_CLICKED, (void *)(intptr_t)TILES[i].target);
            lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_width(s_values[i], tile_w - 16 - 24);
            s_stop_btn[i] = b;
        }
    }
    s_cat_count = cat_idx + 1;

    /* apply the stored collapse state so the dashboard opens the way it was left */
    for (int c = 0; c < s_cat_count; c++) {
        bool collapsed = (g_settings.menu_cat_collapsed >> c) & 1u;
        apply_collapse(c, collapsed);
    }
    refresh_collapse_all_icon();

    lv_timer_t *t = ui_screen_timer(content, update, 1000, nullptr);
    update(t);

    lv_obj_add_event_cb(content, on_menu_delete, LV_EVENT_DELETE, content);
    lv_obj_update_layout(content);
    lv_obj_scroll_to_y(content, s_scroll_y, LV_ANIM_OFF);
    build_wallpaper(lv_obj_get_screen(content)); /* after the tiles: moved to the back so it stays behind them */
    return lv_obj_get_screen(content);
}
