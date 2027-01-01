#include <cstdio>
#include <cstring>

#include "ui.h"
#include "wifi_attack.h"
#include "wifi_mgr.h"
#include "esp_attr.h"

static struct {
    lv_obj_t *dd, *state, *btn, *btn_lbl, *v_frames, *v_pps, *v_ch, *warn, *sw_all;
    wifi_ap_record_t aps[WIFI_MAX_APS];
    int ap_count;
    uint32_t seen_gen;
} S EXT_RAM_BSS_ATTR;

static wifi_deauth_target_t s_tg[WIFI_MAX_APS];

static void fill_dropdown(void)
{
    S.ap_count = wifi_mgr_get_aps(S.aps, WIFI_MAX_APS);
    char opts[WIFI_MAX_APS * 40];
    int n = 0;
    opts[0] = 0;
    if (S.ap_count == 0) {
        strcpy(opts, wifi_mgr_scanning() ? "scanning..." : "no APs - run Scanner");
    } else {
        for (int i = 0; i < S.ap_count; i++) {
            const char *ss = (const char *)S.aps[i].ssid;
            n += snprintf(opts + n, sizeof(opts) - n, "%s%s (ch%d)", i ? "\n" : "",
                          ss[0] ? ss : "<hidden>", S.aps[i].primary);
        }
    }
    lv_dropdown_set_options(S.dd, opts);
}

static void update(lv_timer_t *)
{
    if (!wifi_attack_deauth_running() && wifi_mgr_scan_gen() != S.seen_gen) {
        S.seen_gen = wifi_mgr_scan_gen();
        fill_dropdown();
    }
    attack_status_t st;
    wifi_attack_deauth_status(&st);
    bool on = st.running;
    lv_label_set_text(S.state, on ? "Flooding" : "Idle");
    lv_obj_set_style_text_color(S.state, on ? UI_COL_BAD : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.btn_lbl, on ? "Stop" : "Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);
    lv_label_set_text_fmt(S.v_frames, "%lu", (unsigned long)st.frames);
    lv_label_set_text_fmt(S.v_pps, "%lu/s", (unsigned long)st.pps);
    lv_label_set_text_fmt(S.v_ch, "%d", st.channel);
    bool all = S.sw_all && lv_obj_has_state(S.sw_all, LV_STATE_CHECKED);
    if (on || all) lv_obj_add_state(S.dd, LV_STATE_DISABLED);
    else lv_obj_remove_state(S.dd, LV_STATE_DISABLED);
    if (S.sw_all) {
        if (on) lv_obj_add_state(S.sw_all, LV_STATE_DISABLED);
        else lv_obj_remove_state(S.sw_all, LV_STATE_DISABLED);
    }
}

static void do_start(void)
{
    if (S.sw_all && lv_obj_has_state(S.sw_all, LV_STATE_CHECKED)) {
        if (S.ap_count < 1) {
            ui_toast("No APs - run Scanner", UI_COL_BAD);
            return;
        }
        int n = S.ap_count > ATTACK_MAX_TARGETS ? ATTACK_MAX_TARGETS : S.ap_count;
        for (int i = 0; i < n; i++) {
            memcpy(s_tg[i].bssid, S.aps[i].bssid, 6);
            s_tg[i].channel = S.aps[i].primary;
        }
        if (!wifi_attack_deauth_all_start(s_tg, n))
            ui_toast("Could not start", UI_COL_BAD);
        update(nullptr);
        return;
    }
    int sel = lv_dropdown_get_selected(S.dd);
    if (sel < 0 || sel >= S.ap_count) {
        ui_toast("Pick a target AP first", UI_COL_BAD);
        return;
    }
    const wifi_ap_record_t *ap = &S.aps[sel];
    if (!wifi_attack_deauth_start(ap->bssid, ap->primary, nullptr))
        ui_toast("Could not start", UI_COL_BAD);
    update(nullptr);
}

static void on_toggle(lv_event_t *)
{
    if (wifi_attack_deauth_running()) {
        wifi_attack_deauth_stop();
        update(nullptr);
    } else {
        ui_confirm("Deauth flood",
                   "Disconnects clients from the selected AP (or every nearby AP in flood-all "
                   "mode). Only use on networks you are authorized to test. This drops your own "
                   "Wi-Fi link.",
                   "Start", UI_COL_BAD, do_start);
    }
}

#define DEAUTH_INFO \
    "A deauthentication flood sends forged 802.11 \"deauth\" and \"disassociate\" " \
    "management frames that claim to come from the access point, telling its clients " \
    "they have been disconnected. The ESP32 does not need to be joined to the network - " \
    "these frames are unencrypted management frames any radio can transmit on the AP's " \
    "channel.\n\n" \
    "It knocks devices off the Wi-Fi; they usually reconnect within seconds, so this is " \
    "disruption, not a lasting takeover. Because the firmware transmits on the target's " \
    "channel, your own Wi-Fi link drops while the flood runs.\n\n" \
    "Modern networks defeat it: clients and routers with 802.11w (Protected Management " \
    "Frames / PMF) - standard on WPA3 and common on recent WPA2 - sign management frames " \
    "and silently ignore the forgeries, so they cannot be kicked off.\n\n" \
    "Only run this against networks you own or are explicitly authorized to test. In many " \
    "places jamming or disrupting others' networks is illegal."

lv_obj_t *ui_deauth_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("Deauth", true);
    /* flex column so nothing overlaps; scrolls if it runs past the screen */
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);

    /* caption row with an info button on the right */
    lv_obj_t *caprow = lv_obj_create(content);
    lv_obj_remove_style_all(caprow);
    lv_obj_set_width(caprow, LV_PCT(100));
    lv_obj_set_height(caprow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(caprow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(caprow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_caption(caprow, "TARGET ACCESS POINT");
    ui_info_btn(caprow, "Deauth flood", DEAUTH_INFO);

    S.dd = lv_dropdown_create(content);
    lv_obj_set_width(S.dd, LV_PCT(100));
    fill_dropdown();
    S.seen_gen = wifi_mgr_scan_gen();

    /* flood-all toggle: deauth every scanned AP, hopping channels */
    lv_obj_t *allrow = lv_obj_create(content);
    lv_obj_remove_style_all(allrow);
    lv_obj_set_width(allrow, LV_PCT(100));
    lv_obj_set_height(allrow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(allrow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(allrow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_label(allrow, &lv_font_montserrat_12, UI_COL_TEXT, "Flood all nearby APs");
    S.sw_all = lv_switch_create(allrow);

    lv_obj_t *card = ui_card(content);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    S.state = ui_kv_row(card, "State");
    S.v_frames = ui_kv_row(card, "Frames sent");
    S.v_pps = ui_kv_row(card, "Rate");
    S.v_ch = ui_kv_row(card, "Channel");

    S.warn = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                      "Deauth + disassoc flood on the AP's channel. Routers/clients with 802.11w "
                      "(PMF) - common on WPA3 and modern WPA2 - ignore these frames and cannot be "
                      "knocked off. Tap the i above for details. This drops your own Wi-Fi link.");
    lv_label_set_long_mode(S.warn, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(S.warn, LV_PCT(100));

    S.btn = ui_button(content, "", UI_COL_ACCENT);
    S.btn_lbl = lv_obj_get_child(S.btn, 0);
    lv_obj_set_size(S.btn, LV_PCT(100), 28);
    lv_obj_add_event_cb(S.btn, on_toggle, LV_EVENT_CLICKED, nullptr);

    lv_timer_t *t = ui_screen_timer(content, update, 500, nullptr);
    update(t);
    return lv_obj_get_screen(content);
}
