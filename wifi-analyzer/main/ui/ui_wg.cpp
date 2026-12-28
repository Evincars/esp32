/* WireGuard VPN screen: status, the server's clients (QR code per client),
   settings, and importing a client config from the SD card. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <ctime>

#include <dirent.h>
#include <strings.h>

#include "esp_heap_caps.h"
#include "libs/qrcode/qrcodegen.h"
#include "sdcard.h"
#include "ui.h"
#include "wg_vpn.h"

#define ROWS_MAX WG_MAX_PEERS
#define SD_FILES_MAX 12

static struct {
    lv_obj_t *content;
    lv_obj_t *v_state, *v_mode, *v_public, *v_router, *v_ddns, *v_traffic, *v_key;
    lv_obj_t *btn, *btn_lbl;
    lv_obj_t *list;
    struct {
        int slot;
        lv_obj_t *row, *right, *sub;
    } rows[ROWS_MAX];
    int nrows;
    uint32_t list_sig;
    uint8_t mode;
} S EXT_RAM_BSS_ATTR;

static int s_show_qr = -1;          /* open this client's QR once the screen is rebuilt */
static bool s_reopen_settings;      /* back from the keyboard: reopen the settings sheet */
static int s_pending_slot = -1;     /* for the confirm dialogs */
static char s_sd_files[SD_FILES_MAX][96] EXT_RAM_BSS_ATTR;

static void on_settings(lv_event_t *);
static void open_qr(int slot);

/* ---------------- formatting ---------------- */

static void fmt_bytes(char *buf, size_t n, uint64_t b)
{
    if (b < 1024) snprintf(buf, n, "%llu B", (unsigned long long)b);
    else if (b < 1024 * 1024) snprintf(buf, n, "%.1f KB", b / 1024.0);
    else if (b < 1024ULL * 1024 * 1024) snprintf(buf, n, "%.2f MB", b / (1024.0 * 1024));
    else snprintf(buf, n, "%.2f GB", b / (1024.0 * 1024 * 1024));
}

static void fmt_ago(char *buf, size_t n, int32_t s)
{
    if (s < 0) snprintf(buf, n, "never");
    else if (s < 90) snprintf(buf, n, "%ld s ago", (long)s);
    else if (s < 5400) snprintf(buf, n, "%ld min ago", (long)(s / 60));
    else if (s < 2 * 86400) snprintf(buf, n, "%ld h ago", (long)(s / 3600));
    else snprintf(buf, n, "%ld days ago", (long)(s / 86400));
}

static void ip_s(char *b, size_t n, uint32_t ip)
{
    wg_ip_str(ip, b, n);
}

/* ---------------- QR code (full screen, white, tap to close) ---------------- */

static void on_qr_delete(lv_event_t *e)
{
    void *mem = lv_event_get_user_data(e); /* descriptor, pixels right behind it */
    lv_image_cache_drop(mem);
    free(mem);
}

static void on_qr_close(lv_event_t *e)
{
    lv_obj_delete_async((lv_obj_t *)lv_event_get_current_target(e));
}

static void show_qr_text(const char *title, const char *text, const char *hint)
{
    uint8_t *qr = (uint8_t *)heap_caps_malloc(qrcodegen_BUFFER_LEN_MAX, MALLOC_CAP_SPIRAM);
    if (!qr) {
        ui_toast("Out of memory", UI_COL_BAD);
        return;
    }
    int n = wg_qr(text, qr);
    if (!n) {
        free(qr);
        ui_toast("Too long for a QR code", UI_COL_BAD);
        return;
    }
    /* quiet zone of 3 modules; as big as the 240 px height allows */
    int q = n + 6;
    int scale = (240 - 24) / q;
    if (scale < 1) scale = 1;
    int px = q * scale;
    size_t bytes = sizeof(lv_image_dsc_t) + (size_t)px * px * 2;
    uint8_t *mem = (uint8_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (!mem) {
        free(qr);
        ui_toast("Out of memory", UI_COL_BAD);
        return;
    }
    lv_image_dsc_t *dsc = (lv_image_dsc_t *)mem;
    uint16_t *pix = (uint16_t *)(mem + sizeof(lv_image_dsc_t));
    for (int y = 0; y < px; y++) {
        int my = y / scale - 3;
        for (int x = 0; x < px; x++) {
            int mx = x / scale - 3;
            bool dark = mx >= 0 && my >= 0 && mx < n && my < n && wg_qr_module(qr, mx, my);
            pix[y * px + x] = dark ? 0x0000 : 0xffff;
        }
    }
    free(qr);
    memset(dsc, 0, sizeof(*dsc));
    dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc->header.cf = LV_COLOR_FORMAT_RGB565;
    dsc->header.w = px;
    dsc->header.h = px;
    dsc->header.stride = px * 2;
    dsc->data_size = (uint32_t)px * px * 2;
    dsc->data = (const uint8_t *)pix;

    lv_obj_t *ov = lv_obj_create(lv_obj_get_screen(S.content));
    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ov, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, 0);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(ov, on_qr_close, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(ov, on_qr_delete, LV_EVENT_DELETE, mem);
    lv_obj_t *img = lv_image_create(ov);
    lv_image_set_src(img, dsc);
    lv_obj_align(img, LV_ALIGN_RIGHT_MID, -((240 - px) / 2 + 4), 0);
    /* caption in the free strip on the left */
    int side = 320 - px - 12;
    lv_obj_t *t = ui_label(ov, &lv_font_montserrat_14, lv_color_black(), title);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(t, side);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 6, 10);
    lv_obj_t *h = ui_label(ov, &lv_font_montserrat_10, lv_color_hex(0x404040), hint);
    lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(h, side);
    lv_obj_align(h, LV_ALIGN_BOTTOM_LEFT, 6, -10);
}

