#include <cstdio>
#include <cstring>

#include "app_settings.h"
#include "ftp_server.h"
#include "ui.h"
#include "web_server.h"
#include "wifi_mgr.h"

static struct {
    lv_obj_t *state, *url, *hint, *qr, *btn, *btn_lbl;
    lv_obj_t *v_requests, *v_client;
    lv_obj_t *ftp_state, *ftp_info, *ftp_btn, *ftp_btn_lbl;
    lv_obj_t *ftp_log;
    uint32_t ftp_log_next;
    char shown_url[40];
} S;

static void update(lv_timer_t *)
{
    bool on = web_server_running();
    wifi_conn_info_t info;
    bool up = wifi_mgr_conn_info(&info);

    char url[40] = "";
    if (up) snprintf(url, sizeof(url), "http://" IPSTR "/", IP2STR(&info.ip.ip));

    lv_label_set_text(S.state, on ? "Running" : "Stopped");
    lv_obj_set_style_text_color(S.state, on ? UI_COL_GOOD : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.btn_lbl, on ? "Stop" : "Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);

    if (on && up) {
        lv_label_set_text(S.url, url);
        lv_label_set_text(S.hint, "Open on a phone or PC in the same network, or scan the code.");
    } else if (on) {
        lv_label_set_text(S.url, "waiting for an IP address");
        lv_label_set_text(S.hint, "Connect to a Wi-Fi network; the dashboard is served on port 80.");
    } else {
        lv_label_set_text(S.url, up ? url : "-");
        lv_label_set_text(S.hint, "Serves system metrics, Wi-Fi, APs, LAN hosts, port scan results and captured packets.");
    }

    bool show_qr = on && up;
    if (show_qr && strcmp(url, S.shown_url) != 0) {
        lv_qrcode_update(S.qr, url, strlen(url));
        strlcpy(S.shown_url, url, sizeof(S.shown_url));
    }
    if (show_qr) lv_obj_remove_flag(S.qr, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(S.qr, LV_OBJ_FLAG_HIDDEN);

    char client[16];
    web_server_last_client(client, sizeof(client));
    lv_label_set_text_fmt(S.v_requests, "%lu", (unsigned long)web_server_requests());
    lv_label_set_text(S.v_client, client[0] ? client : "-");

    ftp_stats_t f;
    ftp_server_stats(&f);
    if (S.ftp_state) {
        lv_label_set_text(S.ftp_state, f.running ? "FTP: on" : "FTP: off");
        lv_obj_set_style_text_color(S.ftp_state, f.running ? UI_COL_GOOD : UI_COL_TEXT_DIM, 0);
    }
    if (S.ftp_info) {
        lv_label_set_text_fmt(S.ftp_info, "%s / %s  :%u  %uc",
                              g_settings.ftp_user, g_settings.ftp_pass, f.port, f.active);
    }
    if (S.ftp_btn_lbl) lv_label_set_text(S.ftp_btn_lbl, f.running ? "Stop" : "Start");
    if (S.ftp_btn) lv_obj_set_style_bg_color(S.ftp_btn, f.running ? UI_COL_BAD : UI_COL_ACCENT, 0);

    /* pull any new FTP log lines and append to the on-device log label; show
       just the tail so a long-running server doesn't blow the label size */
    if (S.ftp_log) {
        char lines[8 * FTP_LOG_LINE];
        uint32_t next = S.ftp_log_next;
        int n = ftp_server_logs(S.ftp_log_next, lines, 8, &next);
        if (n > 0) {
            char buf[8 * (FTP_LOG_LINE + 2) + 1];
            const char *prev = lv_label_get_text(S.ftp_log);
            size_t off = 0;
            /* keep only the last ~4 lines to stay within the small card */
            int keep_start = n > 4 ? n - 4 : 0;
            if (keep_start == 0 && prev && prev[0]) {
                /* keep the previous tail line so the user sees continuity */
                size_t pn = strlen(prev);
                size_t tail = pn > sizeof(buf) / 2 ? sizeof(buf) / 2 : pn;
                memcpy(buf, prev + pn - tail, tail);
                off = tail;
                if (off && buf[off - 1] != '\n' && off < sizeof(buf) - 1) buf[off++] = '\n';
            }
            for (int i = keep_start; i < n && off < sizeof(buf) - FTP_LOG_LINE - 2; i++) {
                size_t l = strlen(lines + i * FTP_LOG_LINE);
                if (off + l + 1 >= sizeof(buf)) break;
                memcpy(buf + off, lines + i * FTP_LOG_LINE, l);
                off += l;
                buf[off++] = '\n';
            }
            if (off) {
                buf[off - 1] = 0;
                lv_label_set_text(S.ftp_log, buf);
            }
            S.ftp_log_next = next;
        } else if (S.ftp_log_next == 0) {
            /* first visit: show the ring-buffer tail even if nothing is "since 0" */
            S.ftp_log_next = next;
        }
    }
}

static void on_toggle(lv_event_t *)
{
    if (web_server_running()) web_server_stop();
    else if (!web_server_start()) ui_toast("Could not start the server", UI_COL_BAD);
    update(nullptr);
}

static void on_autostart(lv_event_t *e)
{
    g_settings.web_autostart = lv_obj_has_state(lv_event_get_current_target_obj(e), LV_STATE_CHECKED);
    app_settings_save();
}

static void on_ftp_toggle(lv_event_t *)
{
    if (ftp_server_running()) ftp_server_stop();
    else if (!ftp_server_start()) ui_toast("Could not start FTP (port busy?)", UI_COL_BAD);
    update(nullptr);
}

static void on_ftp_autostart(lv_event_t *e)
{
    g_settings.ftp_autostart = lv_obj_has_state(lv_event_get_current_target_obj(e), LV_STATE_CHECKED);
    app_settings_save();
}

static void on_user_done(const char *text, void *)
{
    strlcpy(g_settings.ftp_user, text, sizeof(g_settings.ftp_user));
    app_settings_save();
}

static void on_pass_done(const char *text, void *)
{
    strlcpy(g_settings.ftp_pass, text, sizeof(g_settings.ftp_pass));
    app_settings_save();
}

static void on_user_tap(lv_event_t *)
{
    ui_text_input("FTP user", "username", g_settings.ftp_user, false, on_user_done, nullptr, UI_SCR_WEB);
}

static void on_pass_tap(lv_event_t *)
{
    ui_text_input("FTP password", "password", g_settings.ftp_pass, false, on_pass_done, nullptr, UI_SCR_WEB);
}

lv_obj_t *ui_web_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("Web server", true);
    /* page is taller than the screen now that FTP has its own card: let it scroll */
    lv_obj_set_scroll_dir(content, LV_DIR_VER);

    lv_obj_t *card = ui_card(content);
    lv_obj_set_size(card, LV_PCT(100), 110);
    lv_obj_set_style_pad_all(card, 8, 0);

    S.qr = lv_qrcode_create(card);
    lv_qrcode_set_size(S.qr, 90);
    lv_qrcode_set_dark_color(S.qr, lv_color_black());
    lv_qrcode_set_light_color(S.qr, lv_color_white());
    lv_obj_set_style_border_color(S.qr, lv_color_white(), 0);
    lv_obj_set_style_border_width(S.qr, 2, 0);
    lv_obj_align(S.qr, LV_ALIGN_RIGHT_MID, 0, 0);

    lv_obj_t *cap = ui_caption(card, "HTTP DASHBOARD");
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
    S.state = ui_label(card, &lv_font_montserrat_16, UI_COL_TEXT, "");
    lv_obj_align(S.state, LV_ALIGN_TOP_LEFT, 0, 14);
    S.url = ui_label(card, &lv_font_montserrat_12, UI_COL_ACCENT, "");
    lv_label_set_long_mode(S.url, LV_LABEL_LONG_DOT);
    lv_obj_set_width(S.url, 190);
    lv_obj_align(S.url, LV_ALIGN_TOP_LEFT, 0, 38);
    S.hint = ui_label(card, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(S.hint, 190);
    lv_obj_align(S.hint, LV_ALIGN_TOP_LEFT, 0, 58);

    lv_obj_t *info = ui_card(content);
    lv_obj_set_size(info, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_align(info, LV_ALIGN_TOP_LEFT, 0, 116);
    lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
    S.v_requests = ui_kv_row(info, "Requests served");
    S.v_client = ui_kv_row(info, "Last client");

    S.btn = ui_button(content, "", UI_COL_ACCENT);
    S.btn_lbl = lv_obj_get_child(S.btn, 0);
    lv_obj_set_size(S.btn, 100, 30);
    lv_obj_align(S.btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_add_event_cb(S.btn, on_toggle, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *sw = lv_switch_create(content);
    lv_obj_set_size(sw, 40, 22);
    lv_obj_align(sw, LV_ALIGN_BOTTOM_LEFT, 0, -4);
    if (g_settings.web_autostart) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, on_autostart, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_t *swl = ui_label(content, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "start at boot");
    lv_obj_align_to(swl, sw, LV_ALIGN_OUT_RIGHT_MID, 8, 0);

    /* ---- FTP card (below the HTTP card; content scrolls) ---- */
    lv_obj_t *fcard = ui_card(content);
    lv_obj_set_size(fcard, LV_PCT(100), 115);
    lv_obj_set_style_pad_all(fcard, 8, 0);
    lv_obj_align(fcard, LV_ALIGN_TOP_LEFT, 0, 230);

    lv_obj_t *fcap = ui_caption(fcard, "FTP SERVER (SD CARD)");
    lv_obj_align(fcap, LV_ALIGN_TOP_LEFT, 0, 0);
    S.ftp_state = ui_label(fcard, &lv_font_montserrat_14, UI_COL_TEXT_DIM, "FTP: off");
    lv_obj_align(S.ftp_state, LV_ALIGN_TOP_LEFT, 0, 14);
    S.ftp_info = ui_label(fcard, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.ftp_info, LV_LABEL_LONG_DOT);
    lv_obj_set_width(S.ftp_info, LV_PCT(90));
    lv_obj_align(S.ftp_info, LV_ALIGN_TOP_LEFT, 0, 36);

    lv_obj_t *fhint = ui_label(fcard, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                               "Connect from FileZilla or the dashboard's Files tab.");
    lv_label_set_long_mode(fhint, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(fhint, LV_PCT(90));
    lv_obj_align(fhint, LV_ALIGN_TOP_LEFT, 0, 54);

    lv_obj_t *fu = ui_button_outline(fcard, "User");
    lv_obj_set_size(fu, 60, 24);
    lv_obj_align(fu, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_add_event_cb(fu, on_user_tap, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *fp = ui_button_outline(fcard, "Pass");
    lv_obj_set_size(fp, 60, 24);
    lv_obj_align(fp, LV_ALIGN_BOTTOM_LEFT, 66, 0);
    lv_obj_add_event_cb(fp, on_pass_tap, LV_EVENT_CLICKED, nullptr);

    S.ftp_btn = ui_button(fcard, "", UI_COL_ACCENT);
    S.ftp_btn_lbl = lv_obj_get_child(S.ftp_btn, 0);
    lv_obj_set_size(S.ftp_btn, 80, 24);
    lv_obj_align(S.ftp_btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_add_event_cb(S.ftp_btn, on_ftp_toggle, LV_EVENT_CLICKED, nullptr);

    /* FTP autostart below the FTP card */
    lv_obj_t *fas = lv_switch_create(content);
    lv_obj_set_size(fas, 40, 22);
    lv_obj_align(fas, LV_ALIGN_TOP_LEFT, 0, 350);
    if (g_settings.ftp_autostart) lv_obj_add_state(fas, LV_STATE_CHECKED);
    lv_obj_add_event_cb(fas, on_ftp_autostart, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_t *fasl = ui_label(content, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "start FTP at boot");
    lv_obj_align(fasl, LV_ALIGN_TOP_LEFT, 48, 356);

    /* FTP log card: shows the last few events with timestamps the firmware
       produced. Helps debug "login failed", "port busy", etc. without SSH. */
    lv_obj_t *lcard = ui_card(content);
    lv_obj_set_size(lcard, LV_PCT(100), 90);
    lv_obj_set_style_pad_all(lcard, 8, 0);
    lv_obj_align(lcard, LV_ALIGN_TOP_LEFT, 0, 384);
    lv_obj_t *lcap = ui_caption(lcard, "SERVER LOG (FTP + FILE OPS)");
    lv_obj_align(lcap, LV_ALIGN_TOP_LEFT, 0, 0);
    S.ftp_log = ui_label(lcard, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "no events yet");
    lv_label_set_long_mode(S.ftp_log, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(S.ftp_log, LV_PCT(95));
    lv_obj_align(S.ftp_log, LV_ALIGN_TOP_LEFT, 0, 14);
    S.ftp_log_next = 0;

    lv_timer_t *t = ui_screen_timer(content, update, 1000, nullptr);
    update(t);
    return lv_obj_get_screen(content);
}
