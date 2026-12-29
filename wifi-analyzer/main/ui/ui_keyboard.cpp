#include <cstdio>
#include <cstring>

#include "ui.h"
#include "wifi_mgr.h"

#define TA_H 32

static struct {
    lv_obj_t *ta;
    lv_obj_t *eye;
    ui_text_done_cb_t on_done;
    void *user;
    char text[65];
} S;

/* the keyboard layer (a sheet over the current screen), nullptr when closed */
static lv_obj_t *s_layer;

static char s_flow_ssid[33];
static bool s_flow_hidden;

void ui_text_input_close(void)
{
    if (!s_layer) return;
    ui_sheet_close(s_layer); /* async: usually called from the keyboard's own event */
    s_layer = nullptr;
    S.ta = S.eye = nullptr;
}

static void on_layer_delete(lv_event_t *e)
{
    if (lv_event_get_target(e) != s_layer) return; /* an older layer finishing its async delete */
    s_layer = nullptr;
    S.ta = S.eye = nullptr;
}

static void on_kb_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY && S.ta) {
        strlcpy(S.text, lv_textarea_get_text(S.ta), sizeof(S.text));
        /* the callback navigates, closes the layer, or leaves it open (bad input) */
        if (S.on_done) S.on_done(S.text, S.user);
    } else if (code == LV_EVENT_CANCEL) {
        ui_text_input_close(); /* back to whatever was open below */
    }
}

static void on_eye_clicked(lv_event_t *)
{
    if (!S.ta || !S.eye) return;
    bool hidden = lv_textarea_get_password_mode(S.ta);
    lv_textarea_set_password_mode(S.ta, !hidden);
    lv_label_set_text(lv_obj_get_child(S.eye, 0), hidden ? LV_SYMBOL_EYE_CLOSE : LV_SYMBOL_EYE_OPEN);
}

void ui_text_input(const char *title, const char *placeholder, const char *initial, bool password,
                   ui_text_done_cb_t on_done, void *user, ui_screen_id_t)
{
    if (s_layer) ui_text_input_close(); /* a flow asking for the next field */
    memset(&S, 0, sizeof(S));
    S.on_done = on_done;
    S.user = user;

    /* a sheet on the screen that is showing: Back, the X and Cancel close only
       the keyboard, so a settings sheet underneath is still there */
    lv_obj_t *body = ui_sheet(lv_screen_active(), title);
    lv_obj_t *layer = lv_obj_get_parent(body);
    s_layer = layer;
    lv_obj_add_event_cb(layer, on_layer_delete, LV_EVENT_DELETE, nullptr);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(body, 6, 0);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);

    S.ta = lv_textarea_create(body); /* the theme gives it the rounded field look */
    lv_textarea_set_one_line(S.ta, true);
    lv_textarea_set_max_length(S.ta, 64);
    lv_textarea_set_placeholder_text(S.ta, placeholder);
    lv_textarea_set_password_mode(S.ta, password);
    lv_textarea_set_password_show_time(S.ta, 900); /* briefly show each typed character */
    lv_textarea_set_text(S.ta, initial ? initial : "");
    lv_obj_set_height(S.ta, TA_H);
    lv_obj_set_flex_grow(S.ta, 1);
    lv_obj_set_style_text_font(S.ta, &lv_font_montserrat_14, 0);
    lv_obj_set_style_pad_ver(S.ta, 7, 0);
    lv_obj_set_style_pad_hor(S.ta, 8, 0);
    lv_obj_set_style_border_color(S.ta, UI_COL_ACCENT, LV_PART_CURSOR | LV_STATE_FOCUSED);
    lv_obj_add_state(S.ta, LV_STATE_FOCUSED); /* shows the blinking cursor */

    if (password) {
        S.eye = ui_button_outline(body, LV_SYMBOL_EYE_OPEN);
        lv_obj_set_size(S.eye, 36, TA_H);
        lv_obj_set_style_text_color(lv_obj_get_child(S.eye, 0), UI_COL_ACCENT, 0);
        lv_obj_add_event_cb(S.eye, on_eye_clicked, LV_EVENT_CLICKED, nullptr);
    }

    lv_obj_t *kb = lv_keyboard_create(layer); /* styled by the theme */
    lv_obj_set_size(kb, LV_PCT(100), 240 - UI_HEADER_H - TA_H - 12);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_popovers(kb, true);
    lv_keyboard_set_textarea(kb, S.ta);
    lv_obj_set_style_bg_color(kb, UI_COL_ACCENT, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(kb, UI_COL_ON_FILL, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_add_event_cb(kb, on_kb_event, LV_EVENT_READY, nullptr);
    lv_obj_add_event_cb(kb, on_kb_event, LV_EVENT_CANCEL, nullptr);
    ui_anim_enter(kb, 60);
}

/* ---------------- connect flow ---------------- */

static void do_connect(const char *ssid, const char *pass)
{
    wifi_mgr_connect(ssid, pass);
    ui_go(UI_SCR_NETWORK);
}

static void on_password(const char *text, void *)
{
    if (!s_flow_hidden && text[0] == 0) {
        ui_toast("Enter the network password", UI_COL_ACCENT);
        return;
    }
    size_t len = strlen(text);
    if (len > 0 && len < 8 && len != 5 && len != 13) { /* 5/13 = WEP keys */
        ui_toast("WPA passwords have at least 8 characters", UI_COL_ACCENT);
        return;
    }
    do_connect(s_flow_ssid, text);
}

static void ask_password(ui_screen_id_t back_to)
{
    char known[65] = "";
    wifi_mgr_known_password(s_flow_ssid, known, sizeof(known));
    char title[48];
    snprintf(title, sizeof(title), "%.28s", s_flow_ssid);
    ui_text_input(title, s_flow_hidden ? "Password (empty = open)" : "Password", known, true, on_password, nullptr,
                  back_to);
}

static void on_hidden_ssid(const char *text, void *)
{
    if (text[0] == 0) {
        ui_toast("Enter the network name", UI_COL_ACCENT);
        return;
    }
    strlcpy(s_flow_ssid, text, sizeof(s_flow_ssid));
    ask_password(UI_SCR_NETWORK);
}

void ui_connect_flow(const char *ssid, bool needs_password)
{
    s_flow_hidden = ssid[0] == 0;
    if (s_flow_hidden) {
        ui_text_input("Hidden network", "Network name (SSID)", "", false, on_hidden_ssid, nullptr,
                      UI_SCR_NETWORK);
        return;
    }
    strlcpy(s_flow_ssid, ssid, sizeof(s_flow_ssid));
    if (needs_password) ask_password(UI_SCR_SCANNER);
    else do_connect(s_flow_ssid, "");
}