static void open_qr(int slot)
{
    char *conf = (char *)malloc(1024);
    if (!conf) return;
    if (!wg_peer_conf(slot, conf, 1024)) {
        free(conf);
        ui_toast("No key stored for this client", UI_COL_BAD);
        return;
    }
    wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
    char title[48] = "Client";
    if (c) {
        wg_cfg_get(c);
        snprintf(title, sizeof(title), "%s", c->peers[slot].name);
        free(c);
    }
    show_qr_text(title, conf,
                 "WireGuard app: + > Scan from QR code.\n\nTap to close.");
    free(conf);
}

/* ---------------- client rows ---------------- */

static void on_qr_btn(lv_event_t *e)
{
    int slot = (int)(intptr_t)lv_event_get_user_data(e);
    ui_sheet_close((lv_obj_t *)lv_event_get_target(e));
    open_qr(slot);
}

static void on_peer_enable(lv_event_t *e)
{
    int slot = (int)(intptr_t)lv_event_get_user_data(e);
    wg_peer_enable(slot, lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED));
}

static void on_rename_done(const char *text, void *)
{
    if (text && text[0] && s_pending_slot >= 0) wg_peer_rename(s_pending_slot, text);
    ui_go(UI_SCR_WG);
}

static void on_peer_rename(lv_event_t *e)
{
    s_pending_slot = (int)(intptr_t)lv_event_get_user_data(e);
    wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
    char name[24] = "";
    if (c) {
        wg_cfg_get(c);
        strlcpy(name, c->peers[s_pending_slot].name, sizeof(name));
        free(c);
    }
    ui_text_input("Client name", "e.g. Phone", name, false, on_rename_done, nullptr, UI_SCR_WG);
}

static void do_delete(void)
{
    if (s_pending_slot >= 0 && wg_peer_del(s_pending_slot)) ui_toast("Client removed", UI_COL_GOOD);
    ui_go(UI_SCR_WG);
}

static void on_peer_delete(lv_event_t *e)
{
    s_pending_slot = (int)(intptr_t)lv_event_get_user_data(e);
    ui_confirm("Remove client?", "Its key stops working at once. You can add it again later (new QR code).",
               "Remove", UI_COL_BAD, do_delete);
}

