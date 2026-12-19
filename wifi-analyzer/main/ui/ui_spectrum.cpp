#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "sniffer.h"
#include "spectrum.h"
#include "ui.h"

/* 2.4 GHz activity: live bars per channel on top, a waterfall (time runs down) below. */

#define COL_W 23
#define WF_W (SPEC_CH * COL_W)
#define WF_ROW_H 2
#define WF_ROWS 42
#define WF_H (WF_ROWS * WF_ROW_H)
#define BAR_H 52

enum { VIEW_AIRTIME, VIEW_SIGNAL, VIEW_INTERF, VIEW_COUNT };
static int s_view = VIEW_AIRTIME; /* survives screen rebuilds */
static const char *VIEW_NAMES[VIEW_COUNT] = {"Airtime", "Signal", "Interf."};

static struct {
    lv_obj_t *btn, *view_btn, *state, *canvas, *summary;
    lv_obj_t *bar[SPEC_CH], *peak[SPEC_CH], *val[SPEC_CH], *chl[SPEC_CH];
    uint32_t shown_sweeps;
} S;

static spec_status_t *W;     /* status copy, PSRAM */
static uint16_t *s_canvas_buf; /* RGB565 waterfall, PSRAM, kept between visits */

/* 0..100 for the current view */
static int cell_value(int view, uint8_t busy, int8_t rssi, uint8_t interf)
{
    switch (view) {
    case VIEW_SIGNAL: return rssi <= -100 ? 0 : std::min(100, (rssi + 100) * 100 / 70); /* -100..-30 dBm */
    case VIEW_INTERF: return interf;
    default: return std::min(100, busy * 2); /* airtime above 50 % is saturated anyway */
    }
}

static void draw_waterfall(void)
{
    if (!s_canvas_buf) return;
    const spec_status_t &st = *W;
    lv_color_t bg = UI_COL_CARD;
    uint16_t bg16 = lv_color_to_u16(bg);
    for (int r = 0; r < WF_ROWS; r++) {
        /* row 0 = newest sweep */
        bool have = r < st.nhist;
        int idx = (st.head - 1 - r + SPEC_HIST * 2) % SPEC_HIST;
        for (int c = 0; c < SPEC_CH; c++) {
            uint16_t px = bg16;
            if (have) {
                int v = cell_value(s_view, st.busy_hist[idx][c], st.rssi_hist[idx][c], st.interf_hist[idx][c]);
                px = lv_color_to_u16(ui_heat_color(v * 255 / 100));
            }
            for (int y = 0; y < WF_ROW_H; y++) {
                uint16_t *line = s_canvas_buf + (r * WF_ROW_H + y) * WF_W + c * COL_W;
                for (int x = 0; x < COL_W - 1; x++) line[x] = px;
                line[COL_W - 1] = bg16; /* 1 px gap between channels */
            }
        }
    }
    lv_obj_invalidate(S.canvas);
}

