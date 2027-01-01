#include <cstdio>
#include <cstring>

#include "bt_mgr.h"
#include "esp_attr.h"
#include "ui.h"

/* Built-in DuckyScript demo payloads (the web server can POST a custom one). */
typedef struct {
    const char *name;
    const char *script;
} payload_t;

static const payload_t PAYLOADS[] = {
    {"Type a test line",
     "DELAY 400\n"
     "STRING Hello from an ESP32-S3 BLE keyboard.\n"},
    {"Windows: Notepad note",
     "DELAY 400\n"
     "GUI r\n"
     "DELAY 400\n"
     "STRING notepad\n"
     "ENTER\n"
     "DELAY 800\n"
     "STRING This keyboard was not plugged in.\n"},
    {"Windows: open a URL",
     "DELAY 400\n"
     "GUI r\n"
     "DELAY 400\n"
     "STRING https://example.com\n"
     "ENTER\n"},
    {"macOS: Spotlight note",
     "DELAY 400\n"
     "GUI SPACE\n"
     "DELAY 500\n"
     "STRING TextEdit\n"
     "ENTER\n"
     "DELAY 900\n"
     "STRING Hello from a BLE keyboard.\n"},
    {"Lock the screen (Win)",
     "DELAY 400\n"
     "GUI l\n"},
};
#define PAYLOAD_COUNT ((int)(sizeof(PAYLOADS) / sizeof(PAYLOADS[0])))

static struct {
    lv_obj_t *dd, *state, *v_host, *v_keys, *v_name, *btn, *btn_lbl;
} S EXT_RAM_BSS_ATTR;

static void update(lv_timer_t *)
{
    badble_status_t st;
    bt_badble_status(&st);
    bool on = st.active;
    lv_label_set_text(S.state, bt_badble_state_str(st.state));
    lv_obj_set_style_text_color(S.state, on ? UI_COL_BAD : UI_COL_TEXT_DIM, 0);
    lv_label_set_text(S.btn_lbl, on ? "Stop" : "Start");
    lv_obj_set_style_bg_color(S.btn, on ? UI_COL_BAD : UI_COL_ACCENT, 0);

    lv_label_set_text(S.v_host, st.notify_ready ? "subscribed" : (on ? "waiting" : "-"));
    lv_label_set_text_fmt(S.v_keys, "%lu / %lu", (unsigned long)st.keys_sent, (unsigned long)st.total_keys);
    lv_label_set_text(S.v_name, st.adv_name);

    if (on) lv_obj_add_state(S.dd, LV_STATE_DISABLED);
    else lv_obj_remove_state(S.dd, LV_STATE_DISABLED);
}

static void do_start(void)
{
    int sel = lv_dropdown_get_selected(S.dd);
    if (sel < 0 || sel >= PAYLOAD_COUNT) sel = 0;
    if (!bt_badble_start(PAYLOADS[sel].script, "BLE Keyboard"))
        ui_toast("Could not start (BLE busy?)", UI_COL_BAD);
    update(nullptr);
}

static void on_toggle(lv_event_t *)
{
    if (bt_badble_running()) {
        bt_badble_stop();
        update(nullptr);
    } else {
        ui_confirm("Bad BLE",
                   "Advertises as a Bluetooth keyboard. When a phone or PC pairs and accepts it, "
                   "the chosen DuckyScript is typed automatically. Only act on devices you own or "
                   "are authorized to test.",
                   "Start", UI_COL_BAD, do_start);
    }
}

#define BADBLE_INFO \
    "What it does: turns the ESP32-S3 into a wireless keyboard and, once a phone or PC accepts it, " \
    "auto-types a scripted sequence of keystrokes - enough to open a run box, launch an app or " \
    "paste a command, hands-free.\n\n" \
    "It advertises as a standard HID-over-GATT peripheral (HID-over-GATT: the Bluetooth LE profile " \
    "every BLE keyboard/mouse uses to send \"input reports\" to a host). Once a host pairs - Just " \
    "Works, i.e. no PIN or on-screen confirmation - and subscribes to the input report, it plays " \
    "back a DuckyScript (the same keystroke-injection language as a USB Rubber Ducky) over the air.\n\n" \
    "Supported: REM (comment), STRING (type text), DELAY <ms>, DEFAULTDELAY, ENTER/TAB/ESC/SPACE/" \
    "BACKSPACE/DELETE, arrow keys, HOME/END/PAGEUP/PAGEDOWN, CAPSLOCK, F1-F12, and GUI (the " \
    "Windows/Command key) / CTRL / ALT / SHIFT combos (US layout). Pick a built-in payload here, " \
    "or POST a custom script from the web Tools tab.\n\n" \
    "Whether a target accepts an unattended keyboard depends on its pairing policy; modern phones " \
    "usually prompt first. Authorized testing only."

lv_obj_t *ui_badble_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("Bad BLE", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);

    lv_obj_t *caprow = lv_obj_create(content);
    lv_obj_remove_style_all(caprow);
    lv_obj_set_width(caprow, LV_PCT(100));
    lv_obj_set_height(caprow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(caprow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(caprow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    ui_caption(caprow, "PAYLOAD");
    ui_info_btn(caprow, "Bad BLE", BADBLE_INFO);

    S.dd = lv_dropdown_create(content);
    lv_obj_set_width(S.dd, LV_PCT(100));
    char opts[512];
    int k = 0;
    opts[0] = 0;
    for (int i = 0; i < PAYLOAD_COUNT; i++)
        k += snprintf(opts + k, sizeof(opts) - k, "%s%s", i ? "\n" : "", PAYLOADS[i].name);
    lv_dropdown_set_options(S.dd, opts);

    lv_obj_t *card = ui_card(content);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    S.state = ui_kv_row(card, "State");
    S.v_host = ui_kv_row(card, "Host");
    S.v_keys = ui_kv_row(card, "Keys sent");
    S.v_name = ui_kv_row(card, "Advertised as");

    lv_obj_t *warn = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "Acts as a BLE keyboard and types a payload once a host pairs. Only on "
                              "devices you own or may test. POST a custom script from the web. Tap i above.");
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
