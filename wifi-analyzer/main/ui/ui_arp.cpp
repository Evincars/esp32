#include <cstdio>
#include <cstring>

#include "esp_attr.h"
#include "lwip/inet.h"
#include "ui.h"
#include "wifi_arp.h"
#include "wifi_mgr.h"

static struct {
    lv_obj_t *dd, *sw_two, *state, *v_victim, *v_gw, *v_sent, *btn, *btn_lbl;
    lan_host_t hosts[LAN_MAX_HOSTS]; /* selectable (non-self, non-gateway) hosts */
    int n;
    uint32_t seen_gen;
} S EXT_RAM_BSS_ATTR;

static void ip_str(uint32_t ip_net, char *out, size_t cap)
{
    uint32_t h = ntohl(ip_net);
    snprintf(out, cap, "%lu.%lu.%lu.%lu", (unsigned long)((h >> 24) & 0xff),
             (unsigned long)((h >> 16) & 0xff), (unsigned long)((h >> 8) & 0xff),
             (unsigned long)(h & 0xff));
}

static void fill_dropdown(void)
{
    lan_host_t all[LAN_MAX_HOSTS];
    int total = wifi_mgr_lan_hosts(all, LAN_MAX_HOSTS);
    S.n = 0;
    char opts[LAN_MAX_HOSTS * 18];
    int k = 0;
    opts[0] = 0;
    for (int i = 0; i < total; i++) {
        if (all[i].is_self || all[i].is_gateway) continue;
        S.hosts[S.n] = all[i];
        char ip[20];
        ip_str(all[i].ip, ip, sizeof(ip));
        k += snprintf(opts + k, sizeof(opts) - k, "%s%s", S.n ? "\n" : "", ip);
        S.n++;
    }
    if (S.n == 0)
        strcpy(opts, wifi_mgr_lan_scanning(nullptr) ? "scanning..." : "no hosts - Rescan LAN");
    lv_dropdown_set_options(S.dd, opts);
}

