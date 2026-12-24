#include <cstdio>
#include <cstring>

#include "app_settings.h"
#include "ftp_server.h"
#include "sdcard.h"
#include "ui.h"
#include "wifi_mgr.h"

/* Standalone FTP-server screen (its own dashboard tile, like SSH). Shows the
   running state, the credentials FileZilla needs, the address, a start/stop
   button, a start-at-boot switch and the shared server log. */

static struct {
    lv_obj_t *state, *addr, *creds, *hint, *btn, *btn_lbl;
    lv_obj_t *v_sessions, *v_active, *v_up, *v_down;
    lv_obj_t *log;
    uint32_t log_next;
} S;

static void fmt_bytes(char *out, size_t n, uint64_t b)
{
    if (b >= 1024ull * 1024 * 1024) snprintf(out, n, "%.1f GB", b / 1e9);
    else if (b >= 1024ull * 1024) snprintf(out, n, "%.1f MB", b / 1e6);
    else if (b >= 1024) snprintf(out, n, "%.1f KB", b / 1e3);
    else snprintf(out, n, "%u B", (unsigned)b);
}

static void update(lv_timer_t *)
{
    ftp_stats_t f;
    ftp_server_stats(&f);
    wifi_conn_info_t info;
    bool up = wifi_mgr_conn_info(&info);

    lv_label_set_text(S.state, f.running ? "Running" : "Stopped");
    lv_obj_set_style_text_color(S.state, f.running ? UI_COL_GOOD : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.btn_lbl, f.running ? "Stop" : "Start");
    lv_obj_set_style_bg_color(S.btn, f.running ? UI_COL_BAD : UI_COL_ACCENT, 0);

    if (f.running && up) lv_label_set_text_fmt(S.addr, "ftp://" IPSTR ":%u", IP2STR(&info.ip.ip), f.port);
    else if (f.running) lv_label_set_text(S.addr, "waiting for an IP address");
    else lv_label_set_text(S.addr, "-");

    lv_label_set_text_fmt(S.creds, "user %s   pass %s", g_settings.ftp_user, g_settings.ftp_pass);

    sd_status_t sd;
    sdcard_status(&sd);
    if (!sd.mounted) lv_label_set_text(S.hint, "No SD card mounted - insert a card (see the SD card tile).");
    else lv_label_set_text(S.hint, "Connect with FileZilla or the dashboard's Files tab. Tap User/Pass to change.");

    lv_label_set_text_fmt(S.v_sessions, "%lu", (unsigned long)f.sessions);
    lv_label_set_text_fmt(S.v_active, "%u%s%s", f.active, f.last_client[0] ? "  " : "", f.last_client);
    char b[24];
    fmt_bytes(b, sizeof(b), f.bytes_up);
    lv_label_set_text(S.v_up, b);
    fmt_bytes(b, sizeof(b), f.bytes_down);
    lv_label_set_text(S.v_down, b);

    if (S.log) {
        char lines[12 * FTP_LOG_LINE];
        uint32_t next = S.log_next;
        int n = ftp_server_logs(S.log_next, lines, 12, &next);
        if (n > 0) {
            char buf[12 * (FTP_LOG_LINE + 1) + 1];
            const char *prev = lv_label_get_text(S.log);
            size_t off = 0;
            int keep_start = n > 8 ? n - 8 : 0;
            if (keep_start == 0 && prev && prev[0] && strcmp(prev, "no events yet") != 0) {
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
                lv_label_set_text(S.log, buf);
            }
        }
        S.log_next = next;
    }
}

static void on_toggle(lv_event_t *)
{
    if (ftp_server_running()) {
        ftp_server_stop();
    } else {
        sd_status_t sd;
        sdcard_status(&sd);
        if (!sd.mounted) { ui_toast("Insert an SD card first", UI_COL_BAD); return; }
        if (!ftp_server_start()) ui_toast("Could not start FTP (port busy?)", UI_COL_BAD);
    }
    update(nullptr);
}

static void on_autostart(lv_event_t *e)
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
    ui_text_input("FTP user", "username", g_settings.ftp_user, false, on_user_done, nullptr, UI_SCR_FTP);
}

static void on_pass_tap(lv_event_t *)
{
    ui_text_input("FTP password", "password", g_settings.ftp_pass, false, on_pass_done, nullptr, UI_SCR_FTP);
}

