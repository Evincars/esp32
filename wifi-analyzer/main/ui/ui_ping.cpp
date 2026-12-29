#include <algorithm>
#include <cstdio>
#include <cstring>

#include "netping.h"
#include "ui.h"
#include "wifi_mgr.h"

/* Standalone Ping screen (its own dashboard tile). Thin presentation over the
   shared netping module, which the Sniffer's ping sheet and the web use too. */

static struct {
    lv_obj_t *target_lbl, *val[4], *rtt, *chart, *log, *run;
    lv_chart_series_t *ser;
    uint32_t shown_lines;
} S;

static char s_target[64]; /* survives the keyboard round-trip */

static void refresh(lv_timer_t *)
{
    netping_status_t st;
    netping_status(&st);

    lv_label_set_text_fmt(S.target_lbl, "%s", st.ip[0] ? st.ip : s_target[0] ? s_target : "no target");

    uint32_t lost = st.sent > st.received ? st.sent - st.received : 0;
    unsigned loss = st.sent ? (unsigned)(lost * 100 / st.sent) : 0;
    lv_label_set_text_fmt(S.val[0], "%lu", (unsigned long)st.sent);
    lv_label_set_text_fmt(S.val[1], "%lu", (unsigned long)st.received);
    lv_label_set_text_fmt(S.val[2], "%u%%", loss);
    lv_obj_set_style_text_color(S.val[2], !st.sent ? UI_COL_TEXT_DIM : loss == 0 ? UI_COL_GOOD : loss < 50 ? UI_COL_ACCENT : UI_COL_BAD, 0);
    if (st.received) lv_label_set_text_fmt(S.val[3], "%lu", (unsigned long)(st.sum_ms / st.received));
    else lv_label_set_text(S.val[3], "-");

    if (st.error[0]) lv_label_set_text(S.rtt, st.error);
    else if (st.resolving) lv_label_set_text_fmt(S.rtt, "resolving %s...", st.target);
    else if (st.received)
        lv_label_set_text_fmt(S.rtt, "rtt min %lu / avg %lu / max %lu ms   last %lu ms, ttl %d",
                              (unsigned long)st.min_ms, (unsigned long)(st.sum_ms / st.received),
                              (unsigned long)st.max_ms, (unsigned long)st.last_ms, st.last_ttl);
    else lv_label_set_text(S.rtt, st.running ? "waiting for replies..." : "enter a target and press Ping");
    lv_obj_set_style_text_color(S.rtt, st.error[0] ? UI_COL_BAD : UI_COL_TEXT_DIM, 0);

    int maxv = 10;
    for (int i = 0; i < st.nhist; i++) maxv = std::max<int>(maxv, st.hist[i]);
    lv_chart_set_range(S.chart, LV_CHART_AXIS_PRIMARY_Y, 0, maxv + maxv / 5);
    for (int i = 0; i < NETPING_HIST; i++) {
        int k = i - (NETPING_HIST - st.nhist);
        int v = k >= 0 ? st.hist[k] : LV_CHART_POINT_NONE;
        lv_chart_set_value_by_id(S.chart, S.ser, i, v < 0 ? LV_CHART_POINT_NONE : v);
    }
    lv_chart_refresh(S.chart);

    if (st.total_lines != S.shown_lines) {
        S.shown_lines = st.total_lines;
        char buf[NETPING_LOG * NETPING_LINE];
        size_t k = 0;
        buf[0] = 0;
        for (int i = 0; i < st.nlines; i++)
            k += snprintf(buf + k, sizeof(buf) - k, "%s%s", i ? "\n" : "", st.lines[i]);
        lv_label_set_text(S.log, buf);
    }

    bool active = st.running || st.resolving;
    lv_label_set_text(lv_obj_get_child(S.run, 0), active ? LV_SYMBOL_STOP "  Stop" : LV_SYMBOL_PLAY "  Ping");
    lv_obj_set_style_bg_color(S.run, active ? UI_COL_BAD : UI_COL_ACCENT, 0);
}

static void on_target_done(const char *text, void *)
{
    if (text && text[0]) strlcpy(s_target, text, sizeof(s_target));
    ui_go(UI_SCR_PING);
}

static void on_target(lv_event_t *)
{
    netping_stop();
    ui_text_input("Ping target", "IP address or host name", s_target, false, on_target_done, nullptr, UI_SCR_PING);
}

