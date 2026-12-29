#include <algorithm>
#include <cstdio>
#include <cstring>

#include "app_settings.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "netping.h"
#include "pkt_decode.h"
#include "resman.h"
#include "sdcard.h"
#include "sniffer.h"
#include "ui.h"
#include "wifi_mgr.h"

#define ROWS 40
#define ROW_H 28
#define TOOLBAR_H 24
#define LIST_Y 48
#define COL0_W 40 /* direction / signal + time column */

static sniff_mode_t s_mode = SNIFF_MODE_LAN; /* survives screen rebuilds */
static char s_ping_target[64];
static bool s_open_ping; /* show the ping panel when the sniffer screen is rebuilt */

static struct {
    lv_obj_t *mode_btn, *filter_dd, *ch_btn, *ping_btn, *run_btn, *stats, *list, *empty;
    lv_obj_t *rec_btn, *rec_info;
    lv_obj_t *rows[ROWS];
    uint32_t row_seq[ROWS];
    int nrows;
    uint32_t shown_last;
    uint32_t prev_total;
    int64_t prev_t;
    uint32_t rate;
} S;

/* frame copies and dissection output, too big for the LVGL stack; in PSRAM */
typedef struct {
    sniff_pkt_t row_pkt;
    sniff_pkt_t detail;
    pkt_layer_t layers[PKT_MAX_LAYERS];
    int nlayers;
    char dump[8400]; /* a full 1600-byte frame at 8 bytes per line */
    char payload[3072];
    char full[16384];  /* reassembled HTTP message, rendered */
    sniff_msg_t msg;
    netping_status_t ping;
} scratch_t;

static scratch_t *W;

