#include <cstdio>
#include <cstring>

#include "bt_mgr.h"
#include "ui.h"

static struct {
    lv_obj_t *dd, *state, *v_mode, *v_ads, *btn, *btn_lbl;
} S;

static void update(lv_timer_t *)
{
    bool on = bt_spam_running();
    lv_label_set_text(S.state, on ? "Spamming" : bt_ready() ? "Idle" : "BLE not ready");
    lv_obj_set_style_text_color(S.state, on ? UI_COL_BAD : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.btn_lbl, on ? "Stop" : "Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);
    lv_label_set_text(S.v_mode, on ? BT_SPAM_NAMES[bt_spam_mode()] : BT_SPAM_NAMES[lv_dropdown_get_selected(S.dd)]);
    lv_label_set_text_fmt(S.v_ads, "%lu", (unsigned long)bt_spam_count());
    if (on) lv_obj_add_state(S.dd, LV_STATE_DISABLED);
    else lv_obj_remove_state(S.dd, LV_STATE_DISABLED);
}

static void do_start(void)
{
    if (!bt_ready()) {
        ui_toast("BLE not ready", UI_COL_BAD);
        return;
    }
    if (!bt_spam_start(lv_dropdown_get_selected(S.dd)))
        ui_toast("Could not start", UI_COL_BAD);
    update(nullptr);
}

static void on_toggle(lv_event_t *)
{
    if (bt_spam_running()) {
        bt_spam_stop();
        update(nullptr);
    } else {
        ui_confirm("BLE spam",
                   "Floods the air with crafted BLE adverts so nearby phones and PCs flash "
                   "pairing/\"device nearby\" prompts. Disruptive; authorized testing only. Many "
                   "recent iOS/Android builds ignore it.",
                   "Start", UI_COL_BAD, do_start);
    }
}

#define BLESPAM_INFO \
    "Phones and PCs watch for BLE adverts from accessories and pop a quick \"connect?\" card " \
    "when a known kind appears nearby: Apple proximity pairing (AirPods-style cards on iOS), " \
    "Microsoft Swift Pair (Windows toasts) and Google Fast Pair (Android half-sheets).\n\n" \
    "This mode forges those adverts in a tight loop, each from a fresh random Bluetooth address, " \
    "so screens around you keep flashing the prompt. It is pure nuisance - nothing pairs or is " \
    "accessed - and it only affects the radios, not Wi-Fi.\n\n" \
    "Coverage depends entirely on the target's OS version: Apple and Google have patched much of " \
    "this, so newer devices may show nothing. \"All\" rotates through the three formats.\n\n" \
    "Broadcasting spoofed device adverts can be illegal or against venue rules. Authorized " \
    "testing only."

lv_obj_t *ui_blespam_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("BLE spam", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);

    lv_obj_t *caprow = lv_obj_create(content);
    lv_obj_remove_style_all(caprow);
    lv_obj_set_width(caprow, LV_PCT(100));
    lv_obj_set_height(caprow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(caprow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(caprow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_caption(caprow, "TARGET PLATFORM");
    ui_info_btn(caprow, "BLE spam", BLESPAM_INFO);

    S.dd = lv_dropdown_create(content);
    lv_obj_set_width(S.dd, LV_PCT(100));
    lv_dropdown_set_options(S.dd, "Apple iOS\nWindows SwiftPair\nAndroid FastPair\nAll");
    lv_dropdown_set_selected(S.dd, BT_SPAM_ALL);

    lv_obj_t *card = ui_card(content);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    S.state = ui_kv_row(card, "State");
    S.v_mode = ui_kv_row(card, "Mode");
    S.v_ads = ui_kv_row(card, "Ads sent");

    lv_obj_t *warn = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "Forges Apple/Windows/Android pairing adverts to pop prompts nearby. "
                              "Newer OS builds ignore it. Uses BLE only, not Wi-Fi. Tap the i above "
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