static void on_run(lv_event_t *)
{
    if (netping_active()) {
        netping_stop();
    } else {
        if (!s_target[0]) { on_target(nullptr); return; }
        const char *err = netping_start(s_target, 100);
        if (err) ui_toast(err, UI_COL_BAD);
    }
    refresh(nullptr);
}

lv_obj_t *ui_ping_create(void)
{
    memset(&S, 0, sizeof(S));
    /* default the target to the gateway, like the web does */
    if (!s_target[0]) {
        wifi_conn_info_t info;
        if (wifi_mgr_conn_info(&info)) snprintf(s_target, sizeof(s_target), IPSTR, IP2STR(&info.ip.gw));
    }

    lv_obj_t *content = ui_screen_create("Ping", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);

    /* target row */
    lv_obj_t *trow = lv_obj_create(content);
    lv_obj_remove_style_all(trow);
    lv_obj_set_size(trow, LV_PCT(100), 28);
    lv_obj_set_flex_flow(trow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(trow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(trow, 6, 0);
    lv_obj_t *tcap = ui_label(trow, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "Target:");
    (void)tcap;
    S.target_lbl = ui_label(trow, &lv_font_montserrat_14, UI_COL_ACCENT, "no target");
    lv_label_set_long_mode(S.target_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(S.target_lbl, 1);
    lv_obj_t *edit = ui_button_outline(trow, LV_SYMBOL_EDIT);
    lv_obj_set_size(edit, 40, 26);
    lv_obj_add_event_cb(edit, on_target, LV_EVENT_CLICKED, nullptr);

    /* sent / received / loss / avg tiles */
    lv_obj_t *tiles = lv_obj_create(content);
    lv_obj_remove_style_all(tiles);
    lv_obj_set_size(tiles, LV_PCT(100), 40);
    lv_obj_set_flex_flow(tiles, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(tiles, 4, 0);
    static const char *CAPS[4] = {"SENT", "RECEIVED", "LOSS", "AVG MS"};
    for (int i = 0; i < 4; i++) {
        lv_obj_t *c = ui_card(tiles);
        lv_obj_set_height(c, 40);
        lv_obj_set_flex_grow(c, 1);
        lv_obj_set_style_pad_all(c, 3, 0);
        lv_obj_t *cap = ui_label(c, &lv_font_montserrat_10, UI_COL_TEXT_DIM, CAPS[i]);
        lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
        S.val[i] = ui_label(c, &lv_font_montserrat_16, i == 1 ? UI_COL_GOOD : UI_COL_TEXT, "-");
        lv_obj_align(S.val[i], LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    }

    S.rtt = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.rtt, LV_LABEL_LONG_DOT);
    lv_obj_set_width(S.rtt, LV_PCT(100));

    S.chart = lv_chart_create(content);
    lv_obj_set_size(S.chart, LV_PCT(100), 50);
    lv_chart_set_type(S.chart, LV_CHART_TYPE_BAR);
    lv_chart_set_point_count(S.chart, NETPING_HIST);
    lv_chart_set_div_line_count(S.chart, 2, 0);
    lv_obj_set_style_bg_color(S.chart, UI_COL_CARD, 0);
    lv_obj_set_style_border_color(S.chart, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(S.chart, 1, 0);
    lv_obj_set_style_radius(S.chart, UI_RADIUS, 0);
    lv_obj_set_style_pad_all(S.chart, 3, 0);
    lv_obj_set_style_pad_column(S.chart, 2, 0);
    lv_obj_set_style_line_color(S.chart, UI_COL_BORDER, LV_PART_MAIN);
    S.ser = lv_chart_add_series(S.chart, UI_COL_GOOD, LV_CHART_AXIS_PRIMARY_Y);

    /* log */
    lv_obj_t *lcard = ui_card(content);
    lv_obj_set_size(lcard, LV_PCT(100), 58);
    lv_obj_set_style_pad_all(lcard, 6, 0);
    lv_obj_set_scroll_dir(lcard, LV_DIR_VER);
    S.log = ui_label(lcard, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.log, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(S.log, LV_PCT(100));

    S.run = ui_button(content, "", UI_COL_ACCENT);
    lv_obj_set_size(S.run, LV_PCT(100), 26);
    lv_obj_add_event_cb(S.run, on_run, LV_EVENT_CLICKED, nullptr);

    lv_timer_t *t = ui_screen_timer(content, refresh, 500, nullptr);
    refresh(t);
    return lv_obj_get_screen(content);
}
