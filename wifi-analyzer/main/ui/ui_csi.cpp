#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "ui.h"
#include "wifi_csi.h"

#define HEAT_PX 3 /* canvas pixels per time step */
#define HEAT_W (CSI_HEAT_LEN * HEAT_PX)
#define HEAT_H CSI_SC

static const int RATES[] = {0, 10, 25, 50, 100};
#define RATE_COUNT (int)(sizeof(RATES) / sizeof(RATES[0]))

static struct {
    lv_obj_t *btn, *calib, *rate_dd, *slider, *status, *chart, *canvas;
    lv_obj_t *m_val, *m_chip, *p_val, *p_chip, *m_card, *p_card;
    lv_chart_series_t *s_motion, *s_presence, *s_thr;
} S;

static csi_status_t *W;
static uint16_t *s_heat_buf; /* RGB565, PSRAM, kept between visits */

static void chip(lv_obj_t *c, const char *text, lv_color_t col, bool filled)
{
    lv_label_set_text(c, text);
    lv_obj_set_style_text_color(c, filled ? UI_COL_ON_FILL : col, 0);
    lv_obj_set_style_bg_color(c, col, 0);
    lv_obj_set_style_bg_opa(c, filled ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(c, col, 0);
}

static void draw_heat(const csi_status_t &st)
{
    if (!s_heat_buf) return;
    for (int t = 0; t < CSI_HEAT_LEN; t++) {
        int idx = (st.heat_head + t) % CSI_HEAT_LEN; /* oldest on the left */
        for (int sc = 0; sc < CSI_SC; sc++) {
            /* amplitude relative to the frame mean: 128 = mean; stretch 64..192 to the ramp */
            int v = std::clamp((st.heat[idx][sc] - 64) * 2, 0, 255);
            uint16_t px = lv_color_to_u16(ui_heat_color(v));
            uint16_t *row = s_heat_buf + sc * HEAT_W + t * HEAT_PX;
            for (int x = 0; x < HEAT_PX; x++) row[x] = px;
        }
    }
    lv_obj_invalidate(S.canvas);
}

static void update(lv_timer_t *)
{
    csi_status_t &st = *W;
    wifi_csi_status(&st);
    bool on = st.running;

    lv_label_set_text(lv_obj_get_child(S.btn, 0), on ? LV_SYMBOL_STOP " Stop" : LV_SYMBOL_PLAY " Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);
    if (on && st.connected) lv_obj_remove_state(S.calib, LV_STATE_DISABLED);
    else lv_obj_add_state(S.calib, LV_STATE_DISABLED);

    /* status line */
    if (!on) {
        lv_label_set_text(S.status, "Stopped. Start, then leave the room for ~8 s while it calibrates.");
        lv_obj_set_style_text_color(S.status, UI_COL_TEXT_DIM, 0);
    } else if (!st.connected) {
        lv_label_set_text(S.status, LV_SYMBOL_WARNING " Connect to Wi-Fi - CSI comes from the AP's frames");
        lv_obj_set_style_text_color(S.status, UI_COL_BAD, 0);
    } else if (st.calibrating) {
        lv_label_set_text_fmt(S.status, "Calibrating %d%% - keep still / leave the room   %d Hz", st.calib_pct, st.rate_hz);
        lv_obj_set_style_text_color(S.status, UI_COL_ACCENT, 0);
    } else {
        int ok = st.pings_sent ? (int)(st.pings_ok * 100 / st.pings_sent) : 0;
        char gen[32];
        if (st.traffic_hz) snprintf(gen, sizeof(gen), "ping %d/s %d%% ok", st.traffic_hz, ok);
        else snprintf(gen, sizeof(gen), "no ping traffic");
        lv_label_set_text_fmt(S.status, "%d CSI/s  %d sc  %d dBm  %s%s", st.rate_hz, st.subcarriers, st.rssi, gen,
                              st.rate_hz < 15 ? "  - LOW RATE" : "");
        lv_obj_set_style_text_color(S.status, st.rate_hz < 15 ? UI_COL_ACCENT : UI_COL_TEXT_DIM, 0);
    }

    /* the two gauges */
    lv_label_set_text_fmt(S.m_val, "%d", st.motion);
    lv_label_set_text_fmt(S.p_val, "%d", st.presence);
    bool ready = on && st.calibrated && !st.calibrating;
    if (!ready) {
        chip(S.m_chip, on ? (st.calibrating ? "LEARNING" : "WAIT") : "OFF", UI_COL_TEXT_DIM, false);
        chip(S.p_chip, on ? (st.calibrating ? "LEARNING" : "WAIT") : "OFF", UI_COL_TEXT_DIM, false);
    } else {
        chip(S.m_chip, st.moving ? "MOVING" : "STILL", st.moving ? UI_COL_BAD : UI_COL_GOOD, st.moving);
        chip(S.p_chip, st.present ? "PERSON" : "EMPTY", st.present ? UI_COL_ACCENT : UI_COL_GOOD, st.present);
    }
    lv_obj_set_style_border_color(S.m_card, ready && st.moving ? UI_COL_BAD : UI_COL_BORDER, 0);
    lv_obj_set_style_border_color(S.p_card, ready && st.present ? UI_COL_ACCENT : UI_COL_BORDER, 0);

    for (int i = 0; i < CSI_WAVE_LEN; i++) {
        int idx = (st.wave_head + i) % CSI_WAVE_LEN;
        lv_chart_set_value_by_id(S.chart, S.s_motion, i, st.wave[idx]);
        lv_chart_set_value_by_id(S.chart, S.s_presence, i, st.pwave[idx]);
        lv_chart_set_value_by_id(S.chart, S.s_thr, i, ready ? st.threshold : LV_CHART_POINT_NONE);
    }
    lv_chart_refresh(S.chart);
    if (on) draw_heat(st);
}

static void on_toggle(lv_event_t *)
{
    if (wifi_csi_running()) wifi_csi_stop();
    else if (!wifi_csi_start()) ui_toast("Could not start CSI", UI_COL_BAD);
    update(nullptr);
}

static void on_calibrate(lv_event_t *)
{
    wifi_csi_calibrate();
    ui_toast("Calibrating - keep still for 8 s", UI_COL_ACCENT);
}

static void on_slider(lv_event_t *e)
{
    wifi_csi_set_sensitivity(lv_slider_get_value(lv_event_get_target_obj(e)));
}

static void on_rate(lv_event_t *e)
{
    wifi_csi_set_traffic(RATES[lv_dropdown_get_selected(lv_event_get_target_obj(e))]);
}

static lv_obj_t *gauge(lv_obj_t *parent, const char *caption, lv_obj_t **val, lv_obj_t **chip_out)
{
    lv_obj_t *c = ui_card(parent);
    lv_obj_set_height(c, 46);
    lv_obj_set_flex_grow(c, 1);
    lv_obj_set_style_pad_all(c, 4, 0);
    lv_obj_t *cap = ui_label(c, &lv_font_montserrat_10, UI_COL_TEXT_DIM, caption);
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
    *val = ui_label(c, &lv_font_montserrat_20, UI_COL_TEXT, "0");
    lv_obj_align(*val, LV_ALIGN_BOTTOM_LEFT, 0, 2);
    lv_obj_t *ch = ui_label(c, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_obj_set_style_border_width(ch, 1, 0);
    lv_obj_set_style_radius(ch, UI_RADIUS_S, 0);
    lv_obj_set_style_pad_hor(ch, 4, 0);
    lv_obj_set_style_pad_ver(ch, 1, 0);
    lv_obj_align(ch, LV_ALIGN_RIGHT_MID, 0, 4);
    *chip_out = ch;
    return c;
}

lv_obj_t *ui_csi_create(void)
{
    memset(&S, 0, sizeof(S));
    if (!W) W = (csi_status_t *)heap_caps_calloc(1, sizeof(csi_status_t), MALLOC_CAP_SPIRAM);
    if (!s_heat_buf) s_heat_buf = (uint16_t *)heap_caps_calloc(HEAT_W * HEAT_H, 2, MALLOC_CAP_SPIRAM);
    lv_obj_t *content = ui_screen_create("CSI Radar", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 4, 0);

    /* gauges */
    lv_obj_t *row = lv_obj_create(content);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 46);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 4, 0);
    S.m_card = gauge(row, "MOTION", &S.m_val, &S.m_chip);
    S.p_card = gauge(row, "PRESENCE", &S.p_val, &S.p_chip);

    S.status = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.status, LV_LABEL_LONG_DOT);
    lv_obj_set_width(S.status, LV_PCT(100));

    /* score history: motion, presence and the detection threshold */
    S.chart = lv_chart_create(content);
    lv_obj_set_size(S.chart, LV_PCT(100), 58);
    lv_chart_set_type(S.chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(S.chart, CSI_WAVE_LEN);
    lv_chart_set_range(S.chart, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
    lv_chart_set_div_line_count(S.chart, 3, 0);
    lv_obj_set_style_bg_color(S.chart, UI_COL_CARD, 0);
    lv_obj_set_style_border_color(S.chart, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(S.chart, 1, 0);
    lv_obj_set_style_pad_all(S.chart, 2, 0);
    lv_obj_set_style_line_color(S.chart, UI_COL_BORDER, LV_PART_MAIN);
    lv_obj_set_style_line_width(S.chart, 2, LV_PART_ITEMS);
    lv_obj_set_style_size(S.chart, 0, 0, LV_PART_INDICATOR);
    S.s_thr = lv_chart_add_series(S.chart, UI_COL_TEXT_DIM, LV_CHART_AXIS_PRIMARY_Y);
    S.s_presence = lv_chart_add_series(S.chart, UI_COL_ACCENT, LV_CHART_AXIS_PRIMARY_Y);
    S.s_motion = lv_chart_add_series(S.chart, UI_COL_BAD, LV_CHART_AXIS_PRIMARY_Y);

    /* subcarrier heat map: time left to right, subcarrier -26..26 top to bottom */
    lv_obj_t *hc = ui_card(content);
    lv_obj_set_size(hc, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(hc, 3, 0);
    lv_obj_t *cap = ui_label(hc, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "SUBCARRIER\nAMPLITUDE\n\nrows = 52\nsubcarriers\n\ntime " LV_SYMBOL_RIGHT);
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
    S.canvas = lv_canvas_create(hc);
    if (s_heat_buf) lv_canvas_set_buffer(S.canvas, s_heat_buf, HEAT_W, HEAT_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_align(S.canvas, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_set_height(hc, HEAT_H + 8);

    /* controls */
    lv_obj_t *ctl = lv_obj_create(content);
    lv_obj_remove_style_all(ctl);
    lv_obj_set_size(ctl, LV_PCT(100), 28);
    lv_obj_set_flex_flow(ctl, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(ctl, 4, 0);
    S.btn = ui_button(ctl, "", UI_COL_ACCENT);
    lv_obj_set_size(S.btn, 80, 24);
    lv_obj_add_event_cb(S.btn, on_toggle, LV_EVENT_CLICKED, nullptr);
    S.calib = ui_button_outline(ctl, LV_SYMBOL_REFRESH " Calibrate");
    lv_obj_set_height(S.calib, 24);
    lv_obj_set_flex_grow(S.calib, 1);
    lv_obj_add_event_cb(S.calib, on_calibrate, LV_EVENT_CLICKED, nullptr);
    S.rate_dd = lv_dropdown_create(ctl);
    lv_dropdown_set_options(S.rate_dd, "No ping\n10 Hz\n25 Hz\n50 Hz\n100 Hz");
    int sel = 0;
    for (int i = 0; i < RATE_COUNT; i++) {
        if (RATES[i] == wifi_csi_traffic()) sel = i;
    }
    lv_dropdown_set_selected(S.rate_dd, sel);
    lv_obj_set_size(S.rate_dd, 84, 28);
    lv_obj_set_style_pad_ver(S.rate_dd, 5, 0);
    lv_obj_set_style_radius(S.rate_dd, UI_RADIUS_S, 0);
    lv_obj_set_style_bg_color(S.rate_dd, UI_COL_CARD, 0);
    lv_obj_set_style_border_color(S.rate_dd, UI_COL_BORDER, 0);
    lv_obj_set_style_text_font(S.rate_dd, &lv_font_montserrat_12, 0);
    lv_obj_add_event_cb(S.rate_dd, on_rate, LV_EVENT_VALUE_CHANGED, nullptr);

    lv_obj_t *srow = lv_obj_create(content);
    lv_obj_remove_style_all(srow);
    lv_obj_set_size(srow, LV_PCT(100), 22);
    lv_obj_t *scap = ui_label(srow, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "SENSITIVITY");
    lv_obj_align(scap, LV_ALIGN_LEFT_MID, 0, 0);
    S.slider = lv_slider_create(srow);
    lv_obj_set_size(S.slider, 200, 6);
    lv_obj_align(S.slider, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_slider_set_range(S.slider, 0, 100);
    lv_slider_set_value(S.slider, wifi_csi_sensitivity(), LV_ANIM_OFF);
    lv_obj_set_ext_click_area(S.slider, 10);
    lv_obj_add_event_cb(S.slider, on_slider, LV_EVENT_VALUE_CHANGED, nullptr);

    lv_obj_t *help = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "How it works: the board pings the gateway (10-100/s) so the AP keeps sending frames; "
                              "each frame's channel estimate (52 subcarriers) is normalized and de-spiked. MOTION = how "
                              "much consecutive frames disagree, PRESENCE = drift of the averaged profile from the "
                              "calibrated empty room. Pets, fans and moving curtains count as motion too.");
    lv_label_set_long_mode(help, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(help, LV_PCT(100));

    lv_timer_t *t = ui_screen_timer(content, update, 200, nullptr);
    update(t);
    return lv_obj_get_screen(content);
}
