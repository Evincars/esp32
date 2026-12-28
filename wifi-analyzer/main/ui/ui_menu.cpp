#include <cstdarg>
#include <cstdint>
#include <ctime>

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
static lv_obj_t *s_fl_stop; /* stop button on the Flight radar tile, shown while it runs */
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

static void on_fl_stop(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    ui_flights_kill();
    lv_obj_add_flag(s_fl_stop, LV_OBJ_FLAG_HIDDEN);
    ui_toast("Flight radar stopped", UI_COL_GOOD);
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
            if (s_fl_stop) {
                if (st.running) lv_obj_remove_flag(s_fl_stop, LV_OBJ_FLAG_HIDDEN);
                else lv_obj_add_flag(s_fl_stop, LV_OBJ_FLAG_HIDDEN);
            }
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
    }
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
    s_fl_stop = nullptr;
    for (int i = 0; i < MAX_CATS; i++) s_cat_arrow[i] = nullptr;
    for (int i = 0; i < TILE_COUNT; i++) {
        s_values[i] = nullptr;
        s_tile_bodies[i] = nullptr;
    }

    /* a collapse/expand-all button in the top-right of the header */
    lv_obj_t *scr = lv_obj_get_screen(content);
    lv_obj_t *hdr = lv_obj_get_child(scr, 0);
    if (hdr) {
        lv_obj_t *cbtn = lv_button_create(hdr);
        lv_obj_remove_style_all(cbtn);
        lv_obj_set_size(cbtn, 30, UI_HEADER_H - 8);
        lv_obj_set_style_bg_color(cbtn, UI_COL_CARD, 0);
        lv_obj_set_style_bg_color(cbtn, UI_COL_CARD_HI, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(cbtn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(cbtn, UI_COL_BORDER, 0);
        lv_obj_set_style_border_width(cbtn, 1, 0);
        lv_obj_set_style_radius(cbtn, UI_RADIUS, 0);
        lv_obj_add_event_cb(cbtn, on_collapse_all, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *ci = ui_label(cbtn, &lv_font_montserrat_14, UI_COL_ACCENT, LV_SYMBOL_UP);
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
            lv_obj_set_height(hdr, 20);
            lv_obj_set_style_pad_top(hdr, i ? 6 : 0, 0);
            lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
            lv_obj_add_event_cb(hdr, on_cat_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)cat_idx);

            lv_obj_t *arrow = ui_label(hdr, &lv_font_montserrat_10, UI_COL_ACCENT, LV_SYMBOL_DOWN);
            lv_obj_align(arrow, LV_ALIGN_LEFT_MID, 0, 2);
            s_cat_arrow[cat_idx] = arrow;

            lv_obj_t *cap = ui_label(hdr, &lv_font_montserrat_12, UI_COL_ACCENT, TILES[i].cat);
            lv_obj_align(cap, LV_ALIGN_LEFT_MID, 14, 2);
        }
        lv_obj_t *tile = lv_button_create(content);
        lv_obj_remove_style_all(tile);
        lv_obj_set_size(tile, tile_w, TILE_H);
        lv_obj_set_style_bg_color(tile, UI_COL_CARD, 0);
        lv_obj_set_style_bg_color(tile, UI_COL_CARD_HI, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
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

        if (TILES[i].target == UI_SCR_FLIGHTS && !TILES[i].disabled) {
            /* kill switch, in case the radar ever bogs the board down */
            lv_obj_t *b = lv_button_create(tile);
            lv_obj_remove_style_all(b);
            lv_obj_set_size(b, 30, 30);
            lv_obj_align(b, LV_ALIGN_RIGHT_MID, 4, 0);
            lv_obj_set_style_bg_color(b, UI_COL_BAD, 0);
            lv_obj_set_style_bg_opa(b, LV_OPA_20, 0);
            lv_obj_set_style_bg_opa(b, LV_OPA_60, LV_STATE_PRESSED);
            lv_obj_set_style_border_color(b, UI_COL_BAD, 0);
            lv_obj_set_style_border_width(b, 1, 0);
            lv_obj_set_style_radius(b, UI_RADIUS, 0);
            lv_obj_set_ext_click_area(b, 6);
            lv_obj_t *bi = ui_label(b, &lv_font_montserrat_12, UI_COL_BAD, LV_SYMBOL_STOP);
            lv_obj_center(bi);
            lv_obj_add_event_cb(b, on_fl_stop, LV_EVENT_CLICKED, nullptr);
            lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_width(s_values[i], tile_w - 16 - 30);
            s_fl_stop = b;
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
    return lv_obj_get_screen(content);
}