static void on_row(lv_event_t *e)
{
    int slot = (int)(intptr_t)lv_event_get_user_data(e);
    wg_peer_info_t pi[WG_MAX_PEERS];
    int n = wg_peers(pi, WG_MAX_PEERS);
    const wg_peer_info_t *p = nullptr;
    for (int i = 0; i < n; i++)
        if (pi[i].slot == slot) p = &pi[i];
    if (!p) return;
    lv_obj_t *body = ui_sheet(S.content, p->name);
    char b[96], ip[16], ago[24], rx[16], tx[16];
    lv_obj_t *card = ui_card(body);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    ip_s(ip, sizeof(ip), p->ip);
    lv_label_set_text(ui_kv_row(card, "Tunnel address"), ip);
    fmt_ago(ago, sizeof(ago), p->handshake_ago_s);
    lv_label_set_text(ui_kv_row(card, "Last handshake"), ago);
    if (p->ep_ip) {
        ip_s(ip, sizeof(ip), p->ep_ip);
        snprintf(b, sizeof(b), "%s:%u", ip, p->ep_port);
        lv_label_set_text(ui_kv_row(card, "Connects from"), b);
    }
    fmt_bytes(rx, sizeof(rx), p->rx);
    fmt_bytes(tx, sizeof(tx), p->tx);
    snprintf(b, sizeof(b), LV_SYMBOL_DOWN " %s   " LV_SYMBOL_UP " %s", rx, tx);
    lv_label_set_text(ui_kv_row(card, "Traffic"), b);

    lv_obj_t *qb = ui_button(body, LV_SYMBOL_IMAGE "  Show QR code", UI_COL_ACCENT);
    lv_obj_set_size(qb, LV_PCT(100), 34);
    lv_obj_add_event_cb(qb, on_qr_btn, LV_EVENT_CLICKED, (void *)(intptr_t)slot);
    if (!p->has_priv) lv_obj_add_state(qb, LV_STATE_DISABLED);

    lv_obj_t *er = ui_card(body);
    lv_obj_set_size(er, LV_PCT(100), 38);
    lv_obj_align(ui_label(er, &lv_font_montserrat_12, UI_COL_TEXT, "Allowed to connect"), LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *sw = lv_switch_create(er);
    lv_obj_set_size(sw, 40, 22);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
    if (p->enabled) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, on_peer_enable, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)slot);

    lv_obj_t *row = lv_obj_create(body);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 6, 0);
    lv_obj_t *rn = ui_button_outline(row, "Rename");
    lv_obj_set_height(rn, 30);
    lv_obj_set_flex_grow(rn, 1);
    lv_obj_add_event_cb(rn, on_peer_rename, LV_EVENT_CLICKED, (void *)(intptr_t)slot);
    lv_obj_t *dl = ui_button(row, "Remove", UI_COL_BAD);
    lv_obj_set_height(dl, 30);
    lv_obj_set_flex_grow(dl, 1);
    lv_obj_add_event_cb(dl, on_peer_delete, LV_EVENT_CLICKED, (void *)(intptr_t)slot);

    lv_obj_t *k = ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_text_fmt(k, "Public key %s", p->pub);
    lv_label_set_long_mode(k, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(k, LV_PCT(100));
}

static void on_add_done(const char *text, void *)
{
    if (text) {
        char err[64];
        int slot = wg_peer_add(text, err, sizeof(err));
        if (slot < 0) ui_toast(err, UI_COL_BAD);
        else s_show_qr = slot;
    }
    ui_go(UI_SCR_WG);
}

static void on_add(lv_event_t *)
{
    ui_text_input("New client name", "e.g. Phone, Laptop", "", false, on_add_done, nullptr, UI_SCR_WG);
}

static void rebuild_list(const wg_peer_info_t *pi, int n)
{
    lv_obj_clean(S.list);
    S.nrows = 0;
    if (S.mode == WG_MODE_CLIENT) {
        wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
        if (!c) return;
        wg_cfg_get(c);
        if (!c->cl_valid) {
            lv_obj_t *l = ui_label(S.list, &lv_font_montserrat_12, UI_COL_TEXT_DIM,
                                   "No config yet. Import a wg-quick .conf from the SD card (Settings) or paste "
                                   "it on the web page (VPN tab).");
            lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(l, LV_PCT(100));
        } else {
            char b[160], net[16];
            int k = snprintf(b, sizeof(b), "Through the tunnel: ");
            for (int i = 0; i < c->cl.nroutes && k < (int)sizeof(b); i++) {
                wg_ip_str(c->cl.net[i], net, sizeof(net));
                k += snprintf(b + k, sizeof(b) - k, "%s%s/%u", i ? ", " : "", net, c->cl.pfx[i]);
            }
            lv_obj_t *l = ui_label(S.list, &lv_font_montserrat_12, UI_COL_TEXT, b);
            lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(l, LV_PCT(100));
            ui_label(S.list, &lv_font_montserrat_10, c->cl_share_lan ? UI_COL_GOOD : UI_COL_TEXT_DIM,
                     c->cl_share_lan ? "This LAN is shared with the other side"
                                     : "This LAN is not shared (Settings)");
        }
        free(c);
        return;
    }
    for (int i = 0; i < n && S.nrows < ROWS_MAX; i++) {
        lv_obj_t *row = lv_button_create(S.list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 34);
        lv_obj_set_style_bg_color(row, UI_COL_CARD_HI, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_radius(row, UI_RADIUS, 0);
        lv_obj_set_style_pad_hor(row, 4, 0);
        lv_obj_add_event_cb(row, on_row, LV_EVENT_CLICKED, (void *)(intptr_t)pi[i].slot);
        lv_obj_t *l = ui_label(row, &lv_font_montserrat_12, pi[i].enabled ? UI_COL_TEXT : UI_COL_TEXT_DIM, pi[i].name);
        lv_obj_align(l, LV_ALIGN_TOP_LEFT, 0, 2);
        lv_obj_t *r = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "");
        lv_obj_align(r, LV_ALIGN_TOP_RIGHT, 0, 2);
        lv_obj_t *s = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
        lv_obj_align(s, LV_ALIGN_BOTTOM_LEFT, 0, -2);
        S.rows[S.nrows].slot = pi[i].slot;
        S.rows[S.nrows].row = row;
        S.rows[S.nrows].right = r;
        S.rows[S.nrows].sub = s;
        S.nrows++;
    }
    if (!n) ui_label(S.list, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "No clients yet - add your phone below");
}

