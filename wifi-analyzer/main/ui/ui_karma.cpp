#include <cstdio>
#include <cstring>

#include "ui.h"
#include "wifi_attack.h"

static struct {
    lv_obj_t *dd, *state, *v_detail, *v_frames, *v_ch, *btn, *btn_lbl;
} S;

static void update(lv_timer_t *)
{
    attack_status_t ks, ps;
    wifi_attack_karma_status(&ks);
    wifi_attack_probe_status(&ps);
    bool on = ks.running || ps.running;

    lv_label_set_text(S.state, ks.running ? "Karma lure" : ps.running ? "Probe flood" : "Idle");
    lv_obj_set_style_text_color(S.state, on ? UI_COL_BAD : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.btn_lbl, on ? "Stop" : "Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);

    if (ks.running) lv_label_set_text_fmt(S.v_detail, "%d SSIDs probed", wifi_attack_karma_ssids());
    else if (ps.running) lv_label_set_text_fmt(S.v_detail, "%lu/s", (unsigned long)ps.pps);
    else lv_label_set_text(S.v_detail, "-");

    uint32_t frames = ks.running ? ks.frames : ps.frames;
    uint8_t ch = ks.running ? ks.channel : ps.channel;
    lv_label_set_text_fmt(S.v_frames, "%lu", (unsigned long)frames);
    lv_label_set_text_fmt(S.v_ch, "%d", ch);

    if (on) lv_obj_add_state(S.dd, LV_STATE_DISABLED);
    else lv_obj_remove_state(S.dd, LV_STATE_DISABLED);
}

static void do_start(void)
{
    int mode = lv_dropdown_get_selected(S.dd); /* 0 = karma, 1 = probe flood */
    bool ok = (mode == 0) ? wifi_attack_karma_start() : wifi_attack_probe_start("WiFi", 0);
    if (!ok) ui_toast("Could not start (radio busy?)", UI_COL_BAD);
    update(nullptr);
}

static void on_toggle(lv_event_t *)
{
    if (wifi_attack_karma_running()) {
        wifi_attack_karma_stop();
        update(nullptr);
    } else if (wifi_attack_probe_running()) {
        wifi_attack_probe_stop();
        update(nullptr);
    } else {
        ui_confirm("Probe / Karma",
                   "Karma answers clients' probe requests with a matching fake AP; Probe flood "
                   "sprays probe requests for many SSIDs. Both take over the radio and drop your "
                   "own Wi-Fi link. Authorized testing only.",
                   "Start", UI_COL_BAD, do_start);
    }
}

#define KARMA_INFO \
    "When Wi-Fi is on, phones and laptops quietly ask the air \"is <network> here?\" for every " \
    "network they remember - a directed probe request.\n\n" \
    "Karma (probe-response lure) listens for those requests and instantly answers each one with " \
    "a beacon + probe response for exactly that SSID, so a device looking for a remembered open " \
    "network sees \"its\" network here and may auto-join. It hops channels 1/6/11 while it " \
    "listens.\n\n" \
    "Probe flood does the opposite: it transmits probe requests for a long list of common SSIDs " \
    "from ever-changing MAC addresses, filling nearby scanners and Wi-Fi trackers with phantom " \
    "clients.\n\n" \
    "Both transmit on the shared channels, so your own Wi-Fi link drops while they run. Only use " \
    "on networks and devices you are authorized to test."

lv_obj_t *ui_karma_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("Probe / Karma", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);

    lv_obj_t *caprow = lv_obj_create(content);
    lv_obj_remove_style_all(caprow);
    lv_obj_set_width(caprow, LV_PCT(100));
    lv_obj_set_height(caprow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(caprow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(caprow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_caption(caprow, "MODE");
    ui_info_btn(caprow, "Probe / Karma", KARMA_INFO);

    S.dd = lv_dropdown_create(content);
    lv_obj_set_width(S.dd, LV_PCT(100));
    lv_dropdown_set_options(S.dd, "Karma (probe-response lure)\nProbe flood");

    lv_obj_t *card = ui_card(content);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    S.state = ui_kv_row(card, "State");
    S.v_detail = ui_kv_row(card, "Detail");
    S.v_frames = ui_kv_row(card, "Frames sent");
    S.v_ch = ui_kv_row(card, "Channel");

    lv_obj_t *warn = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "Karma lures clients by answering their probes; Probe flood sprays "
                              "fake probe requests. Both drop your own Wi-Fi link. Tap the i above "
                              "for details.");
    lv_label_set_long_mode(warn, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(warn, LV_PCT(100));

    S.btn = ui_button(content, "", UI_COL_ACCENT);
    S.btn_lbl = lv_obj_get_child(S.btn, 0);
    lv_obj_set_size(S.btn, LV_PCT(100), 28);
    lv_obj_add_event_cb(S.btn, on_toggle, LV_EVENT_CLICKED, nullptr);

    lv_timer_t *t = ui_screen_timer(content, update, 500, nullptr);
    update(t);
    return lv_obj_get_screen(content);
}