static void update(lv_timer_t *)
{
    if (!wifi_arp_running() && wifi_mgr_lan_gen() != S.seen_gen) {
        S.seen_gen = wifi_mgr_lan_gen();
        fill_dropdown();
    }
    wifi_arp_status_t st;
    wifi_arp_status(&st);
    bool on = st.running;
    lv_label_set_text(S.state, on ? (st.two_way ? "MITM (two-way)" : "Poisoning") : "Idle");
    lv_obj_set_style_text_color(S.state, on ? UI_COL_BAD : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.btn_lbl, on ? "Stop" : "Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);

    char ip[20];
    if (on) {
        ip_str(st.victim_ip, ip, sizeof(ip));
        lv_label_set_text(S.v_victim, ip);
        ip_str(st.gateway_ip, ip, sizeof(ip));
        lv_label_set_text(S.v_gw, ip);
    } else {
        lv_label_set_text(S.v_victim, "-");
        lv_label_set_text(S.v_gw, "-");
    }
    lv_label_set_text_fmt(S.v_sent, "%lu", (unsigned long)st.packets);

    if (on) {
        lv_obj_add_state(S.dd, LV_STATE_DISABLED);
        lv_obj_add_state(S.sw_two, LV_STATE_DISABLED);
    } else {
        lv_obj_remove_state(S.dd, LV_STATE_DISABLED);
        lv_obj_remove_state(S.sw_two, LV_STATE_DISABLED);
    }
}

static void do_start(void)
{
    int sel = lv_dropdown_get_selected(S.dd);
    if (sel < 0 || sel >= S.n) {
        ui_toast("Pick a victim host first", UI_COL_BAD);
        return;
    }
    bool two = lv_obj_has_state(S.sw_two, LV_STATE_CHECKED);
    if (!wifi_arp_start(S.hosts[sel].ip, S.hosts[sel].mac, two))
        ui_toast("Could not start (not connected?)", UI_COL_BAD);
    update(nullptr);
}

static void on_toggle(lv_event_t *)
{
    if (wifi_arp_running()) {
        wifi_arp_stop();
        update(nullptr);
    } else if (wifi_mgr_state() != WIFI_ST_CONNECTED) {
        ui_toast("Join a Wi-Fi network first", UI_COL_BAD);
    } else {
        ui_confirm("ARP spoofing",
                   "Forges ARP replies so the victim's gateway traffic is redirected to this "
                   "device. With no forwarding set up, the victim's internet is cut while active "
                   "(a MITM foothold). Caches are healed on Stop. Authorized testing only.",
                   "Start", UI_COL_BAD, do_start);
    }
}

static void on_rescan(lv_event_t *)
{
    if (wifi_mgr_state() != WIFI_ST_CONNECTED) {
        ui_toast("Join a Wi-Fi network first", UI_COL_BAD);
        return;
    }
    wifi_mgr_lan_scan_start();
    ui_toast("Scanning LAN...", UI_COL_ACCENT);
}

#define ARP_INFO \
    "What it does: puts this device in the middle of another LAN host's internet connection, so " \
    "its traffic flows through (or, here, stops at) the ESP32 instead of going straight to the " \
    "router.\n\n" \
    "Hosts on a LAN find each other's MAC address (the hardware address of a network card) with ARP " \
    "- the Address Resolution Protocol, which has no authentication: any host can claim any IP. " \
    "This screen repeatedly tells the victim that the gateway's IP (the router) is at this device's " \
    "MAC, and two-way, tells the gateway that the victim's IP is here too, so the victim's upstream " \
    "packets are steered to the ESP32 - the classic man-in-the-middle (MITM) position.\n\n" \
    "No IP forwarding is set up, so while it runs the victim's traffic stops here and its internet " \
    "is effectively cut (a foothold / disruption, not transparent relaying); pair it with the " \
    "Sniffer to observe. On Stop the true MAC/IP bindings are re-advertised so the caches heal and " \
    "the LAN recovers.\n\n" \
    "Pick a victim from the LAN host list (run Rescan LAN, or the Network screen, to populate it). " \
    "Works only on your own local network. Authorized testing only."

lv_obj_t *ui_arp_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("ARP spoof", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);

    lv_obj_t *caprow = lv_obj_create(content);
    lv_obj_remove_style_all(caprow);
    lv_obj_set_width(caprow, LV_PCT(100));
    lv_obj_set_height(caprow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(caprow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(caprow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_caption(caprow, "VICTIM HOST");
    ui_info_btn(caprow, "ARP spoofing", ARP_INFO);

    S.dd = lv_dropdown_create(content);
    lv_obj_set_width(S.dd, LV_PCT(100));
    fill_dropdown();
    S.seen_gen = wifi_mgr_lan_gen();

    lv_obj_t *drow = lv_obj_create(content);
    lv_obj_remove_style_all(drow);
    lv_obj_set_width(drow, LV_PCT(100));
    lv_obj_set_height(drow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(drow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(drow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_label(drow, &lv_font_montserrat_12, UI_COL_TEXT, "Two-way (poison gateway too)");
    S.sw_two = lv_switch_create(drow);
    lv_obj_add_state(S.sw_two, LV_STATE_CHECKED);

    lv_obj_t *rescan = ui_button_outline(content, "Rescan LAN");
    lv_obj_set_width(rescan, LV_PCT(100));
    lv_obj_add_event_cb(rescan, on_rescan, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *card = ui_card(content);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    S.state = ui_kv_row(card, "State");
    S.v_victim = ui_kv_row(card, "Victim");
    S.v_gw = ui_kv_row(card, "Gateway");
    S.v_sent = ui_kv_row(card, "Replies sent");

    lv_obj_t *warn = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "Redirects a LAN host's gateway traffic to this device; its internet "
                              "is cut while active. Heals on Stop. Your network only. Tap the i above.");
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