/* ---------------- update ---------------- */

static void update(lv_timer_t *)
{
    wg_status_t st;
    wg_status(&st);
    wg_peer_info_t pi[WG_MAX_PEERS];
    int n = wg_peers(pi, WG_MAX_PEERS);

    if (st.mode != S.mode) {
        ui_go(UI_SCR_WG); /* layout differs per mode */
        return;
    }
    bool server = st.mode == WG_MODE_SERVER;
    lv_label_set_text(S.v_state, st.running ? st.msg : st.msg[0] && st.msg_bad ? st.msg : "Stopped");
    lv_obj_set_style_text_color(S.v_state,
                                !st.running ? (st.msg_bad ? UI_COL_BAD : UI_COL_TEXT_DIM)
                                : st.msg_bad ? UI_COL_BAD
                                : (server ? st.peers_up : st.cl_handshake) ? UI_COL_GOOD
                                                                           : UI_COL_ACCENT,
                                0);
    lv_label_set_text(S.btn_lbl, st.stopping ? "Stopping..." : st.running ? "Stop VPN" : "Start VPN");
    lv_obj_set_style_bg_color(S.btn, st.running ? UI_COL_BAD : UI_COL_ACCENT, 0);

    char b[112], ip[16], rx[16], tx[16];
    if (server) {
        wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
        if (c) {
            wg_cfg_get(c);
            snprintf(b, sizeof(b), "%u.%u.%u.1/24  " LV_SYMBOL_RIGHT "  UDP %u", c->subnet[0], c->subnet[1], c->subnet[2],
                     c->port);
            lv_label_set_text(S.v_mode, b);
            if (c->duck_domain[0]) {
                lv_label_set_text(S.v_ddns, st.ddns > 0 ? "updated" : st.ddns < 0 ? "update failed (token?)" : "-");
                lv_obj_set_style_text_color(S.v_ddns, st.ddns < 0 ? UI_COL_BAD : UI_COL_TEXT, 0);
            } else {
                lv_label_set_text(S.v_ddns, "not set");
            }
            free(c);
        }
        lv_label_set_text(S.v_public, st.endpoint);
        lv_obj_set_style_text_color(S.v_public, st.endpoint_guess ? UI_COL_BAD : UI_COL_TEXT, 0);
        if (st.cgnat) {
            lv_label_set_text(S.v_router, "CGNAT - no way in from outside");
            lv_obj_set_style_text_color(S.v_router, UI_COL_BAD, 0);
        } else {
            lv_label_set_text(S.v_router, st.upnp_msg[0] ? st.upnp_msg : st.running ? "-" : "UPnP when started");
            lv_obj_set_style_text_color(S.v_router, st.upnp == WG_UPNP_MAPPED ? UI_COL_GOOD
                                                    : st.upnp >= WG_UPNP_NO_ROUTER ? UI_COL_BAD
                                                                                   : UI_COL_TEXT,
                                        0);
        }
    } else {
        ip_s(ip, sizeof(ip), st.tun_ip);
        if (st.tun_ip) snprintf(b, sizeof(b), "%s/%u", ip, st.tun_prefix);
        else snprintf(b, sizeof(b), "-");
        lv_label_set_text(S.v_mode, b);
        lv_label_set_text(S.v_public, st.endpoint[0] ? st.endpoint : "no config");
        char ago[24];
        fmt_ago(ago, sizeof(ago), n ? pi[0].handshake_ago_s : -1);
        lv_label_set_text(S.v_router, ago);
        lv_obj_set_style_text_color(S.v_router, st.cl_handshake ? UI_COL_GOOD : UI_COL_TEXT, 0);
        lv_label_set_text(S.v_key, st.pub[0] ? st.pub : "-");
    }
    fmt_bytes(rx, sizeof(rx), st.rx);
    fmt_bytes(tx, sizeof(tx), st.tx);
    snprintf(b, sizeof(b), LV_SYMBOL_DOWN " %s   " LV_SYMBOL_UP " %s", rx, tx);
    lv_label_set_text(S.v_traffic, b);

    /* rebuild the rows when the set of clients changed, else update them in place */
    uint32_t sig = (uint32_t)n * 2654435761u;
    for (int i = 0; i < n; i++) sig = sig * 31 + pi[i].slot * 7 + pi[i].enabled + (uint8_t)pi[i].name[0];
    if (sig != S.list_sig) {
        S.list_sig = sig;
        rebuild_list(pi, n);
    }
    for (int r = 0; r < S.nrows; r++) {
        const wg_peer_info_t *p = nullptr;
        for (int i = 0; i < n; i++)
            if (pi[i].slot == S.rows[r].slot) p = &pi[i];
        if (!p) continue;
        char ago[24];
        ip_s(ip, sizeof(ip), p->ip);
        if (!p->enabled) snprintf(b, sizeof(b), "disabled");
        else if (p->up) snprintf(b, sizeof(b), LV_SYMBOL_OK " connected");
        else {
            fmt_ago(ago, sizeof(ago), p->handshake_ago_s);
            snprintf(b, sizeof(b), "%s", p->handshake_ago_s < 0 ? "never seen" : ago);
        }
        lv_label_set_text(S.rows[r].right, b);
        lv_obj_set_style_text_color(S.rows[r].right, p->up ? UI_COL_GOOD : UI_COL_TEXT_DIM, 0);
        fmt_bytes(rx, sizeof(rx), p->rx);
        fmt_bytes(tx, sizeof(tx), p->tx);
        snprintf(b, sizeof(b), "%s   " LV_SYMBOL_DOWN " %s  " LV_SYMBOL_UP " %s", ip, rx, tx);
        lv_label_set_text(S.rows[r].sub, b);
    }
}