static void update(lv_timer_t *)
{
    spectrum_status(W);
    const spec_status_t &st = *W;
    bool on = st.running;
    lv_label_set_text(lv_obj_get_child(S.btn, 0), on ? LV_SYMBOL_STOP " Stop" : LV_SYMBOL_PLAY " Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);

    if (!on && !st.sweeps) {
        lv_label_set_text(S.state, "Stopped");
    } else if (on && !st.sweeps) {
        lv_label_set_text(S.state, "First sweep...");
    } else {
        lv_label_set_text_fmt(S.state, "%s  %lu.%lu s/sweep  #%lu", st.scan_mode ? "bg scan" : "hopping",
                              (unsigned long)(st.sweep_ms / 1000), (unsigned long)(st.sweep_ms / 100 % 10),
                              (unsigned long)st.sweeps);
    }

    for (int i = 0; i < SPEC_CH; i++) {
        const spec_ch_t &c = st.ch[i];
        int v = cell_value(s_view, c.busy, c.rssi_max, c.interf);
        lv_bar_set_value(S.bar[i], st.sweeps ? std::max(v, 2) : 0, LV_ANIM_ON);
        lv_obj_set_style_bg_color(S.bar[i], ui_heat_color(std::max(v, 25) * 255 / 100), LV_PART_INDICATOR);
        int pk = s_view == VIEW_AIRTIME ? std::min(100, st.peak[i] * 2) : v;
        lv_obj_set_y(S.peak[i], BAR_H - BAR_H * pk / 100);
        lv_obj_set_style_opa(S.peak[i], s_view == VIEW_AIRTIME && st.sweeps ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        if (!st.sweeps) lv_label_set_text(S.val[i], "");
        else if (s_view == VIEW_SIGNAL) lv_label_set_text_fmt(S.val[i], "%d", c.rssi_max <= -100 ? 0 : c.rssi_max);
        else if (s_view == VIEW_INTERF) lv_label_set_text_fmt(S.val[i], "%d", c.interf);
        else lv_label_set_text_fmt(S.val[i], "%d", c.busy);
        lv_obj_set_style_text_color(S.chl[i], st.home_ch == i + 1 ? UI_COL_GOOD : UI_COL_TEXT_DIM, 0);
    }

    if (st.sweeps != S.shown_sweeps && (st.sweeps || S.shown_sweeps == UINT32_MAX)) {
        S.shown_sweeps = st.sweeps;
        draw_waterfall();
        if (!st.sweeps) return;
        /* one-line verdict: quietest of the non-overlapping channels, worst interference */
        int best = 0, worst = -1;
        const int CLEAN[3] = {1, 6, 11};
        for (int k = 0; k < 3; k++) {
            int i = CLEAN[k] - 1;
            if (!best || st.ch[i].busy + st.ch[i].aps * 3 < st.ch[best - 1].busy + st.ch[best - 1].aps * 3) best = i + 1;
        }
        for (int i = 0; i < SPEC_CH; i++) {
            if (st.ch[i].interf >= 25 && (worst < 0 || st.ch[i].interf > st.ch[worst].interf)) worst = i;
        }
        if (worst >= 0)
            lv_label_set_text_fmt(S.summary, "Best: ch %d    " LV_SYMBOL_WARNING " interference on ch %d (%d%%, noise %d dBm)", best,
                                  worst + 1, st.ch[worst].interf, st.ch[worst].noise);
        else
            lv_label_set_text_fmt(S.summary, "Best of 1/6/11: ch %d    no non-Wi-Fi interference seen", best);
    }
}

static void on_toggle(lv_event_t *)
{
    if (spectrum_running()) {
        spectrum_stop();
    } else {
        bool air = sniffer_running() && sniffer_mode() == SNIFF_MODE_AIR;
        if (!spectrum_start()) ui_toast("Could not start the sweep", UI_COL_BAD);
        else if (air) ui_toast("802.11 capture stopped (radio in use)", UI_COL_ACCENT);
    }
    update(nullptr);
}

static void on_view(lv_event_t *)
{
    s_view = (s_view + 1) % VIEW_COUNT;
    lv_label_set_text(lv_obj_get_child(S.view_btn, 0), VIEW_NAMES[s_view]);
    S.shown_sweeps = UINT32_MAX;
    update(nullptr);
}

lv_obj_t *ui_spectrum_create(void)
{
    memset(&S, 0, sizeof(S));
    if (!W) W = (spec_status_t *)heap_caps_calloc(1, sizeof(spec_status_t), MALLOC_CAP_SPIRAM);
    if (!s_canvas_buf) s_canvas_buf = (uint16_t *)heap_caps_calloc(WF_W * WF_H, 2, MALLOC_CAP_SPIRAM);
    lv_obj_t *content = ui_screen_create("Spectrum 2.4 GHz", true);
    lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);

    S.state = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_obj_align(S.state, LV_ALIGN_TOP_LEFT, 0, 6);

    S.view_btn = ui_button_outline(content, VIEW_NAMES[s_view]);
    lv_obj_set_size(S.view_btn, 62, 22);
    lv_obj_set_style_pad_all(S.view_btn, 0, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(S.view_btn, 0), &lv_font_montserrat_12, 0);
    lv_obj_align(S.view_btn, LV_ALIGN_TOP_RIGHT, -72, 0);
    lv_obj_add_event_cb(S.view_btn, on_view, LV_EVENT_CLICKED, nullptr);

    S.btn = ui_button(content, "", UI_COL_ACCENT);
    lv_obj_set_size(S.btn, 68, 22);
    lv_obj_set_style_pad_all(S.btn, 0, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(S.btn, 0), &lv_font_montserrat_12, 0);
    lv_obj_align(S.btn, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_add_event_cb(S.btn, on_toggle, LV_EVENT_CLICKED, nullptr);

    /* bars: one column per channel */
    const int x0 = (308 - WF_W) / 2, y0 = 38;
    for (int i = 0; i < SPEC_CH; i++) {
        int x = x0 + i * COL_W;
        S.val[i] = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT, "");
        lv_obj_set_width(S.val[i], COL_W);
        lv_obj_set_style_text_align(S.val[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(S.val[i], x, y0 - 13);

        lv_obj_t *b = lv_bar_create(content);
        lv_obj_set_size(b, COL_W - 5, BAR_H);
        lv_obj_set_pos(b, x + 2, y0);
        lv_bar_set_range(b, 0, 100);
        lv_obj_set_style_radius(b, 2, 0);
        lv_obj_set_style_radius(b, 2, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(b, UI_COL_CARD, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_anim_duration(b, 300, 0);
        S.bar[i] = b;

        lv_obj_t *pk = lv_obj_create(b);
        lv_obj_remove_style_all(pk);
        lv_obj_set_size(pk, COL_W - 5, 2);
        lv_obj_set_style_bg_color(pk, UI_COL_TEXT, 0);
        lv_obj_set_style_bg_opa(pk, LV_OPA_COVER, 0);
        lv_obj_add_flag(pk, LV_OBJ_FLAG_IGNORE_LAYOUT);
        S.peak[i] = pk;

        char n[4];
        snprintf(n, sizeof(n), "%d", i + 1);
        S.chl[i] = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM, n);
        lv_obj_set_width(S.chl[i], COL_W);
        lv_obj_set_style_text_align(S.chl[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(S.chl[i], x, y0 + BAR_H + 1);
    }

    /* waterfall */
    S.canvas = lv_canvas_create(content);
    if (s_canvas_buf) lv_canvas_set_buffer(S.canvas, s_canvas_buf, WF_W, WF_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(S.canvas, x0, y0 + BAR_H + 15);
    lv_obj_t *t_now = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "now");
    lv_obj_set_pos(t_now, 0, y0 + BAR_H + 15);
    lv_obj_add_flag(t_now, LV_OBJ_FLAG_HIDDEN); /* no room beside a full-width waterfall */

    S.summary = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT, "");
    lv_label_set_long_mode(S.summary, LV_LABEL_LONG_DOT);
    lv_obj_set_width(S.summary, LV_PCT(100));
    lv_obj_align(S.summary, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    S.shown_sweeps = UINT32_MAX;
    if (!spectrum_running()) {
        lv_label_set_text(S.summary, "Bars: now. Waterfall: newest sweep on top. Wi-Fi stays connected.");
    }
    lv_timer_t *t = ui_screen_timer(content, update, 250, nullptr);
    update(t);
    return lv_obj_get_screen(content);
}
