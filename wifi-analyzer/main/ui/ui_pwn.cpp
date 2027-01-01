#include <cstdio>
#include <cstring>

#include "ui.h"
#include "wifi_pwn.h"

static struct {
    lv_obj_t *face, *state, *v_caught, *v_ch, *v_up, *v_file, *v_size, *btn, *btn_lbl;
} S;

static void update(lv_timer_t *)
{
    wifi_pwn_status_t st;
    wifi_pwn_status(&st);
    bool on = st.running;
    lv_label_set_text(S.face, wifi_pwn_face(st.mood));
    lv_obj_set_style_text_color(S.face, on ? (st.eapol ? UI_COL_GOOD : UI_COL_ACCENT) : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.state, on ? "Roaming" : "Idle");
    lv_obj_set_style_text_color(S.state, on ? UI_COL_GOOD : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.btn_lbl, on ? "Stop" : "Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);
    lv_label_set_text_fmt(S.v_caught, "%lu", (unsigned long)st.eapol);
    lv_label_set_text_fmt(S.v_ch, "%d", st.channel);
    lv_label_set_text_fmt(S.v_up, "%lu s", (unsigned long)st.uptime_s);
    const char *base = st.pcap_path[0] ? strrchr(st.pcap_path, '/') : nullptr;
    lv_label_set_text(S.v_file, st.pcap_path[0] ? (base ? base + 1 : st.pcap_path) : "-");
    if (st.pcap_bytes >= 1024 * 1024)
        lv_label_set_text_fmt(S.v_size, "%.1f MB", st.pcap_bytes / 1e6);
    else
        lv_label_set_text_fmt(S.v_size, "%.0f KB", st.pcap_bytes / 1024.0);
}

static void do_start(void)
{
    if (!wifi_pwn_start()) ui_toast("Could not start (radio busy?)", UI_COL_BAD);
    update(nullptr);
}

static void on_toggle(lv_event_t *)
{
    if (wifi_pwn_running()) {
        wifi_pwn_stop();
        update(nullptr);
    } else {
        ui_confirm("Pwnagotchi",
                   "Roams the channels in monitor mode and records WPA handshakes / PMKIDs to a "
                   ".pcap for offline analysis. Passive - it never transmits - but it drops your "
                   "own Wi-Fi link while monitoring. Authorized testing only.",
                   "Start", UI_COL_BAD, do_start);
    }
}

#define PWN_INFO \
    "A Pwnagotchi-style harvester just listens. It puts the radio in monitor mode and hops across " \
    "the 2.4 GHz channels, and whenever a device joins a WPA network nearby it records the EAPOL " \
    "handshake (and any PMKID) that is exchanged - straight into a .pcap on your capture drive.\n\n" \
    "It never transmits: no deauth, no fake APs. That makes it quiet and legal to run in more " \
    "places, but slower - it only catches a handshake when a client happens to (re)connect while " \
    "you are on that channel. Leave it roaming in a busy area and the captures add up.\n\n" \
    "The face just reflects activity. Convert the .pcap with hcxpcapngtool and attack it offline " \
    "with hashcat; nothing is cracked on the device. WPA3 / 802.11w resist capture. The monitor " \
    "mode drops your own Wi-Fi link while it runs. Authorized testing only."

lv_obj_t *ui_pwn_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("Pwnagotchi", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);

    lv_obj_t *caprow = lv_obj_create(content);
    lv_obj_remove_style_all(caprow);
    lv_obj_set_width(caprow, LV_PCT(100));
    lv_obj_set_height(caprow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(caprow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(caprow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_caption(caprow, "PASSIVE HANDSHAKE HARVEST");
    ui_info_btn(caprow, "Pwnagotchi", PWN_INFO);

    /* the mood face, big and centered */
    lv_obj_t *fcard = ui_card(content);
    lv_obj_set_width(fcard, LV_PCT(100));
    lv_obj_set_height(fcard, LV_SIZE_CONTENT);
    S.face = ui_label(fcard, &lv_font_montserrat_28, UI_COL_TEXT_DIM, "(-_-) zzz");
    lv_obj_set_width(S.face, LV_PCT(100));
    lv_obj_set_style_text_align(S.face, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_ver(S.face, 6, 0);

    lv_obj_t *card = ui_card(content);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    S.state = ui_kv_row(card, "State");
    S.v_caught = ui_kv_row(card, "EAPOL caught");
    S.v_ch = ui_kv_row(card, "Channel");
    S.v_up = ui_kv_row(card, "Uptime");
    S.v_file = ui_kv_row(card, "File");
    S.v_size = ui_kv_row(card, "Size");

    lv_obj_t *warn = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "Passive: only records handshakes clients emit while roaming, no TX. "
                              "Drops your Wi-Fi link. Tap the i above for details.");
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