static void on_toggle(lv_event_t *)
{
    if (wg_running()) {
        wg_stop();
    } else {
        char err[64];
        if (!wg_start(err, sizeof(err))) ui_toast(err, UI_COL_BAD);
    }
    update(nullptr);
}

/* ---------------- settings ---------------- */

static lv_obj_t *set_row(lv_obj_t *body, const char *title)
{
    lv_obj_t *row = ui_card(body);
    lv_obj_set_size(row, LV_PCT(100), 38);
    lv_obj_t *t = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, title);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_width(t, 200);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 0, 0);
    return row;
}

static void add_switch(lv_obj_t *body, const char *title, bool on, lv_event_cb_t cb)
{
    lv_obj_t *r = set_row(body, title);
    lv_obj_t *w = lv_switch_create(r);
    lv_obj_set_size(w, 40, 22);
    lv_obj_align(w, LV_ALIGN_RIGHT_MID, 0, 0);
    if (on) lv_obj_add_state(w, LV_STATE_CHECKED);
    lv_obj_add_event_cb(w, cb, LV_EVENT_VALUE_CHANGED, nullptr);
}

static void add_edit(lv_obj_t *body, const char *title, lv_event_cb_t cb, const char *btn = "Edit")
{
    lv_obj_t *r = set_row(body, title);
    lv_obj_t *b = ui_button_outline(r, btn);
    lv_obj_set_size(b, 64, 28);
    lv_obj_align(b, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
}

static lv_obj_t *add_dropdown(lv_obj_t *body, const char *title, const char *opts, int sel, int w, lv_event_cb_t cb)
{
    lv_obj_t *r = set_row(body, title);
    lv_obj_t *dd = lv_dropdown_create(r);
    lv_dropdown_set_options(dd, opts);
    lv_dropdown_set_selected(dd, sel);
    lv_obj_set_size(dd, w, 28);
    lv_obj_set_style_pad_ver(dd, 5, 0);
    lv_obj_set_style_text_font(dd, &lv_font_montserrat_12, 0);
    lv_obj_align(dd, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(dd, cb, LV_EVENT_VALUE_CHANGED, nullptr);
    return dd;
}

static bool sw_on(lv_event_t *e)
{
    return lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED);
}

static void on_mode(lv_event_t *e)
{
    wg_set_mode((int)lv_dropdown_get_selected((lv_obj_t *)lv_event_get_target(e)));
    s_reopen_settings = true;
    ui_go(UI_SCR_WG);
}
static void on_autostart(lv_event_t *e) { wg_set_autostart(sw_on(e)); }
static void on_upnp(lv_event_t *e) { wg_set_upnp(sw_on(e)); }
static void on_lan(lv_event_t *e) { wg_set_lan_access(sw_on(e)); }
static void on_full(lv_event_t *e) { wg_set_full_tunnel(sw_on(e)); }
static void on_share(lv_event_t *e)
{
    wg_client_share_lan(sw_on(e));
    S.list_sig = 1; /* redraw the tunnel card */
}
static void on_dns(lv_event_t *e) { wg_set_dns((int)lv_dropdown_get_selected((lv_obj_t *)lv_event_get_target(e))); }

static void back_to_settings(void)
{
    s_reopen_settings = true;
    ui_go(UI_SCR_WG);
}

static void on_port_done(const char *text, void *)
{
    if (text && !wg_set_port(atoi(text))) ui_toast("Port 1-65535", UI_COL_BAD);
    back_to_settings();
}
static void on_port(lv_event_t *)
{
    wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
    char v[8] = "51820";
    if (c) {
        wg_cfg_get(c);
        snprintf(v, sizeof(v), "%u", c->port);
        free(c);
    }
    ui_text_input("UDP port", "51820", v, false, on_port_done, nullptr, UI_SCR_WG);
}

static void on_subnet_done(const char *text, void *)
{
    int a, b, c;
    if (text && (sscanf(text, "%d.%d.%d", &a, &b, &c) != 3 || !wg_set_subnet(a, b, c)))
        ui_toast("Use a private range, e.g. 10.6.0", UI_COL_BAD);
    back_to_settings();
}
static void on_subnet(lv_event_t *)
{
    ui_text_input("Tunnel subnet (first 3 numbers)", "10.6.0", "", false, on_subnet_done, nullptr, UI_SCR_WG);
}

static void on_host_done(const char *text, void *)
{
    if (text) wg_set_host(text);
    back_to_settings();
}
static void on_host(lv_event_t *)
{
    wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
    char v[64] = "";
    if (c) {
        wg_cfg_get(c);
        strlcpy(v, c->host, sizeof(v));
        free(c);
    }
    ui_text_input("Public name (empty = automatic)", "vpn.example.com", v, false, on_host_done, nullptr, UI_SCR_WG);
}

static char s_duck_domain[48];
static void on_duck_token_done(const char *text, void *)
{
    if (text) wg_set_duckdns(s_duck_domain, text[0] ? text : nullptr);
    back_to_settings();
}
static void on_duck_domain_done(const char *text, void *)
{
    if (!text) {
        back_to_settings();
        return;
    }
    strlcpy(s_duck_domain, text, sizeof(s_duck_domain));
    if (!text[0]) {
        wg_set_duckdns("", "");
        back_to_settings();
        return;
    }
    ui_text_input("DuckDNS token (empty = keep)", "from duckdns.org", "", true, on_duck_token_done, nullptr, UI_SCR_WG);
}
static void on_duck(lv_event_t *)
{
    wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
    char v[48] = "";
    if (c) {
        wg_cfg_get(c);
        strlcpy(v, c->duck_domain, sizeof(v));
        free(c);
    }
    ui_text_input("DuckDNS subdomain (empty = off)", "myhome", v, false, on_duck_domain_done, nullptr, UI_SCR_WG);
}

static void do_regen(void)
{
    wg_regen_key();
    ui_toast("New server key - hand out the QR codes again", UI_COL_GOOD);
    back_to_settings();
}
static void on_regen(lv_event_t *)
{
    ui_confirm("New server key?", "Every client config stops working until it is scanned again.", "New key", UI_COL_BAD,
               do_regen);
}

static void do_forget(void)
{
    wg_stop();
    wg_client_forget();
    back_to_settings();
}
static void on_forget(lv_event_t *)
{
    ui_confirm("Forget the client config?", "The keys and the server address are deleted from the board.", "Forget",
               UI_COL_BAD, do_forget);
}

/* client config from the SD card: *.conf in / or /wireguard */
static void on_sd_pick(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    char *text = (char *)heap_caps_calloc(1, 4097, MALLOC_CAP_SPIRAM);
    if (!text) return;
    size_t got = 0;
    if (sdcard_io_lock(2000)) {
        size_t bn;
        char *io = (char *)sdcard_io_buf(&bn);
        FILE *f = fopen(s_sd_files[i], "rb");
        if (f) {
            size_t r;
            while (got < 4096 && (r = fread(io, 1, std::min(bn, 4096 - got), f)) > 0) {
                memcpy(text + got, io, r);
                got += r;
            }
            fclose(f);
        }
        sdcard_io_unlock();
    }
    char err[96];
    if (!got) ui_toast("Could not read the file", UI_COL_BAD);
    else if (wg_client_import(text, err, sizeof(err))) ui_toast("Config imported - start the VPN", UI_COL_GOOD);
    else ui_toast(err, UI_COL_BAD);
    free(text);
    back_to_settings();
}

static void on_sd(lv_event_t *)
{
    sd_status_t sd;
    sdcard_status(&sd);
    if (!sd.mounted) {
        ui_toast("No SD card mounted (SD card tile)", UI_COL_BAD);
        return;
    }
    int n = 0;
    for (const char *dir : {SDCARD_MOUNT, SDCARD_MOUNT "/wireguard"}) {
        DIR *d = opendir(dir);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) && n < SD_FILES_MAX) {
            size_t l = strlen(de->d_name);
            if (l > 5 && !strcasecmp(de->d_name + l - 5, ".conf"))
                snprintf(s_sd_files[n++], sizeof(s_sd_files[0]), "%s/%s", dir, de->d_name);
        }
        closedir(d);
    }
    lv_obj_t *body = ui_sheet(S.content, "Import client config");
    if (!n) {
        lv_obj_t *l = ui_label(body, &lv_font_montserrat_12, UI_COL_TEXT_DIM,
                               "No .conf files in the card's root or /wireguard. Copy the config your server "
                               "made for this board there (or paste it on the web page).");
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, LV_PCT(100));
        return;
    }
    for (int i = 0; i < n; i++) {
        lv_obj_t *b = ui_button_outline(body, s_sd_files[i] + strlen(SDCARD_MOUNT) + 1);
        lv_obj_set_size(b, LV_PCT(100), 32);
        lv_obj_add_event_cb(b, on_sd_pick, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
}

static const char *HELP_SERVER =
    "The board waits for your phone or laptop and lets it into this network.\n\n"
    "1. Add a client and scan its QR code with the WireGuard app.\n"
    "2. The router must pass UDP port 51820 to the board: UPnP does it by itself when "
    "the router allows it, otherwise forward it by hand (and give the board a fixed IP).\n"
    "3. Your public IP may change: set a DuckDNS name (free) or your own.\n\n"
    "\"CGNAT\" means your provider shares one public address between customers: nothing "
    "can connect in. Then use client mode with a server (e.g. a cheap VPS).";

static const char *HELP_CLIENT =
    "The board connects out to a WireGuard server you already run (a VPS, your router) "
    "using a wg-quick config, and keeps the tunnel open.\n\n"
    "With \"Share this LAN\" on, the other side can reach this network through the board "
    "(add this LAN's range to the board's AllowedIPs on the server).\n\n"
    "Import the config from the SD card (*.conf) or paste it on the web page. Without a "
    "PrivateKey line the board makes one: add its public key on the server.";

static void on_settings(lv_event_t *)
{
    wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
    if (!c) return;
    wg_cfg_get(c);
    lv_obj_t *body = ui_sheet(S.content, "VPN settings");
    char b[96];
    add_dropdown(body, "Mode", "Server\nClient", c->mode, 100, on_mode);
    add_switch(body, "Start when the board boots", c->autostart, on_autostart);
    if (c->mode == WG_MODE_SERVER) {
        ui_caption(body, "SERVER");
        snprintf(b, sizeof(b), "UDP port: %u", c->port);
        add_edit(body, b, on_port);
        snprintf(b, sizeof(b), "Tunnel: %u.%u.%u.0/24", c->subnet[0], c->subnet[1], c->subnet[2]);
        add_edit(body, b, on_subnet);
        add_switch(body, "Open the port on the router (UPnP)", c->upnp, on_upnp);
        add_switch(body, "Clients reach this LAN", c->lan_access, on_lan);
        add_switch(body, "Clients send all traffic here", c->full_tunnel, on_full);
        add_dropdown(body, "DNS for clients", "Router\nNone\n1.1.1.1\n9.9.9.9", c->dns, 90, on_dns);
        ui_caption(body, "PUBLIC ADDRESS");
        snprintf(b, sizeof(b), "Name: %s", c->host[0] ? c->host : "automatic");
        add_edit(body, b, on_host);
        snprintf(b, sizeof(b), "DuckDNS: %s%s", c->duck_domain[0] ? c->duck_domain : "off",
                 c->duck_domain[0] && !c->duck_token[0] ? " (no token)" : "");
        add_edit(body, b, on_duck);
        ui_caption(body, "KEYS");
        add_edit(body, "New server key", on_regen, "New");
        lv_obj_t *l = ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                               "Changes to the clients' settings (DNS, all traffic, address) apply to QR codes "
                               "shown from now on.");
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, LV_PCT(100));
    } else {
        ui_caption(body, "CLIENT");
        add_edit(body, "Import config from SD card", on_sd, "Pick");
        add_switch(body, "Share this LAN through the tunnel", c->cl_share_lan, on_share);
        if (c->cl_valid) {
            char ip[16], net[16];
            wg_ip_str(c->cl.addr, ip, sizeof(ip));
            snprintf(b, sizeof(b), "%s:%u  as %s/%u", c->cl.endpoint, c->cl.port, ip, c->cl.prefix);
            lv_obj_t *l = ui_label(body, &lv_font_montserrat_12, UI_COL_TEXT, b);
            lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(l, LV_PCT(100));
            char routes[96] = "Routes: ";
            for (int i = 0; i < c->cl.nroutes; i++) {
                wg_ip_str(c->cl.net[i], net, sizeof(net));
                size_t k = strlen(routes);
                snprintf(routes + k, sizeof(routes) - k, "%s%s/%u", i ? ", " : "", net, c->cl.pfx[i]);
            }
            lv_obj_t *r = ui_label(body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, routes);
            lv_label_set_long_mode(r, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(r, LV_PCT(100));
            add_edit(body, "Forget this config", on_forget, "Forget");
        }
    }
    lv_obj_t *hb = ui_button_outline(body, LV_SYMBOL_LIST "  How it works");
    lv_obj_set_size(hb, LV_PCT(100), 30);
    lv_obj_add_event_cb(
        hb, [](lv_event_t *) { ui_info("WireGuard VPN", S.mode == WG_MODE_SERVER ? HELP_SERVER : HELP_CLIENT); },
        LV_EVENT_CLICKED, nullptr);
    free(c);
}

