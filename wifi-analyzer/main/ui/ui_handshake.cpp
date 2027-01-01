#include <cstdio>
#include <cstring>

#include "esp_attr.h"
#include "ui.h"
#include "wifi_attack.h"
#include "wifi_hs.h"
#include "wifi_mgr.h"

static struct {
    lv_obj_t *dd, *sw_deauth, *state, *v_eapol, *v_bursts, *v_file, *v_size, *btn, *btn_lbl;
    wifi_ap_record_t aps[WIFI_MAX_APS];
    int ap_count;
    uint32_t seen_gen;
} S EXT_RAM_BSS_ATTR;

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
    if (!wifi_hs_running() && wifi_mgr_scan_gen() != S.seen_gen) {
        S.seen_gen = wifi_mgr_scan_gen();
        fill_dropdown();
    }
    wifi_hs_status_t st;
    wifi_hs_status(&st);
    bool on = st.running;
    lv_label_set_text(S.state, on ? "Capturing" : "Idle");
    lv_obj_set_style_text_color(S.state, on ? UI_COL_BAD : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.btn_lbl, on ? "Stop" : "Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);
    lv_label_set_text_fmt(S.v_eapol, "%lu", (unsigned long)st.eapol);
    lv_label_set_text_fmt(S.v_bursts, "%lu", (unsigned long)st.bursts);
    const char *base = st.pcap_path[0] ? strrchr(st.pcap_path, '/') : nullptr;
    lv_label_set_text(S.v_file, st.pcap_path[0] ? (base ? base + 1 : st.pcap_path) : "-");
    if (st.pcap_bytes >= 1024 * 1024)
        lv_label_set_text_fmt(S.v_size, "%.1f MB", st.pcap_bytes / 1e6);
    else
        lv_label_set_text_fmt(S.v_size, "%.0f KB", st.pcap_bytes / 1024.0);
    if (on) {
        lv_obj_add_state(S.dd, LV_STATE_DISABLED);
        lv_obj_add_state(S.sw_deauth, LV_STATE_DISABLED);
    } else {
        lv_obj_remove_state(S.dd, LV_STATE_DISABLED);
        lv_obj_remove_state(S.sw_deauth, LV_STATE_DISABLED);
    }
}

static void do_start(void)
{
    int sel = lv_dropdown_get_selected(S.dd);
    if (sel < 0 || sel >= S.ap_count) {
        ui_toast("Pick a target AP first", UI_COL_BAD);
        return;
    }
    const wifi_ap_record_t *ap = &S.aps[sel];
    bool ad = lv_obj_has_state(S.sw_deauth, LV_STATE_CHECKED);
    if (!wifi_hs_start(ap->bssid, (const char *)ap->ssid, ap->primary, ad))
        ui_toast("Could not start (radio busy?)", UI_COL_BAD);
    update(nullptr);
}

static void on_toggle(lv_event_t *)
{
    if (wifi_hs_running()) {
        wifi_hs_stop();
        update(nullptr);
    } else {
        ui_confirm("Handshake capture",
                   "Locks monitor mode to the target's channel and records EAPOL frames - the "
                   "WPA 4-way handshake and PMKID - to a .pcap for offline analysis. Auto-deauth "
                   "briefly kicks clients so they re-handshake, which drops your own Wi-Fi link. "
                   "Authorized testing only.",
                   "Start", UI_COL_BAD, do_start);
    }
}

#define HS_INFO \
    "A WPA/WPA2 network proves a client knows the password with a four-message \"4-way " \
    "handshake\" exchanged when the client joins. Those EAPOL frames are not encrypted, so a " \
    "monitor-mode radio on the right channel can record them. With the handshake (or a single " \
    "PMKID from the first message) captured, the password can be attacked offline with a tool " \
    "like hashcat - nothing is cracked on the device.\n\n" \
    "This screen locks the sniffer to the chosen AP's channel, turns on the EAPOL filter and " \
    "writes every frame to a .pcap on your capture drive (flash or SD, per Settings). Turn on " \
    "Auto-deauth to briefly disconnect the AP's clients so they immediately reconnect and emit " \
    "a fresh handshake; that also drops your own Wi-Fi link.\n\n" \
    "Convert the .pcap with hcxpcapngtool and run hashcat offline. WPA3 / 802.11w networks " \
    "protect the handshake and resist this. Authorized testing only."

lv_obj_t *ui_handshake_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("Handshake", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);

    lv_obj_t *caprow = lv_obj_create(content);
    lv_obj_remove_style_all(caprow);
    lv_obj_set_width(caprow, LV_PCT(100));
    lv_obj_set_height(caprow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(caprow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(caprow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_caption(caprow, "TARGET ACCESS POINT");
    ui_info_btn(caprow, "Handshake capture", HS_INFO);

    S.dd = lv_dropdown_create(content);
    lv_obj_set_width(S.dd, LV_PCT(100));
    fill_dropdown();
    S.seen_gen = wifi_mgr_scan_gen();

    lv_obj_t *drow = lv_obj_create(content);
    lv_obj_remove_style_all(drow);
    lv_obj_set_width(drow, LV_PCT(100));
    lv_obj_set_height(drow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(drow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(drow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_label(drow, &lv_font_montserrat_12, UI_COL_TEXT, "Auto-deauth to force it");
    S.sw_deauth = lv_switch_create(drow);

    lv_obj_t *card = ui_card(content);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    S.state = ui_kv_row(card, "State");
    S.v_eapol = ui_kv_row(card, "EAPOL frames");
    S.v_bursts = ui_kv_row(card, "Deauth bursts");
    S.v_file = ui_kv_row(card, "File");
    S.v_size = ui_kv_row(card, "Size");

    lv_obj_t *warn = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "Records the 4-way handshake + PMKID to a .pcap for offline cracking "
                              "(hashcat). WPA3 / PMF resist it. Auto-deauth drops your Wi-Fi link. "
                              "Tap the i above for details.");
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