lv_obj_t *ui_ftp_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("FTP server", true);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);

    /* ---- status card ---- */
    lv_obj_t *card = ui_card(content);
    lv_obj_set_size(card, LV_PCT(100), 96);
    lv_obj_set_style_pad_all(card, 8, 0);

    lv_obj_t *cap = ui_caption(card, "FTP SERVER (SD CARD)");
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
    S.state = ui_label(card, &lv_font_montserrat_16, UI_COL_TEXT, "");
    lv_obj_align(S.state, LV_ALIGN_TOP_LEFT, 0, 14);
    S.addr = ui_label(card, &lv_font_montserrat_12, UI_COL_ACCENT, "");
    lv_label_set_long_mode(S.addr, LV_LABEL_LONG_DOT);
    lv_obj_set_width(S.addr, LV_PCT(95));
    lv_obj_align(S.addr, LV_ALIGN_TOP_LEFT, 0, 38);
    S.creds = ui_label(card, &lv_font_montserrat_12, UI_COL_TEXT, "");
    lv_label_set_long_mode(S.creds, LV_LABEL_LONG_DOT);
    lv_obj_set_width(S.creds, LV_PCT(95));
    lv_obj_align(S.creds, LV_ALIGN_TOP_LEFT, 0, 58);
    S.hint = ui_label(card, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(S.hint, LV_PCT(95));
    lv_obj_align(S.hint, LV_ALIGN_TOP_LEFT, 0, 76);

    /* ---- stats card ---- */
    lv_obj_t *info = ui_card(content);
    lv_obj_set_size(info, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
    S.v_sessions = ui_kv_row(info, "Connections");
    S.v_active = ui_kv_row(info, "Active / last");
    S.v_up = ui_kv_row(info, "Uploaded");
    S.v_down = ui_kv_row(info, "Downloaded");

    /* ---- controls row: User / Pass / Start-Stop ---- */
    lv_obj_t *crow = lv_obj_create(content);
    lv_obj_remove_style_all(crow);
    lv_obj_set_size(crow, LV_PCT(100), 30);
    lv_obj_set_flex_flow(crow, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(crow, 6, 0);
    lv_obj_t *fu = ui_button_outline(crow, "User");
    lv_obj_set_size(fu, 64, 28);
    lv_obj_add_event_cb(fu, on_user_tap, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *fp = ui_button_outline(crow, "Pass");
    lv_obj_set_size(fp, 64, 28);
    lv_obj_add_event_cb(fp, on_pass_tap, LV_EVENT_CLICKED, nullptr);

    S.btn = ui_button(crow, "", UI_COL_ACCENT);
    S.btn_lbl = lv_obj_get_child(S.btn, 0);
    lv_obj_set_height(S.btn, 28);
    lv_obj_set_flex_grow(S.btn, 1);
    lv_obj_add_event_cb(S.btn, on_toggle, LV_EVENT_CLICKED, nullptr);

    /* ---- autostart switch ---- */
    lv_obj_t *srow = lv_obj_create(content);
    lv_obj_remove_style_all(srow);
    lv_obj_set_size(srow, LV_PCT(100), 24);
    lv_obj_set_flex_flow(srow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(srow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(srow, 8, 0);
    lv_obj_t *sw = lv_switch_create(srow);
    lv_obj_set_size(sw, 40, 22);
    if (g_settings.ftp_autostart) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, on_autostart, LV_EVENT_VALUE_CHANGED, nullptr);
    ui_label(srow, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "start FTP at boot");

    /* ---- shared server log ---- */
    lv_obj_t *lcard = ui_card(content);
    lv_obj_set_size(lcard, LV_PCT(100), 120);
    lv_obj_set_style_pad_all(lcard, 8, 0);
    lv_obj_t *lcap = ui_caption(lcard, "SERVER LOG (FTP + FILE OPS)");
    lv_obj_align(lcap, LV_ALIGN_TOP_LEFT, 0, 0);
    S.log = ui_label(lcard, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "no events yet");
    lv_label_set_long_mode(S.log, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(S.log, LV_PCT(96));
    lv_obj_align(S.log, LV_ALIGN_TOP_LEFT, 0, 14);
    S.log_next = 0;

    lv_timer_t *t = ui_screen_timer(content, update, 1000, nullptr);
    update(t);
    return lv_obj_get_screen(content);
}