static void scratch_init(void)
{
    if (!W) W = (scratch_t *)heap_caps_calloc_prefer(1, sizeof(scratch_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
}

static void open_ping_sheet(lv_obj_t *on);

/* ---------------- toolbar ---------------- */

static lv_obj_t *small_button(lv_obj_t *parent, const char *text, bool filled)
{
    lv_obj_t *b = filled ? ui_button(parent, text, UI_COL_ACCENT) : ui_button_outline(parent, text);
    lv_obj_set_height(b, TOOLBAR_H);
    lv_obj_set_style_pad_hor(b, 3, 0);
    lv_obj_set_style_pad_ver(b, 0, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(b, 0), &lv_font_montserrat_12, 0);
    return b;
}

static void set_btn_text(lv_obj_t *b, const char *text)
{
    lv_label_set_text(lv_obj_get_child(b, 0), text);
}

static void refresh_toolbar(void)
{
    bool running = sniffer_running();
    set_btn_text(S.mode_btn, s_mode == SNIFF_MODE_LAN ? "LAN" : "802.11");
    set_btn_text(S.run_btn, running ? LV_SYMBOL_STOP " Stop" : LV_SYMBOL_PLAY " Start");
    lv_obj_set_style_bg_color(S.run_btn, running ? UI_COL_BAD : UI_COL_ACCENT, 0);
    char ch[12];
    snprintf(ch, sizeof(ch), "ch%d", sniffer_channel());
    set_btn_text(S.ch_btn, ch);
    bool can_hop = s_mode == SNIFF_MODE_AIR && wifi_mgr_state() != WIFI_ST_CONNECTED;
    if (can_hop) lv_obj_remove_state(S.ch_btn, LV_STATE_DISABLED);
    else lv_obj_add_state(S.ch_btn, LV_STATE_DISABLED);
    /* the ping button lights up while a ping runs */
    bool pinging = netping_active();
    lv_obj_set_style_border_color(S.ping_btn, pinging ? UI_COL_GOOD : UI_COL_BORDER, 0);
    lv_obj_set_style_bg_color(S.ping_btn, UI_COL_GOOD, 0);
    lv_obj_set_style_bg_opa(S.ping_btn, pinging ? LV_OPA_20 : LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(S.ping_btn, 0), pinging ? UI_COL_GOOD : UI_COL_TEXT, 0);
}

/* ---- PCAP recording (keep every frame to a file, not just the RAM ring) ---- */

static bool start_capture(void); /* fwd */

static void refresh_rec(void)
{
    if (!S.rec_btn) return;
    pcap_state_t pc;
    sniffer_pcap_state(&pc);
    bool rec = pc.recording;
    set_btn_text(S.rec_btn, rec ? LV_SYMBOL_STOP " REC" : LV_SYMBOL_DOWNLOAD " Save");
    lv_obj_set_style_bg_color(S.rec_btn, rec ? UI_COL_BAD : ui_col_neutral(1), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(S.rec_btn, 0), rec ? UI_COL_ON_FILL : UI_COL_TEXT, 0);
    if (rec) {
        const char *tgt = strstr(pc.path, "/sdcard") ? "SD" : "flash";
        lv_label_set_text_fmt(S.rec_info, "%s %lldKB", tgt, (long long)(pc.bytes / 1024));
        lv_obj_remove_flag(S.rec_info, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(S.rec_info, LV_OBJ_FLAG_HIDDEN);
    }
}

static void rec_start(bool flash)
{
    g_settings.capture_target = flash ? CAPTURE_TO_FLASH : CAPTURE_TO_SD;
    app_settings_save();
    if (!flash) {
        sd_status_t sd;
        sdcard_status(&sd);
        if (!sd.mounted && sd.state != SD_ST_READY) sdcard_probe_async();
    }
    if (!sniffer_running()) start_capture(); /* best effort: give the recording frames to write */
    if (!sniffer_pcap_start()) {
        pcap_state_t pc;
        sniffer_pcap_state(&pc);
        ui_toast(pc.last_err[0] ? pc.last_err : "Could not start recording", UI_COL_BAD);
    } else {
        ui_toast(flash ? "Recording to internal flash" : "Recording to SD card", UI_COL_GOOD);
    }
    refresh_rec();
}

static void on_rec_flash(lv_event_t *e)
{
    lv_msgbox_close((lv_obj_t *)lv_event_get_user_data(e));
    rec_start(true);
}
static void on_rec_sd(lv_event_t *e)
{
    lv_msgbox_close((lv_obj_t *)lv_event_get_user_data(e));
    rec_start(false);
}

/* Explains the RAM ring vs. a file, then offers a destination. Shown both from the
   Save button and when the user taps a frame that has already left the buffer. */
static void record_dialog(void)
{
    pcap_state_t pc;
    sniffer_pcap_state(&pc);
    if (pc.recording) {
        static char body[320];
        snprintf(body, sizeof(body),
                 "Already saving every frame to:\n%s\n\nDownload it over FTP (Files screen / web Files tab) "
                 "and open it in Wireshark. Tap REC to stop.",
                 pc.path);
        ui_info("Saving to .pcap", body);
        return;
    }
    lv_obj_t *mb = ui_dialog("Save frames to a file", 290, LV_SIZE_CONTENT);
    ui_dialog_add_close(mb);
    lv_msgbox_add_text(mb,
                       "The live list only keeps the most recent frames in RAM, so older ones can't be opened. "
                       "Record to a Wireshark .pcap file to keep every frame - then download it over FTP and "
                       "open it on your computer.\n\nWhere should it be written?");
    lv_obj_t *bf = ui_dialog_button(mb, "Internal flash", UI_BTN_PRIMARY);
    lv_obj_add_event_cb(bf, on_rec_flash, LV_EVENT_CLICKED, mb);
    lv_obj_t *bs = ui_dialog_button(mb, "SD card", UI_BTN_PRIMARY);
    lv_obj_add_event_cb(bs, on_rec_sd, LV_EVENT_CLICKED, mb);
}

static void on_rec(lv_event_t *)
{
    pcap_state_t pc;
    sniffer_pcap_state(&pc);
    if (pc.recording) {
        sniffer_pcap_stop();
        ui_toast("Recording stopped", UI_COL_GOOD);
        refresh_rec();
    } else {
        record_dialog();
    }
}

static bool start_capture(void)
{
    if (s_mode == SNIFF_MODE_LAN && wifi_mgr_state() != WIFI_ST_CONNECTED) {
        ui_toast("LAN capture needs a Wi-Fi connection", UI_COL_ACCENT);
        return false;
    }
    /* Just try to start; only fall back to the free-memory dialog if it actually
       fails (the capture buffers are all in PSRAM, so the only internal-RAM need
       is the one-time 6 KB worker stack). */
    if (!sniffer_start(s_mode)) {
        ui_lowmem_dialog("packet capture", RES_SNIFFER);
        return false;
    }
    return true;
}

static void on_mode(lv_event_t *)
{
    s_mode = s_mode == SNIFF_MODE_LAN ? SNIFF_MODE_AIR : SNIFF_MODE_LAN;
    if (sniffer_running()) start_capture();
    refresh_toolbar();
}

static void on_run(lv_event_t *)
{
    if (sniffer_running()) sniffer_stop();
    else start_capture();
    refresh_toolbar();
}

static void on_channel(lv_event_t *)
{
    sniffer_set_channel(sniffer_channel() % 13 + 1);
    refresh_toolbar();
}

static void on_clear(lv_event_t *)
{
    sniffer_clear();
    S.shown_last = 0;
    S.prev_total = 0;
    for (int i = 0; i < S.nrows; i++) lv_obj_add_flag(S.rows[i], LV_OBJ_FLAG_HIDDEN);
}

static void on_filter(lv_event_t *e)
{
    /* it is a capture filter: start a fresh list so everything shown matches it */
    sniffer_set_filter((sniff_filter_t)lv_dropdown_get_selected(S.filter_dd));
    on_clear(e);
}

/* ---------------- ping ---------------- */

static void on_ping_target(const char *text, void *)
{
    const char *err = netping_start(text, 10);
    if (err) ui_toast(err, UI_COL_BAD);
    else strlcpy(s_ping_target, text, sizeof(s_ping_target));
    s_open_ping = err == nullptr;
    ui_go(UI_SCR_SNIFFER);
}

static void ask_ping_target(void)
{
    char init[64];
    strlcpy(init, s_ping_target, sizeof(init));
    if (!init[0]) { /* default to the gateway */
        wifi_conn_info_t w;
        if (wifi_mgr_conn_info(&w)) {
            esp_ip4_addr_t gw = {w.ip.gw.addr};
            snprintf(init, sizeof(init), IPSTR, IP2STR(&gw));
        }
    }
    ui_text_input("Ping", "IP address or host name", init, false, on_ping_target, nullptr, UI_SCR_SNIFFER);
}

static void on_ping(lv_event_t *e)
{
    if (wifi_mgr_state() != WIFI_ST_CONNECTED) {
        ui_toast("Ping needs a Wi-Fi connection", UI_COL_ACCENT);
        return;
    }
    if (netping_active()) open_ping_sheet((lv_obj_t *)lv_event_get_target(e));
    else ask_ping_target();
}

/* ---------------- packet list ---------------- */

static void on_row_clicked(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    ui_packet_open(S.row_seq[i]);
}

static lv_obj_t *make_row(int i)
{
    lv_obj_t *row = lv_button_create(S.list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), ROW_H);
    lv_obj_set_style_bg_color(row, UI_COL_CARD_HI, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(row, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_add_event_cb(row, on_row_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);

    /* child 0: direction + length (LAN) or signal (802.11) */
    lv_obj_t *dir = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(dir, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(dir, COL0_W);
    lv_obj_set_pos(dir, 0, 1);
    lv_obj_t *proto = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, ""); /* child 1 */
    lv_obj_set_pos(proto, COL0_W + 2, 0);
    lv_obj_t *addr = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT, ""); /* child 2 */
    lv_label_set_long_mode(addr, LV_LABEL_LONG_DOT);
    lv_obj_set_width(addr, 196);
    lv_obj_set_pos(addr, 108, 1);
    lv_obj_t *info = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, ""); /* child 3 */
    lv_label_set_long_mode(info, LV_LABEL_LONG_DOT);
    lv_obj_set_width(info, 262);
    lv_obj_set_pos(info, COL0_W + 2, 14);
    lv_obj_t *t = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, ""); /* child 4: time */
    lv_label_set_long_mode(t, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(t, COL0_W);
    lv_obj_set_pos(t, 0, 14);
    lv_obj_t *note = ui_label(row, &lv_font_montserrat_10, UI_COL_ACCENT, ""); /* child 5: API path */
    lv_label_set_long_mode(note, LV_LABEL_LONG_DOT);
    lv_obj_set_width(note, 262);
    lv_obj_set_pos(note, COL0_W + 2, 27);
    return row;
}

/* "+1.23s" / "+12.3s" / "+123s" / "+12m": short enough for the first column */
static void fmt_reltime(char *buf, size_t len, uint32_t ms)
{
    if (ms < 10000) snprintf(buf, len, "%lu.%02lus", (unsigned long)(ms / 1000), (unsigned long)(ms % 1000 / 10));
    else if (ms < 100000) snprintf(buf, len, "%lu.%lus", (unsigned long)(ms / 1000), (unsigned long)(ms % 1000 / 100));
    else if (ms < 1000000) snprintf(buf, len, "%lus", (unsigned long)(ms / 1000));
    else snprintf(buf, len, "%lum", (unsigned long)(ms / 60000));
}

static void fill_row(int i, const sniff_pkt_t *p)
{
    pkt_summary_t sum;
    pkt_summarize(p, &sum);
    lv_obj_t *row = S.rows[i];
    S.row_seq[i] = p->seq;

    lv_obj_t *dir = lv_obj_get_child(row, 0);
    if (p->src == SNIFF_SRC_AIR) {
        lv_label_set_text_fmt(dir, "%ddBm", p->rssi);
        lv_obj_set_style_text_color(dir, ui_rssi_color(p->rssi), 0);
    } else {
        bool tx = p->src == SNIFF_SRC_TX;
        lv_label_set_text_fmt(dir, "%s%u", tx ? LV_SYMBOL_UP : LV_SYMBOL_DOWN, p->len);
        lv_obj_set_style_text_color(dir, tx ? UI_COL_ACCENT : UI_COL_GOOD, 0);
    }
    char t[12];
    fmt_reltime(t, sizeof(t), p->t_ms);
    lv_label_set_text(lv_obj_get_child(row, 4), t);

    lv_obj_t *proto = lv_obj_get_child(row, 1);
    bool json = sum.cls & PKT_C_JSON;
    bool cont = p->xflags & SNIFF_X_CONT;
    lv_label_set_text(proto, json ? (cont ? "HTTP {}+" : "HTTP {}") : cont ? "HTTP +" : sum.proto);
    lv_obj_set_style_text_color(proto, json ? UI_COL_GOOD : sum.top_osi >= 5 ? UI_COL_ACCENT : sum.top_osi == 4 ? UI_COL_TEXT : UI_COL_TEXT_DIM, 0);
    lv_label_set_text_fmt(lv_obj_get_child(row, 2), "%s > %s", sum.src, sum.dst);
    lv_label_set_text(lv_obj_get_child(row, 3), sum.info[0] ? sum.info : "-");

    /* third line: the API path a request asks for / a response answers */
    lv_obj_t *note = lv_obj_get_child(row, 5);
    if (p->note[0]) {
        bool resp = (p->xflags & SNIFF_X_HEAD) && strncmp(sum.info, "HTTP/", 5) == 0;
        const char *pre = cont ? "part of " : resp ? LV_SYMBOL_LEFT " " : LV_SYMBOL_RIGHT " ";
        lv_label_set_text_fmt(note, "%s%s", pre, p->note);
        lv_obj_set_style_text_color(note, json ? UI_COL_GOOD : UI_COL_ACCENT, 0);
        lv_obj_remove_flag(note, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(row, ROW_H + 12);
    } else {
        lv_obj_add_flag(note, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(row, ROW_H);
    }
    lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
}

static void refresh_list(void)
{
    uint32_t last = sniffer_last_seq();
    if (last == S.shown_last) return;
    /* leave the list alone while the user is reading further down */
    if (lv_obj_get_scroll_y(S.list) > 4) return;
    S.shown_last = last;

    int n = 0;
    uint32_t first = sniffer_first_seq();
    for (uint32_t seq = last; seq >= first && seq > 0 && n < ROWS; seq--) {
        if (!sniffer_get(seq, &W->row_pkt)) break;
        if (n >= S.nrows) S.rows[S.nrows++] = make_row(n);
        fill_row(n, &W->row_pkt);
        n++;
    }
    for (int i = n; i < S.nrows; i++) lv_obj_add_flag(S.rows[i], LV_OBJ_FLAG_HIDDEN);
}

static void poll(lv_timer_t *)
{
    sniff_stats_t st;
    sniffer_stats(&st);
    int64_t now = esp_timer_get_time();
    if (now - S.prev_t >= 1000000) {
        S.rate = st.total >= S.prev_total ? (uint32_t)((st.total - S.prev_total) * 1000000ULL / (now - S.prev_t)) : 0;
        S.prev_total = st.total;
        S.prev_t = now;
    }
    char drops[24] = "";
    if (st.dropped) snprintf(drops, sizeof(drops), "  drop %lu", (unsigned long)st.dropped);
    if (st.paused) {
        /* capture auto-paused because internal RAM ran critically low - say so
           plainly, otherwise the frame count just freezes for no reason. Don't
           name a specific feature to stop: on this board the capture itself uses
           no internal RAM, so freeing memory means stopping whatever else is up. */
        lv_obj_set_style_text_color(S.stats, UI_COL_BAD, 0);
        lv_label_set_text_fmt(S.stats, LV_SYMBOL_WARNING " paused: low internal RAM (%luK free) - frees on its own%s",
                              (unsigned long)(st.free_internal / 1024), drops);
    } else if (netping_active()) {
        /* a ping is running: say so where the user looks */
        netping_status_t &pg = W->ping;
        netping_status(&pg);
        lv_label_set_text_fmt(S.stats, LV_SYMBOL_LOOP " PING %s  %lu/%lu  %s%lu ms   (tap Ping)", pg.ip[0] ? pg.ip : pg.target,
                              (unsigned long)pg.received, (unsigned long)pg.sent, pg.received ? "" : "-",
                              (unsigned long)(pg.received ? pg.last_ms : 0));
        lv_obj_set_style_text_color(S.stats, UI_COL_GOOD, 0);
    } else if (s_mode == SNIFF_MODE_AIR) {
        lv_obj_set_style_text_color(S.stats, UI_COL_TEXT_DIM, 0);
        lv_label_set_text_fmt(S.stats, "%lu frames  %lu/s  %lu KB   mgmt %lu  data %lu  EAPOL %lu%s", (unsigned long)st.total,
                              (unsigned long)S.rate, (unsigned long)(st.bytes / 1024), (unsigned long)st.mgmt,
                              (unsigned long)st.data, (unsigned long)st.eapol, drops);
    } else {
        lv_obj_set_style_text_color(S.stats, UI_COL_TEXT_DIM, 0);
        lv_label_set_text_fmt(S.stats, "%lu fr  %lu/s  kept %lu  HTTP %lu  JSON %lu  msgs %lu%s", (unsigned long)st.total,
                              (unsigned long)S.rate, (unsigned long)(sniffer_last_seq() - st.oldest + 1),
                              (unsigned long)st.http, (unsigned long)st.json, (unsigned long)st.msgs, drops);
    }

    refresh_list();
    refresh_toolbar();
    refresh_rec();
    bool any = S.nrows && !lv_obj_has_flag(S.rows[0], LV_OBJ_FLAG_HIDDEN);
    if (any) {
        lv_obj_add_flag(S.empty, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(S.empty, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(S.empty, sniffer_running() ? "Waiting for frames..."
                          : s_mode == SNIFF_MODE_LAN ? "LAN: frames sent/received by this board plus\nthe network's broadcast and multicast traffic.\nPress Start.  (Ping: test a host's reachability)"
                                                     : "802.11: raw management and data frames on one\nchannel (monitor mode). Press Start.");
    }
}

lv_obj_t *ui_sniffer_create(void)
{
    scratch_init();
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("Sniffer", true);
    lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    if (sniffer_running()) s_mode = sniffer_mode();

    lv_obj_t *bar = lv_obj_create(content);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, LV_PCT(100), TOOLBAR_H);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(bar, 3, 0);

    S.mode_btn = small_button(bar, "", false);
    lv_obj_set_width(S.mode_btn, 44);
    lv_obj_add_event_cb(S.mode_btn, on_mode, LV_EVENT_CLICKED, nullptr);

    S.filter_dd = lv_dropdown_create(bar);
    char opts[200] = "";
    for (int i = 0; i < SF_COUNT; i++) {
        strlcat(opts, sniffer_filter_name((sniff_filter_t)i), sizeof(opts));
        if (i < SF_COUNT - 1) strlcat(opts, "\n", sizeof(opts));
    }
    lv_dropdown_set_options(S.filter_dd, opts);
    lv_dropdown_set_selected(S.filter_dd, sniffer_filter());
    lv_obj_set_size(S.filter_dd, 86, TOOLBAR_H);
    lv_obj_set_style_pad_ver(S.filter_dd, 4, 0);
    lv_obj_set_style_pad_hor(S.filter_dd, 6, 0);
    lv_obj_set_style_radius(S.filter_dd, UI_RADIUS_S, 0);
    lv_obj_set_style_bg_color(S.filter_dd, UI_COL_CARD, 0);
    lv_obj_set_style_border_color(S.filter_dd, UI_COL_BORDER, 0);
    lv_obj_set_style_text_font(S.filter_dd, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_font(lv_dropdown_get_list(S.filter_dd), &lv_font_montserrat_12, 0);
    lv_obj_add_event_cb(S.filter_dd, on_filter, LV_EVENT_VALUE_CHANGED, nullptr);

    S.ch_btn = small_button(bar, "", false);
    lv_obj_set_width(S.ch_btn, 36);
    lv_obj_add_event_cb(S.ch_btn, on_channel, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *clear = small_button(bar, LV_SYMBOL_TRASH, false);
    lv_obj_set_width(clear, 26);
    lv_obj_add_event_cb(clear, on_clear, LV_EVENT_CLICKED, nullptr);

    S.ping_btn = small_button(bar, "Ping", false);
    lv_obj_set_width(S.ping_btn, 38);
    lv_obj_add_event_cb(S.ping_btn, on_ping, LV_EVENT_CLICKED, nullptr);

    S.run_btn = small_button(bar, "", true);
    lv_obj_set_flex_grow(S.run_btn, 1);
    lv_obj_add_event_cb(S.run_btn, on_run, LV_EVENT_CLICKED, nullptr);

    /* second row: a Save (PCAP record) toggle, its live size, then the stats text */
    lv_obj_t *row2 = lv_obj_create(content);
    lv_obj_remove_style_all(row2);
    lv_obj_set_size(row2, LV_PCT(100), 18);
    lv_obj_align(row2, LV_ALIGN_TOP_LEFT, 0, TOOLBAR_H + 3);
    lv_obj_set_flex_flow(row2, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row2, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row2, 6, 0);

    S.rec_btn = ui_button_outline(row2, LV_SYMBOL_DOWNLOAD " Save");
    lv_obj_set_height(S.rec_btn, 18);
    lv_obj_set_style_pad_hor(S.rec_btn, 6, 0);
    lv_obj_set_style_pad_ver(S.rec_btn, 0, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(S.rec_btn, 0), &lv_font_montserrat_12, 0);
    lv_obj_add_event_cb(S.rec_btn, on_rec, LV_EVENT_CLICKED, nullptr);

    S.rec_info = ui_label(row2, &lv_font_montserrat_10, UI_COL_BAD, "");
    lv_obj_add_flag(S.rec_info, LV_OBJ_FLAG_HIDDEN);

    S.stats = ui_label(row2, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.stats, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(S.stats, 1);
    lv_obj_set_width(S.stats, 1);

    S.list = lv_obj_create(content);
    lv_obj_remove_style_all(S.list);
    lv_obj_set_size(S.list, LV_PCT(100), UI_CONTENT_H - 12 - LIST_Y);
    lv_obj_align(S.list, LV_ALIGN_TOP_LEFT, 0, LIST_Y);
    lv_obj_set_flex_flow(S.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(S.list, LV_SCROLLBAR_MODE_ACTIVE);

    S.empty = ui_label(content, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "");
    lv_obj_set_style_text_align(S.empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(S.empty, LV_ALIGN_CENTER, 0, 20);

    S.prev_t = esp_timer_get_time();
    sniff_stats_t st;
    sniffer_stats(&st);
    S.prev_total = st.total;
    refresh_toolbar();
    lv_timer_t *t = ui_screen_timer(content, poll, 500, nullptr);
    poll(t);
    if (s_open_ping) {
        s_open_ping = false;
        open_ping_sheet(content);
    }
    return lv_obj_get_screen(content);
}

/* ---------------- ping panel ---------------- */

static struct {
    lv_obj_t *body, *title, *val[4], *rtt, *chart, *log, *again;
    lv_chart_series_t *ser;
    uint32_t shown_lines;
} PG;

static void on_ping_delete(lv_event_t *)
{
    PG.body = nullptr;
}

static void on_ping_again(lv_event_t *)
{
    if (netping_active()) {
        netping_stop();
        return;
    }
    char tgt[64];
    strlcpy(tgt, W->ping.target[0] ? W->ping.target : s_ping_target, sizeof(tgt)); /* may have come from the web */
    const char *err = netping_start(tgt, 10);
    if (err) ui_toast(err, UI_COL_BAD);
}

static void on_ping_target_btn(lv_event_t *)
{
    netping_stop();
    ask_ping_target();
}

static void ping_update(lv_timer_t *)
{
    if (!PG.body) return;
    netping_status_t &st = W->ping;
    netping_status(&st);

    lv_label_set_text_fmt(PG.title, LV_SYMBOL_LOOP "  Ping  %s", st.ip[0] ? st.ip : st.target);
    uint32_t lost = st.sent > st.received ? st.sent - st.received : 0;
    unsigned loss = st.sent ? (unsigned)(lost * 100 / st.sent) : 0;
    lv_label_set_text_fmt(PG.val[0], "%lu", (unsigned long)st.sent);
    lv_label_set_text_fmt(PG.val[1], "%lu", (unsigned long)st.received);
    lv_label_set_text_fmt(PG.val[2], "%u%%", loss);
    lv_obj_set_style_text_color(PG.val[2], !st.sent ? UI_COL_TEXT_DIM : loss == 0 ? UI_COL_GOOD : loss < 50 ? UI_COL_ACCENT : UI_COL_BAD, 0);
    if (st.received) lv_label_set_text_fmt(PG.val[3], "%lu", (unsigned long)(st.sum_ms / st.received));
    else lv_label_set_text(PG.val[3], "-");

    if (st.error[0]) lv_label_set_text(PG.rtt, st.error);
    else if (st.resolving) lv_label_set_text_fmt(PG.rtt, "resolving %s...", st.target);
    else if (st.received)
        lv_label_set_text_fmt(PG.rtt, "rtt min %lu / avg %lu / max %lu ms    last %lu ms, ttl %d", (unsigned long)st.min_ms,
                              (unsigned long)(st.sum_ms / st.received), (unsigned long)st.max_ms,
                              (unsigned long)st.last_ms, st.last_ttl);
    else lv_label_set_text(PG.rtt, st.running ? "waiting for replies..." : "");
    lv_obj_set_style_text_color(PG.rtt, st.error[0] ? UI_COL_BAD : UI_COL_TEXT_DIM, 0);

    int maxv = 10;
    for (int i = 0; i < st.nhist; i++) maxv = std::max<int>(maxv, st.hist[i]);
    lv_chart_set_range(PG.chart, LV_CHART_AXIS_PRIMARY_Y, 0, maxv + maxv / 5);
    for (int i = 0; i < NETPING_HIST; i++) {
        int k = i - (NETPING_HIST - st.nhist);
        int v = k >= 0 ? st.hist[k] : LV_CHART_POINT_NONE;
        lv_chart_set_value_by_id(PG.chart, PG.ser, i, v < 0 ? LV_CHART_POINT_NONE : v);
    }
    lv_chart_refresh(PG.chart);

    if (st.total_lines != PG.shown_lines) {
        PG.shown_lines = st.total_lines;
        char *buf = W->dump;
        size_t k = 0;
        buf[0] = 0;
        for (int i = 0; i < st.nlines; i++) k += snprintf(buf + k, sizeof(W->dump) - k, "%s%s", i ? "\n" : "", st.lines[i]);
        lv_label_set_text(PG.log, buf);
    }

    bool active = st.running || st.resolving;
    set_btn_text(PG.again, active ? LV_SYMBOL_STOP "  Stop" : LV_SYMBOL_REFRESH "  Again");
    lv_obj_set_style_bg_color(PG.again, active ? UI_COL_BAD : UI_COL_ACCENT, 0);
}

static void open_ping_sheet(lv_obj_t *on)
{
    scratch_init();
    memset(&PG, 0, sizeof(PG));
    PG.body = ui_sheet(on, "Ping", &PG.title);
    lv_obj_add_event_cb(PG.body, on_ping_delete, LV_EVENT_DELETE, nullptr);

    /* sent / received / loss / avg tiles */
    lv_obj_t *tiles = lv_obj_create(PG.body);
    lv_obj_remove_style_all(tiles);
    lv_obj_set_size(tiles, LV_PCT(100), 36);
    lv_obj_set_flex_flow(tiles, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(tiles, 4, 0);
    static const char *CAPS[4] = {"SENT", "RECEIVED", "LOSS", "AVG MS"};
    for (int i = 0; i < 4; i++) {
        lv_obj_t *c = ui_card(tiles);
        lv_obj_set_height(c, 36);
        lv_obj_set_flex_grow(c, 1);
        lv_obj_set_style_pad_all(c, 3, 0);
        lv_obj_t *cap = ui_label(c, &lv_font_montserrat_10, UI_COL_TEXT_DIM, CAPS[i]);
        lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
        PG.val[i] = ui_label(c, &lv_font_montserrat_14, i == 1 ? UI_COL_GOOD : UI_COL_TEXT, "-");
        lv_obj_align(PG.val[i], LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    }

    PG.rtt = ui_label(PG.body, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(PG.rtt, LV_LABEL_LONG_DOT);
    lv_obj_set_width(PG.rtt, LV_PCT(100));

    PG.chart = lv_chart_create(PG.body);
    lv_obj_set_size(PG.chart, LV_PCT(100), 44);
    lv_chart_set_type(PG.chart, LV_CHART_TYPE_BAR);
    lv_chart_set_point_count(PG.chart, NETPING_HIST);
    lv_chart_set_div_line_count(PG.chart, 2, 0);
    lv_obj_set_style_bg_color(PG.chart, UI_COL_CARD, 0);
    lv_obj_set_style_border_color(PG.chart, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(PG.chart, 1, 0);
    lv_obj_set_style_radius(PG.chart, UI_RADIUS, 0);
    lv_obj_set_style_pad_all(PG.chart, 3, 0);
    lv_obj_set_style_pad_column(PG.chart, 2, 0);
    lv_obj_set_style_line_color(PG.chart, UI_COL_BORDER, LV_PART_MAIN);
    PG.ser = lv_chart_add_series(PG.chart, UI_COL_GOOD, LV_CHART_AXIS_PRIMARY_Y);

    lv_obj_t *btns = lv_obj_create(PG.body);
    lv_obj_remove_style_all(btns);
    lv_obj_set_size(btns, LV_PCT(100), 28);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 6, 0);
    PG.again = ui_button(btns, "", UI_COL_ACCENT);
    lv_obj_set_flex_grow(PG.again, 1);
    lv_obj_set_height(PG.again, 24);
    lv_obj_add_event_cb(PG.again, on_ping_again, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *tgt = ui_button_outline(btns, LV_SYMBOL_EDIT "  Target");
    lv_obj_set_flex_grow(tgt, 1);
    lv_obj_set_height(tgt, 24);
    lv_obj_add_event_cb(tgt, on_ping_target_btn, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *lc = ui_card(PG.body);
    lv_obj_set_size(lc, LV_PCT(100), LV_SIZE_CONTENT);
    PG.log = ui_label(lc, &lv_font_montserrat_10, UI_COL_TEXT, "");
    lv_label_set_long_mode(PG.log, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(PG.log, LV_PCT(100));
    lv_obj_set_style_text_line_space(PG.log, 2, 0);

    PG.shown_lines = UINT32_MAX;
    lv_timer_t *t = ui_screen_timer(PG.body, ping_update, 500, nullptr);
    ping_update(t);
}

/* ---------------- packet detail ---------------- */

#define s_detail (W->detail)
#define s_layers (W->layers)

void ui_packet_open(uint32_t seq)
{
    scratch_init();
    if (!sniffer_get(seq, &s_detail)) {
        /* it scrolled out of the RAM ring - offer to record future frames to a file */
        record_dialog();
        return;
    }
    ui_go(UI_SCR_PACKET);
}

/* The frame split into consecutive byte ranges, one per protocol header (plus the
   innermost payload and any trailing padding), from the dissected layer offsets. */
typedef struct {
    int off, len, osi;
    const char *name;
} sect_t;

#define MAX_SECT (PKT_MAX_LAYERS + 2)
static const char PAD_NAME[] = "padding / trailer";

static int build_sections(sect_t *out)
{
    int cap = s_detail.caplen;
    int bound[PKT_MAX_LAYERS], idx[PKT_MAX_LAYERS], nb = 0, end = 0;
    for (int i = 0; i < W->nlayers; i++) {
        const pkt_layer_t &ly = s_layers[i];
        if (ly.osi < 2 || ly.off >= cap) continue;
        end = std::max(end, ly.off + ly.len);
        int j = 0;
        while (j < nb && bound[j] != ly.off) j++;
        if (j < nb) {
            idx[j] = i; /* same start: the deeper layer names the range */
        } else {
            bound[nb] = ly.off;
            idx[nb++] = i;
        }
    }
    for (int a = 1; a < nb; a++) /* insertion sort by offset */
        for (int b = a; b > 0 && bound[b] < bound[b - 1]; b--) {
            std::swap(bound[b], bound[b - 1]);
            std::swap(idx[b], idx[b - 1]);
        }
    int n = 0;
    if (nb == 0) {
        out[n++] = {0, cap, 2, "frame"};
        return n;
    }
    if (bound[0] > 0) out[n++] = {0, bound[0], 2, "frame"};
    for (int k = 0; k < nb; k++) {
        int start = bound[k];
        int stop = k + 1 < nb ? bound[k + 1] : (end > start ? std::min(cap, end) : cap);
        if (stop > start) out[n++] = {start, stop - start, s_layers[idx[k]].osi, s_layers[idx[k]].name};
    }
    int last = out[n - 1].off + out[n - 1].len;
    if (last < cap && n < MAX_SECT) out[n++] = {last, cap - last, 2, PAD_NAME};
    return n;
}

/* first word of a layer name, for tight spaces ("IPv4", "TCP", "Ethernet") */
static void short_name(char *buf, size_t len, const char *name)
{
    strlcpy(buf, name, len);
    char *sp = strchr(buf, ' ');
    if (sp) *sp = 0;
}

static lv_obj_t *plain_box(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *wrap_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, const char *text)
{
    lv_obj_t *l = ui_label(parent, font, color, text);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, LV_PCT(100));
    return l;
}

static lv_obj_t *layer_badge(lv_obj_t *parent, int osi)
{
    lv_obj_t *b = ui_label(parent, &lv_font_montserrat_10, UI_COL_ON_FILL, "");
    lv_label_set_text_fmt(b, "L%d", osi);
    lv_obj_set_style_bg_color(b, ui_layer_color(osi), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, UI_RADIUS_S, 0);
    lv_obj_set_style_pad_hor(b, 4, 0);
    lv_obj_set_style_pad_ver(b, 1, 0);
    return b;
}

/* proportional strip: one colored block per byte range */
static void encap_bar(lv_obj_t *parent, const sect_t *sec, int ns, int total)
{
    const int W_PX = 296, H = 22;
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, W_PX, H);
    lv_obj_set_style_radius(bar, UI_RADIUS_S, 0);
    lv_obj_set_style_clip_corner(bar, true, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    int x = 0;
    for (int i = 0; i < ns; i++) {
        int w = i == ns - 1 ? W_PX - x : std::max(4, sec[i].len * W_PX / std::max(1, total));
        w = std::min(w, W_PX - x - (ns - 1 - i) * 4); /* leave room for the rest */
        if (w <= 0) break;
        lv_obj_t *seg = lv_obj_create(bar);
        lv_obj_remove_style_all(seg);
        lv_obj_set_pos(seg, x, 0);
        lv_obj_set_size(seg, w, H);
        lv_obj_set_style_bg_color(seg, ui_layer_color(sec[i].osi), 0);
        lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(seg, UI_COL_BG, 0);
        lv_obj_set_style_border_width(seg, 1, 0);
        lv_obj_set_style_border_side(seg, LV_BORDER_SIDE_RIGHT, 0);
        if (w >= 26) {
            char nm[16];
            short_name(nm, sizeof(nm), sec[i].name);
            lv_obj_t *l = ui_label(seg, &lv_font_montserrat_10, UI_COL_ON_FILL, "");
            if (w >= 60) lv_label_set_text_fmt(l, "%s %d", nm, sec[i].len);
            else lv_label_set_text_fmt(l, "%d", sec[i].len);
            lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
            lv_obj_set_width(l, w - 4);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_center(l);
        }
        x += w;
    }
}

typedef struct {
    const char *name, *pdu, *tcpip, *desc, *eg;
} osi_info_t;

static const osi_info_t OSI_INFO[8] = {
    {},
    {"Physical", "bits", "Link",
     "Turns bits into signals on the medium: voltage on copper, light in fibre, radio on Wi-Fi (2.4/5 GHz "
     "channels, DSSS/OFDM modulation, MCS data rates, signal strength).",
     "Wi-Fi PHY, Ethernet PHY - cables, antennas, hubs"},
    {"Data link", "frame", "Link",
     "Moves frames between neighbours on one link, addressed by MAC address. Detects corrupted frames "
     "(CRC-32 checksum) and shares the medium (Wi-Fi: CSMA/CA, ACKs, retries).",
     "Ethernet II, 802.11, VLAN, ARP, EAPOL - switches, access points"},
    {"Network", "packet", "Internet",
     "Carries packets end to end across networks by IP address. Routers pick the next hop; TTL / hop limit "
     "stops loops; ICMP reports errors (ping uses it too).",
     "IPv4, IPv6, ICMP, IGMP - routers"},
    {"Transport", "segment", "Transport",
     "Delivers data between programs, identified by port numbers. TCP: connection (SYN, SYN-ACK, ACK), "
     "ordering by sequence numbers, retransmission, flow control (window). UDP: datagrams, no guarantees, "
     "low latency.",
     "TCP, UDP, QUIC - firewalls, NAT"},
    {"Session", "data", "Application",
     "Opens, keeps and closes the dialogue between two programs and can resume it. In TCP/IP this lives "
     "inside the application protocol.",
     "TLS sessions, HTTP keep-alive, RPC, SOCKS"},
    {"Presentation", "data", "Application",
     "How the data is represented: character encoding, serialization, compression and encryption, so both "
     "ends read the bytes the same way.",
     "TLS encryption, gzip, UTF-8, JSON, XML"},
    {"Application", "message", "Application",
     "The service a program actually uses: requests and responses, names, addresses, configuration, files.",
     "HTTP, DNS, DHCP, MQTT, SSH, mDNS, SSDP, NTP"},
};

static void on_osi_info(lv_event_t *e)
{
    lv_obj_t *body = ui_sheet((lv_obj_t *)lv_event_get_target(e), "OSI layers of this frame");
    sect_t sec[MAX_SECT];
    int ns = build_sections(sec);
    int cap = s_detail.caplen;

    /* --- this frame as a proportional strip + byte map --- */
    lv_obj_t *c = ui_card(body);
    lv_obj_set_size(c, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, 3, 0);
    ui_caption(c, "THIS FRAME, BYTE BY BYTE");
    encap_bar(c, sec, ns, cap);
    for (int i = 0; i < ns; i++) {
        lv_obj_t *l = ui_label(c, &lv_font_montserrat_10, ui_layer_color(sec[i].osi), "");
        lv_label_set_text_fmt(l, "L%d  %-s   bytes %d-%d  (%d B)", sec[i].osi, sec[i].name, sec[i].off,
                              sec[i].off + sec[i].len - 1, sec[i].len);
    }
    if (s_detail.len > cap) {
        lv_obj_t *l = ui_label(c, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
        lv_label_set_text_fmt(l, "+ %d B on the wire not captured (limit %d B per frame)", s_detail.len - cap, SNIFF_CAP);
    }

    /* --- encapsulation as nested boxes: each header wraps everything after it --- */
    lv_obj_t *enc = ui_card(body);
    lv_obj_set_size(enc, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(enc, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(enc, 3, 0);
    ui_caption(enc, "ENCAPSULATION");
    wrap_label(enc, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
               "Sending, each layer puts its header in front of what the layer above gave it; the receiver "
               "peels them off in reverse order.");
    lv_obj_t *parent = enc;
    int inner = ns - 1;
    if (inner > 0 && sec[inner].name == PAD_NAME) inner--; /* padding is not part of the nesting */
    for (int i = 0; i <= inner; i++) {
        lv_obj_t *box = plain_box(parent);
        lv_obj_set_style_border_color(box, ui_layer_color(sec[i].osi), 0);
        lv_obj_set_style_border_width(box, 1, 0);
        lv_obj_set_style_radius(box, UI_RADIUS_S, 0);
        lv_obj_set_style_pad_all(box, 3, 0);
        lv_obj_set_style_pad_left(box, 5, 0);
        lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(box, 3, 0);
        bool payload = i == inner; /* the innermost range is what all the headers carry */
        lv_obj_t *l = ui_label(box, &lv_font_montserrat_10, ui_layer_color(sec[i].osi), "");
        lv_label_set_text_fmt(l, "L%d %s  -  %s %d B", sec[i].osi, sec[i].name, payload ? "data" : "header", sec[i].len);
        if (!payload) parent = box;
    }

    /* --- the reference model, top layer first; layers present here are highlighted --- */
    ui_caption(body, "THE 7 OSI LAYERS  (TCP/IP MODEL IN BRACKETS)");
    for (int osi = 7; osi >= 1; osi--) {
        const osi_info_t &in = OSI_INFO[osi];
        char here[64] = "";
        const pkt_layer_t *first = nullptr;
        for (int i = 0; i < W->nlayers; i++) {
            if (s_layers[i].osi != osi) continue;
            if (!first) first = &s_layers[i];
            if (here[0]) strlcat(here, " + ", sizeof(here));
            strlcat(here, s_layers[i].name, sizeof(here));
        }
        lv_obj_t *card = ui_card(body);
        lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(card, 2, 0);
        if (first) {
            lv_obj_set_style_border_color(card, ui_layer_color(osi), 0);
            lv_obj_set_style_border_side(card, LV_BORDER_SIDE_LEFT, 0);
            lv_obj_set_style_border_width(card, 3, 0);
        }

        lv_obj_t *row = plain_box(card);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 6, 0);
        layer_badge(row, osi);
        lv_obj_t *nm = ui_label(row, &lv_font_montserrat_12, first ? UI_COL_TEXT : UI_COL_TEXT_DIM, "");
        lv_label_set_text_fmt(nm, "%s  (%s)", in.name, in.tcpip);
        lv_obj_set_flex_grow(nm, 1);
        lv_obj_t *pdu = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
        lv_label_set_text_fmt(pdu, "unit: %s", in.pdu);

        wrap_label(card, &lv_font_montserrat_10, UI_COL_TEXT_DIM, in.desc);
        lv_obj_t *eg = wrap_label(card, &lv_font_montserrat_10, UI_COL_TEXT, "");
        lv_label_set_text_fmt(eg, "e.g. %s", in.eg);

        if (first) {
            lv_obj_t *h = wrap_label(card, &lv_font_montserrat_10, ui_layer_color(osi), "");
            lv_label_set_text_fmt(h, LV_SYMBOL_RIGHT " here: %s", here);
            for (int f = 0; f < first->nfields && f < 3; f++) {
                lv_obj_t *fl = ui_label(card, &lv_font_montserrat_10, UI_COL_TEXT, "");
                lv_label_set_long_mode(fl, LV_LABEL_LONG_DOT);
                lv_obj_set_width(fl, LV_PCT(100));
                lv_label_set_text_fmt(fl, "   %s: %s", first->f[f].k, first->f[f].v);
            }
        } else if (osi == 5 || osi == 6) {
            wrap_label(card, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "not a separate header in this frame");
        }
    }
}

/* complete hex dump, one block per layer so you can see which bytes are which */
static void on_raw_bytes(lv_event_t *e)
{
    char title[40];
    snprintf(title, sizeof(title), "Raw bytes  -  %u B", s_detail.caplen);
    lv_obj_t *body = ui_sheet((lv_obj_t *)lv_event_get_target(e), title);
    if (s_detail.len > s_detail.caplen) {
        lv_obj_t *n = wrap_label(body, &lv_font_montserrat_10, UI_COL_ACCENT, "");
        lv_label_set_text_fmt(n, "Captured the first %u of %u bytes (the capture keeps up to %d B per frame).",
                              s_detail.caplen, s_detail.len, SNIFF_CAP);
    }
    sect_t sec[MAX_SECT];
    int ns = build_sections(sec);
    for (int i = 0; i < ns; i++) {
        lv_obj_t *blk = plain_box(body);
        lv_obj_set_flex_flow(blk, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(blk, 2, 0);
        lv_obj_set_style_pad_left(blk, 6, 0);
        lv_obj_set_style_border_color(blk, ui_layer_color(sec[i].osi), 0);
        lv_obj_set_style_border_width(blk, 2, 0);
        lv_obj_set_style_border_side(blk, LV_BORDER_SIDE_LEFT, 0);
        lv_obj_t *h = ui_label(blk, &lv_font_montserrat_10, ui_layer_color(sec[i].osi), "");
        lv_label_set_text_fmt(h, "L%d %s   0x%03x-0x%03x   %d B", sec[i].osi, sec[i].name, sec[i].off,
                              sec[i].off + sec[i].len - 1, sec[i].len);
        pkt_hexdump(s_detail.data + sec[i].off, sec[i].len, 8, W->dump, sizeof(W->dump), sec[i].off);
        lv_obj_t *d = ui_label(blk, &lv_font_unscii_8, UI_COL_TEXT, W->dump);
        lv_obj_set_style_text_line_space(d, 2, 0);
    }
}

/* ---------------- reassembled HTTP message ---------------- */

static void fmt_size(char *buf, size_t len, uint32_t n)
{
    if (n >= 10 * 1024) snprintf(buf, len, "%lu KB", (unsigned long)(n / 1024));
    else if (n >= 1024) snprintf(buf, len, "%lu.%lu KB", (unsigned long)(n / 1024), (unsigned long)(n % 1024 * 10 / 1024));
    else snprintf(buf, len, "%lu B", (unsigned long)n);
}

static void on_full_msg(lv_event_t *e)
{
    sniff_msg_t &m = W->msg;
    sniffer_msg_info(m.id, &m); /* it may have grown since the screen was built */
    lv_obj_t *body = ui_sheet((lv_obj_t *)lv_event_get_target(e), "HTTP message");
    int n = (int)m.raw_len;
    uint8_t *raw = n > 0 ? (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM) : nullptr;
    int got = raw ? sniffer_msg_data(m.id, raw, n) : -1;
    const char *kind = "";
    int len = got > 0 ? pkt_http_render(raw, got, W->full, sizeof(W->full), &kind) : 0;
    if (raw) heap_caps_free(raw);

    char sz[16], cap[64];
    fmt_size(sz, sizeof(sz), m.raw_len > m.hdr_len ? m.raw_len - m.hdr_len : 0);
    snprintf(cap, sizeof(cap), "%s - body %s, %u segments", kind[0] ? kind : "HTTP", sz, m.segments);
    ui_caption(body, cap);
    if (len <= 0) {
        wrap_label(body, &lv_font_montserrat_12, UI_COL_TEXT_DIM,
                   got < 0 ? "This message has left the buffer." : "The message data was dropped to make room for newer ones.");
        return;
    }
    if (len >= (int)sizeof(W->full) - 2) {
        wrap_label(body, &lv_font_montserrat_10, UI_COL_ACCENT,
                   "Showing the first 16 KB - the web dashboard shows the whole message.");
    }
    lv_obj_t *c = ui_card(body);
    lv_obj_set_size(c, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_border_color(c, ui_layer_color(7), 0);
    lv_obj_t *t = ui_label(c, &lv_font_unscii_8, UI_COL_GOOD, W->full);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(t, LV_PCT(100));
    lv_obj_set_style_text_line_space(t, 2, 0);
}

static void msg_card(lv_obj_t *content)
{
    sniff_msg_t &m = W->msg;
    if (!s_detail.msg || !sniffer_msg_info(s_detail.msg, &m)) return;
    lv_obj_t *c = ui_card(content);
    lv_obj_set_size(c, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, 2, 0);
    lv_obj_set_style_border_color(c, ui_layer_color(7), 0);
    lv_obj_set_style_border_side(c, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(c, 3, 0);

    char cap[48];
    snprintf(cap, sizeof(cap), "HTTP %s #%lu  -  SEGMENT %u", m.response ? "RESPONSE" : "REQUEST", (unsigned long)m.id,
             s_detail.part);
    ui_caption(c, cap);
    if (m.method[0]) {
        lv_obj_t *l = wrap_label(c, &lv_font_montserrat_12, UI_COL_ACCENT, "");
        lv_label_set_text_fmt(l, "%s%s %s%s%s", m.response ? LV_SYMBOL_LEFT " answers " : "", m.method, m.path,
                              m.host[0] ? "  @ " : "", m.host);
    }
    char sz[16];
    fmt_size(sz, sizeof(sz), m.raw_len > m.hdr_len ? m.raw_len - m.hdr_len : 0);
    lv_obj_t *l = wrap_label(c, &lv_font_montserrat_12, UI_COL_TEXT, "");
    if (m.response)
        lv_label_set_text_fmt(l, "Status %u   %s   body %s%s", m.status, m.ctype[0] ? m.ctype : "(no type)", sz,
                              m.chunked ? " (chunked)" : "");
    else
        lv_label_set_text_fmt(l, "%s   body %s", m.ctype[0] ? m.ctype : "no body type", sz);
    l = wrap_label(c, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_text_fmt(l, "%u TCP segments, frames #%lu..#%lu   %s%s%s", m.segments, (unsigned long)m.head_seq,
                          (unsigned long)m.last_seq,
                          m.complete ? "complete" : m.gap ? "a segment was missed" : "still arriving / ended open",
                          m.truncated ? ", cut at the size limit" : "", m.encoding[0] ? ", compressed" : "");
    lv_obj_t *b = ui_button(c, LV_SYMBOL_EYE_OPEN "  View the whole message", UI_COL_ACCENT);
    lv_obj_set_size(b, LV_PCT(100), 24);
    lv_obj_add_event_cb(b, on_full_msg, LV_EVENT_CLICKED, nullptr);
}

lv_obj_t *ui_packet_create(void)
{
    scratch_init();
    char title[24];
    snprintf(title, sizeof(title), "Frame %lu", (unsigned long)s_detail.seq);
    lv_obj_t *content = ui_screen_create(title, true);
    ui_set_back_target(UI_SCR_SNIFFER);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 4, 0);

    pkt_summary_t sum;
    pkt_summarize(&s_detail, &sum);
    W->nlayers = pkt_dissect(&s_detail, s_layers, PKT_MAX_LAYERS);

    lv_obj_t *card = ui_card(content);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 2, 0);
    lv_obj_t *l = ui_label(card, &lv_font_montserrat_14, UI_COL_ACCENT, "");
    const char *dir = s_detail.src == SNIFF_SRC_TX ? LV_SYMBOL_UP " sent" : s_detail.src == SNIFF_SRC_RX ? LV_SYMBOL_DOWN " received" : LV_SYMBOL_WIFI " air";
    lv_label_set_text_fmt(l, "%s   %u B   %s   +%lu.%03lu s", sum.proto, s_detail.len, dir,
                          (unsigned long)(s_detail.t_ms / 1000), (unsigned long)(s_detail.t_ms % 1000));
    l = ui_label(card, &lv_font_montserrat_12, UI_COL_TEXT, "");
    lv_label_set_text_fmt(l, "%s  >  %s", sum.src, sum.dst);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, LV_PCT(100));
    l = ui_label(card, &lv_font_montserrat_12, UI_COL_TEXT_DIM, sum.info);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, LV_PCT(100));

    /* OSI explainer + full hex dump live in their own panels */
    lv_obj_t *btns = plain_box(content);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 4, 0);
    lv_obj_t *osi = ui_button_outline(btns, LV_SYMBOL_LIST "  OSI layers");
    lv_obj_set_height(osi, 24);
    lv_obj_set_flex_grow(osi, 1);
    lv_obj_add_event_cb(osi, on_osi_info, LV_EVENT_CLICKED, nullptr);
    char rb[32];
    snprintf(rb, sizeof(rb), LV_SYMBOL_FILE "  Raw bytes (%u)", s_detail.caplen);
    lv_obj_t *raw = ui_button_outline(btns, rb);
    lv_obj_set_height(raw, 24);
    lv_obj_set_flex_grow(raw, 1);
    lv_obj_add_event_cb(raw, on_raw_bytes, LV_EVENT_CLICKED, nullptr);

    msg_card(content);

    /* one card per OSI layer, lowest first */
    for (int i = 0; i < W->nlayers; i++) {
        const pkt_layer_t &ly = s_layers[i];
        lv_obj_t *c = ui_card(content);
        lv_obj_set_size(c, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_border_color(c, ui_layer_color(ly.osi), 0);
        lv_obj_set_style_border_side(c, LV_BORDER_SIDE_LEFT, 0);
        lv_obj_set_style_border_width(c, 3, 0);

        lv_obj_t *hdr = plain_box(c);
        lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(hdr, 6, 0);
        lv_obj_set_style_pad_bottom(hdr, 2, 0);
        layer_badge(hdr, ly.osi);
        lv_obj_t *on = ui_label(hdr, &lv_font_montserrat_12, ui_layer_color(ly.osi), pkt_osi_name(ly.osi));
        lv_obj_set_flex_grow(on, 1);
        ui_label(hdr, &lv_font_montserrat_12, UI_COL_TEXT, ly.name);

        for (int f = 0; f < ly.nfields; f++) {
            lv_obj_t *v = ui_kv_row(c, ly.f[f].k);
            lv_label_set_text(v, ly.f[f].v);
        }
    }

    /* decoded application payload (cleartext HTTP, pretty-printed JSON/XML/text) */
    const char *kind = nullptr;
    int pl = pkt_payload(&s_detail, W->payload, sizeof(W->payload), &kind);
    if (pl > 0) {
        lv_obj_t *pc = ui_card(content);
        lv_obj_set_size(pc, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(pc, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_border_color(pc, ui_layer_color(7), 0);
        char cap[32];
        snprintf(cap, sizeof(cap), "PAYLOAD (%s)", kind);
        ui_caption(pc, cap);
        lv_obj_t *pt = ui_label(pc, &lv_font_unscii_8, UI_COL_GOOD, W->payload);
        lv_label_set_long_mode(pt, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(pt, LV_PCT(100));
        lv_obj_set_style_text_line_space(pt, 2, 0);
    }
    return lv_obj_get_screen(content);
}