/* ---------------- screen ---------------- */

static lv_obj_t *section_card(lv_obj_t *parent, const char *cap)
{
    ui_caption(parent, cap);
    lv_obj_t *card = ui_card(parent);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 2, 0);
    return card;
}

lv_obj_t *ui_wg_create(void)
{
    memset(&S, 0, sizeof(S));
    S.list_sig = 1;
    wg_status_t st;
    wg_status(&st);
    S.mode = st.mode;
    bool server = S.mode == WG_MODE_SERVER;

    lv_obj_t *content = ui_screen_create("WireGuard VPN", true);
    S.content = content;
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 5, 0);

    lv_obj_t *status = section_card(content, server ? "SERVER" : "CLIENT");
    S.v_state = ui_kv_row(status, "State");
    lv_obj_set_width(S.v_state, LV_PCT(78));
    S.v_mode = ui_kv_row(status, server ? "Tunnel" : "Address");
    S.v_public = ui_kv_row(status, server ? "Public" : "Server");
    lv_obj_set_width(S.v_public, LV_PCT(76));
    S.v_router = ui_kv_row(status, server ? "Router" : "Handshake");
    lv_obj_set_width(S.v_router, LV_PCT(server ? 76 : 66));
    if (server) S.v_ddns = ui_kv_row(status, "DuckDNS");
    S.v_traffic = ui_kv_row(status, "Traffic");
    if (!server) {
        S.v_key = ui_label(status, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
        lv_label_set_long_mode(S.v_key, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(S.v_key, LV_PCT(100));
    }

    S.btn = ui_button(content, "", UI_COL_ACCENT);
    S.btn_lbl = lv_obj_get_child(S.btn, 0);
    lv_obj_set_size(S.btn, LV_PCT(100), 34);
    lv_obj_add_event_cb(S.btn, on_toggle, LV_EVENT_CLICKED, nullptr);

    ui_caption(content, server ? "CLIENTS" : "TUNNEL");
    S.list = ui_card(content);
    lv_obj_set_size(S.list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(S.list, 30, 0);
    lv_obj_set_flex_flow(S.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(S.list, 3, 0);

    lv_obj_t *row = lv_obj_create(content);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 6, 0);
    if (server) {
        lv_obj_t *ab = ui_button(row, LV_SYMBOL_PLUS "  Add client", UI_COL_CARD_HI);
        lv_obj_set_style_text_color(lv_obj_get_child(ab, 0), UI_COL_TEXT, 0);
        lv_obj_set_height(ab, 32);
        lv_obj_set_flex_grow(ab, 1);
        lv_obj_add_event_cb(ab, on_add, LV_EVENT_CLICKED, nullptr);
    }
    lv_obj_t *sb = ui_button(row, LV_SYMBOL_SETTINGS "  Settings", UI_COL_CARD_HI);
    lv_obj_set_style_text_color(lv_obj_get_child(sb, 0), UI_COL_TEXT, 0);
    lv_obj_set_height(sb, 32);
    lv_obj_set_flex_grow(sb, 1);
    lv_obj_add_event_cb(sb, on_settings, LV_EVENT_CLICKED, nullptr);

    lv_timer_t *t = ui_screen_timer(content, update, 1000, nullptr);
    update(t);
    if (s_reopen_settings) {
        s_reopen_settings = false;
        on_settings(nullptr);
    }
    if (s_show_qr >= 0) {
        int slot = s_show_qr;
        s_show_qr = -1;
        open_qr(slot);
    }
    return lv_obj_get_screen(content);
}
