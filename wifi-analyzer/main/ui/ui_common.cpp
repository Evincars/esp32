#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "app_settings.h"
#include "board.h"
#include "boot_mode.h"
#include "resman.h"
#include "sysmon.h"
#include "time_sync.h"
#include "ui.h"
#include "wifi_mgr.h"
#include "src/themes/lv_theme_private.h"

/* ---------------- palettes ---------------- */

const ui_palette_t UI_PALETTES[UI_PALETTE_COUNT] = {
    {"Graphite", 0x0F1115, 0x0A0C0F, 0x171A20, 0x20242C, 0x2A2F38, 0xE6E8EC, 0x8A919C, 0x4C8DFF, 0x3CCB8B, 0xE5534B},
    {"Midnight", 0x0A1020, 0x070B16, 0x111A2E, 0x18233B, 0x24324F, 0xE2E8F4, 0x7E8BA5, 0x2BC4E0, 0x4ADE9A, 0xF06A6A},
    {"Ember", 0x14110F, 0x0E0C0A, 0x1D1916, 0x27221E, 0x3A322C, 0xEDE7E1, 0x9C9088, 0xF0A33A, 0x9CCB5A, 0xE5574A},
    {"Nord", 0x242933, 0x1E222A, 0x2E3440, 0x3B4252, 0x4C566A, 0xECEFF4, 0x929CB0, 0x88C0D0, 0xA3BE8C, 0xBF616A},
    {"Dracula", 0x1E1F29, 0x16171F, 0x282A36, 0x343746, 0x44475A, 0xF8F8F2, 0x9EA3C0, 0xBD93F9, 0x50FA7B, 0xFF5555},
    {"Ocean", 0x07131A, 0x040D12, 0x0D1E28, 0x132A37, 0x1F3B4C, 0xE0F0F7, 0x7FA0B0, 0x2EA8FF, 0x2ED8A3, 0xFF6B6B},
    {"Forest", 0x0E1410, 0x090D0A, 0x151E18, 0x1D2921, 0x2A3A2F, 0xE4EDE6, 0x8A9C8F, 0xD9B44A, 0x5FD08A, 0xE0614F},
    {"Synthwave", 0x140B22, 0x0D0717, 0x1F1233, 0x2A1A44, 0x3D2860, 0xF2E9FF, 0x9C8AB8, 0xFF4FD8, 0x3EF0D0, 0xFF5A5A},
    {"Terminal", 0x050A06, 0x020503, 0x0B140D, 0x112016, 0x1C3323, 0xC8F5D0, 0x5E8A68, 0x39FF6A, 0x9BE564, 0xFF5F56},
    {"Rose", 0x1A1114, 0x120B0E, 0x24171C, 0x2F1E25, 0x452C36, 0xF5E6EB, 0xA88D97, 0xF27BA5, 0x7FD6A8, 0xFF6159},
    {"Daylight", 0xF2F0EA, 0xE3DFD4, 0xFFFDF8, 0xECE7DC, 0xD3CBBB, 0x1F2328, 0x6B6558, 0x2F6FDB, 0x1F9D57, 0xD1383D},
    /* Cyberpunk: deep purple-black with neon magenta accent, neon cyan "good" and
       cyberpunk-yellow "bad". Borders lean into a saturated violet so the panels
       feel etched out of the dark, not merely dimmed. */
    {"Cyberpunk", 0x07031A, 0x04010E, 0x100728, 0x1C0E42, 0x4A1F8C, 0xEDDBFF, 0x9583BC, 0xFF2BD6, 0x00F5C8, 0xFFC400},
    /* Taiga UI's own colours (taiga-ui.dev): calm greys, the "action" blue,
       its positive green and negative red */
    {"Taiga Light", 0xF2F3F5, 0xFFFFFF, 0xFFFFFF, 0xEBECEF, 0xDDDFE4, 0x1B1F3B, 0x6C7086, 0x526ED3, 0x2EA36F, 0xE01F19},
    {"Taiga Dark", 0x1B1B1D, 0x222224, 0x29292C, 0x343438, 0x3E3E43, 0xECECEC, 0x9C9CA3, 0x6788FF, 0x44C596, 0xFF8C67},
};
const ui_palette_t *g_pal = &UI_PALETTES[0];

/* ---------------- theme ---------------- */

/* Component look modelled on Taiga UI: rounded corners (8 px controls, 12 px
   dialogs), no hard drop shadows, filled "primary" and soft tinted
   "secondary" buttons, pill toggles with a white knob, quiet text fields with
   a 1 px outline that turns blue on focus. Sized for a 320x240 screen: 24-26 px
   controls with 12 px text. Built as a small theme on top of LVGL's default
   one, so every widget created without its own styles gets it. */

static lv_theme_t s_theme;
static bool s_styles_ready;
static struct {
    lv_style_t btn, btn_pr, field, field_focus, list, list_sel, list_pr;
    lv_style_t track, ind, knob, cb_ind, cb_ind_on, bar, ta, kb, kb_items, kb_items_mod;
    lv_style_t mb, mb_back, mb_hdr, mb_body, mb_foot, mb_btn, scrollbar;
} TS;

lv_color_t ui_col_neutral(int level)
{
    /* Taiga's "neutral" fills: the text colour laid thinly over the surface */
    return lv_color_mix(UI_COL_TEXT, UI_COL_CARD, level >= 2 ? 46 : 22);
}

static void style_reset(lv_style_t *st)
{
    if (s_styles_ready) lv_style_reset(st);
    else lv_style_init(st);
}

static void theme_styles_init(void)
{
    lv_style_t *all[] = {&TS.btn, &TS.btn_pr, &TS.field, &TS.field_focus, &TS.list, &TS.list_sel, &TS.list_pr,
                         &TS.track, &TS.ind, &TS.knob, &TS.cb_ind, &TS.cb_ind_on, &TS.bar, &TS.ta, &TS.kb,
                         &TS.kb_items, &TS.kb_items_mod, &TS.mb, &TS.mb_back, &TS.mb_hdr, &TS.mb_body,
                         &TS.mb_foot, &TS.mb_btn, &TS.scrollbar};
    for (lv_style_t *st : all) style_reset(st);
    s_styles_ready = true;

    lv_style_set_radius(&TS.btn, UI_RADIUS);
    lv_style_set_shadow_width(&TS.btn, 0);
    lv_style_set_pad_ver(&TS.btn, 4);
    lv_style_set_pad_hor(&TS.btn, 10);
    lv_style_set_text_font(&TS.btn, &lv_font_montserrat_12);
    lv_style_set_bg_color(&TS.btn_pr, lv_color_darken(UI_COL_ACCENT, LV_OPA_20));

    /* dropdown / text field */
    lv_style_set_radius(&TS.field, UI_RADIUS);
    lv_style_set_bg_color(&TS.field, ui_col_neutral(1));
    lv_style_set_bg_opa(&TS.field, LV_OPA_COVER);
    lv_style_set_border_width(&TS.field, 1);
    lv_style_set_border_color(&TS.field, UI_COL_BORDER);
    lv_style_set_shadow_width(&TS.field, 0);
    lv_style_set_text_color(&TS.field, UI_COL_TEXT);
    lv_style_set_text_font(&TS.field, &lv_font_montserrat_12);
    lv_style_set_pad_hor(&TS.field, 8);
    lv_style_set_pad_ver(&TS.field, 5);
    lv_style_set_border_color(&TS.field_focus, UI_COL_ACCENT);

    /* the list a dropdown opens */
    lv_style_set_radius(&TS.list, UI_RADIUS);
    lv_style_set_bg_color(&TS.list, UI_COL_CARD);
    lv_style_set_bg_opa(&TS.list, LV_OPA_COVER);
    lv_style_set_border_width(&TS.list, 1);
    lv_style_set_border_color(&TS.list, UI_COL_BORDER);
    lv_style_set_shadow_width(&TS.list, 12);
    lv_style_set_shadow_opa(&TS.list, LV_OPA_30);
    lv_style_set_shadow_offset_y(&TS.list, 4);
    lv_style_set_shadow_color(&TS.list, lv_color_black());
    lv_style_set_text_color(&TS.list, UI_COL_TEXT);
    lv_style_set_text_font(&TS.list, &lv_font_montserrat_12);
    lv_style_set_text_line_space(&TS.list, 10);
    lv_style_set_pad_all(&TS.list, 6);
    lv_style_set_bg_color(&TS.list_sel, lv_color_mix(UI_COL_ACCENT, UI_COL_CARD, 70));
    lv_style_set_bg_opa(&TS.list_sel, LV_OPA_COVER);
    lv_style_set_text_color(&TS.list_sel, UI_COL_TEXT);
    lv_style_set_radius(&TS.list_sel, UI_RADIUS_S);
    lv_style_set_bg_color(&TS.list_pr, ui_col_neutral(2));

    /* toggle: neutral pill, primary when on, white knob */
    lv_style_set_radius(&TS.track, LV_RADIUS_CIRCLE);
    lv_style_set_bg_color(&TS.track, ui_col_neutral(2));
    lv_style_set_bg_opa(&TS.track, LV_OPA_COVER);
    lv_style_set_border_width(&TS.track, 0);
    lv_style_set_bg_color(&TS.ind, UI_COL_ACCENT);
    lv_style_set_bg_opa(&TS.ind, LV_OPA_COVER);
    lv_style_set_radius(&TS.ind, LV_RADIUS_CIRCLE);
    lv_style_set_bg_color(&TS.knob, lv_color_white());
    lv_style_set_bg_opa(&TS.knob, LV_OPA_COVER);
    lv_style_set_radius(&TS.knob, LV_RADIUS_CIRCLE);
    lv_style_set_pad_all(&TS.knob, -2);
    lv_style_set_border_width(&TS.knob, 0);

    /* checkbox box */
    lv_style_set_radius(&TS.cb_ind, 5);
    lv_style_set_border_width(&TS.cb_ind, 1);
    lv_style_set_border_color(&TS.cb_ind, UI_COL_TEXT_DIM);
    lv_style_set_bg_opa(&TS.cb_ind, LV_OPA_TRANSP);
    lv_style_set_pad_all(&TS.cb_ind, 2);
    lv_style_set_bg_color(&TS.cb_ind_on, UI_COL_ACCENT);
    lv_style_set_bg_opa(&TS.cb_ind_on, LV_OPA_COVER);
    lv_style_set_border_color(&TS.cb_ind_on, UI_COL_ACCENT);
    lv_style_set_text_color(&TS.cb_ind_on, UI_COL_ON_FILL);

    lv_style_set_radius(&TS.bar, LV_RADIUS_CIRCLE);

    lv_style_set_radius(&TS.ta, UI_RADIUS);
    lv_style_set_bg_color(&TS.ta, UI_COL_CARD);
    lv_style_set_bg_opa(&TS.ta, LV_OPA_COVER);
    lv_style_set_border_width(&TS.ta, 1);
    lv_style_set_border_color(&TS.ta, UI_COL_BORDER);
    lv_style_set_text_color(&TS.ta, UI_COL_TEXT);

    lv_style_set_bg_color(&TS.kb, UI_COL_HEADER);
    lv_style_set_bg_opa(&TS.kb, LV_OPA_COVER);
    lv_style_set_border_width(&TS.kb, 0);
    lv_style_set_pad_all(&TS.kb, 3);
    lv_style_set_pad_gap(&TS.kb, 3);
    lv_style_set_radius(&TS.kb_items, UI_RADIUS_S);
    lv_style_set_bg_color(&TS.kb_items, ui_col_neutral(2));
    lv_style_set_bg_opa(&TS.kb_items, LV_OPA_COVER);
    lv_style_set_text_color(&TS.kb_items, UI_COL_TEXT);
    lv_style_set_text_font(&TS.kb_items, &lv_font_montserrat_14);
    lv_style_set_border_width(&TS.kb_items, 0);
    lv_style_set_shadow_width(&TS.kb_items, 0);
    lv_style_set_bg_color(&TS.kb_items_mod, ui_col_neutral(1));
    lv_style_set_text_color(&TS.kb_items_mod, UI_COL_ACCENT);

    /* dialogs: 12 px corners, slim header, content-sized buttons on the right */
    lv_style_set_radius(&TS.mb, 12);
    lv_style_set_bg_color(&TS.mb, UI_COL_CARD);
    lv_style_set_bg_opa(&TS.mb, LV_OPA_COVER);
    lv_style_set_border_width(&TS.mb, 1);
    lv_style_set_border_color(&TS.mb, UI_COL_BORDER);
    lv_style_set_shadow_width(&TS.mb, 16);
    lv_style_set_shadow_opa(&TS.mb, LV_OPA_40);
    lv_style_set_shadow_offset_y(&TS.mb, 4);
    lv_style_set_shadow_color(&TS.mb, lv_color_black());
    lv_style_set_pad_all(&TS.mb, 0);
    lv_style_set_pad_row(&TS.mb, 0);
    lv_style_set_bg_color(&TS.mb_back, lv_color_black());
    lv_style_set_bg_opa(&TS.mb_back, LV_OPA_50);
    lv_style_set_bg_opa(&TS.mb_hdr, LV_OPA_TRANSP);
    lv_style_set_pad_left(&TS.mb_hdr, 12);
    lv_style_set_pad_right(&TS.mb_hdr, 4);
    lv_style_set_pad_top(&TS.mb_hdr, 6);
    lv_style_set_pad_bottom(&TS.mb_hdr, 0);
    lv_style_set_text_color(&TS.mb_hdr, UI_COL_TEXT);
    lv_style_set_text_font(&TS.mb_hdr, &lv_font_montserrat_14);
    lv_style_set_pad_hor(&TS.mb_body, 12);
    lv_style_set_pad_ver(&TS.mb_body, 4);
    lv_style_set_pad_row(&TS.mb_body, 6);
    lv_style_set_text_color(&TS.mb_body, UI_COL_TEXT);
    lv_style_set_text_font(&TS.mb_body, &lv_font_montserrat_12);
    lv_style_set_text_line_space(&TS.mb_body, 2);
    lv_style_set_pad_hor(&TS.mb_foot, 10);
    lv_style_set_pad_ver(&TS.mb_foot, 6);
    lv_style_set_pad_column(&TS.mb_foot, 6);
    lv_style_set_radius(&TS.mb_btn, UI_RADIUS);
    lv_style_set_shadow_width(&TS.mb_btn, 0);
    lv_style_set_pad_hor(&TS.mb_btn, 12);
    lv_style_set_pad_ver(&TS.mb_btn, 0);
    lv_style_set_text_font(&TS.mb_btn, &lv_font_montserrat_12);

    lv_style_set_width(&TS.scrollbar, 3);
    lv_style_set_radius(&TS.scrollbar, LV_RADIUS_CIRCLE);
    lv_style_set_bg_color(&TS.scrollbar, UI_COL_TEXT_DIM);
    lv_style_set_bg_opa(&TS.scrollbar, LV_OPA_50);
    lv_style_set_pad_right(&TS.scrollbar, 2);
}

static void theme_apply_cb(lv_theme_t *, lv_obj_t *obj)
{
    if (lv_obj_check_type(obj, &lv_button_class)) {
        lv_obj_add_style(obj, &TS.btn, 0);
        lv_obj_add_style(obj, &TS.btn_pr, LV_STATE_PRESSED);
    } else if (lv_obj_check_type(obj, &lv_dropdown_class)) {
        lv_obj_add_style(obj, &TS.field, 0);
        lv_obj_add_style(obj, &TS.field_focus, LV_STATE_FOCUSED);
    } else if (lv_obj_check_type(obj, &lv_dropdownlist_class)) {
        lv_obj_add_style(obj, &TS.list, 0);
        lv_obj_add_style(obj, &TS.list_pr, LV_PART_SELECTED | LV_STATE_PRESSED);
        lv_obj_add_style(obj, &TS.list_sel, LV_PART_SELECTED | LV_STATE_CHECKED);
        lv_obj_add_style(obj, &TS.scrollbar, LV_PART_SCROLLBAR);
    } else if (lv_obj_check_type(obj, &lv_switch_class)) {
        lv_obj_add_style(obj, &TS.track, 0);
        lv_obj_add_style(obj, &TS.ind, LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_add_style(obj, &TS.knob, LV_PART_KNOB);
    } else if (lv_obj_check_type(obj, &lv_checkbox_class)) {
        lv_obj_add_style(obj, &TS.cb_ind, LV_PART_INDICATOR);
        lv_obj_add_style(obj, &TS.cb_ind_on, LV_PART_INDICATOR | LV_STATE_CHECKED);
    } else if (lv_obj_check_type(obj, &lv_slider_class)) {
        lv_obj_add_style(obj, &TS.track, 0);
        lv_obj_add_style(obj, &TS.ind, LV_PART_INDICATOR);
        lv_obj_add_style(obj, &TS.knob, LV_PART_KNOB);
    } else if (lv_obj_check_type(obj, &lv_bar_class)) {
        lv_obj_add_style(obj, &TS.bar, 0);
        lv_obj_add_style(obj, &TS.bar, LV_PART_INDICATOR);
    } else if (lv_obj_check_type(obj, &lv_textarea_class)) {
        lv_obj_add_style(obj, &TS.ta, 0);
        lv_obj_add_style(obj, &TS.field_focus, LV_STATE_FOCUSED);
    } else if (lv_obj_check_type(obj, &lv_keyboard_class)) {
        lv_obj_add_style(obj, &TS.kb, 0);
        lv_obj_add_style(obj, &TS.kb_items, LV_PART_ITEMS);
        lv_obj_add_style(obj, &TS.kb_items_mod, LV_PART_ITEMS | LV_STATE_CHECKED);
    } else if (lv_obj_check_type(obj, &lv_msgbox_class)) {
        lv_obj_add_style(obj, &TS.mb, 0);
    } else if (lv_obj_check_type(obj, &lv_msgbox_backdrop_class)) {
        lv_obj_add_style(obj, &TS.mb_back, 0);
    } else if (lv_obj_check_type(obj, &lv_msgbox_header_class)) {
        lv_obj_add_style(obj, &TS.mb_hdr, 0);
    } else if (lv_obj_check_type(obj, &lv_msgbox_content_class)) {
        lv_obj_add_style(obj, &TS.mb_body, 0);
        lv_obj_add_style(obj, &TS.scrollbar, LV_PART_SCROLLBAR);
    } else if (lv_obj_check_type(obj, &lv_msgbox_footer_class)) {
        lv_obj_add_style(obj, &TS.mb_foot, 0);
    } else if (lv_obj_check_type(obj, &lv_msgbox_footer_button_class) ||
               lv_obj_check_type(obj, &lv_msgbox_header_button_class)) {
        lv_obj_add_style(obj, &TS.mb_btn, 0);
    }
    if (lv_obj_check_type(obj, &lv_obj_class)) lv_obj_add_style(obj, &TS.scrollbar, LV_PART_SCROLLBAR);
}

void ui_theme_apply(int index)
{
    if (index < 0 || index >= UI_PALETTE_COUNT) index = 0;
    g_pal = &UI_PALETTES[index];
    lv_display_t *disp = lv_display_get_default();
    /* light palettes (bright background) get LVGL's light theme for the widget defaults */
    uint32_t bg = g_pal->bg;
    int luma = ((bg >> 16 & 0xFF) * 3 + (bg >> 8 & 0xFF) * 6 + (bg & 0xFF)) / 10;
    lv_theme_t *base = lv_theme_default_init(disp, UI_COL_ACCENT, UI_COL_GOOD, luma < 128, &lv_font_montserrat_14);
    theme_styles_init();
    s_theme = *base;
    lv_theme_set_parent(&s_theme, base);
    lv_theme_set_apply_cb(&s_theme, theme_apply_cb);
    lv_display_set_theme(disp, &s_theme);
}

/* ---------------- navigation ---------------- */

/* Navigation history: ui_go() remembers the screen we leave so ui_back() can
   return to it (not always the menu). Going Home (the menu) clears the trail. */
#define UI_NAV_MAX 16
static ui_screen_id_t s_current = UI_SCR_MENU;
static ui_screen_id_t s_nav[UI_NAV_MAX];
static int s_nav_depth;

/* A modal overlay (the on-screen keyboard) returns here on Back instead of
   popping the history, so editing a field returns to the page that opened it. */
static ui_screen_id_t s_modal_back = UI_SCR_MENU;
static bool s_modal_active;

static void nav_push(ui_screen_id_t id)
{
    if (s_nav_depth && s_nav[s_nav_depth - 1] == id) return; /* no immediate duplicate */
    if (s_nav_depth >= UI_NAV_MAX) {
        memmove(s_nav, s_nav + 1, (UI_NAV_MAX - 1) * sizeof(s_nav[0]));
        s_nav_depth = UI_NAV_MAX - 1;
    }
    s_nav[s_nav_depth++] = id;
}

/* Header widgets of the screen that is currently being shown. */
static lv_obj_t *s_hdr_screen;
static lv_obj_t *s_hdr_net;
static lv_obj_t *s_hdr_batt;
static lv_obj_t *s_toast;

static lv_obj_t *create_screen(ui_screen_id_t id)
{
    switch (id) {
    case UI_SCR_SCANNER: return ui_scanner_create();
    case UI_SCR_CHANNELS: return ui_channels_create();
    case UI_SCR_NETWORK: return ui_network_create();
    case UI_SCR_PORTS: return ui_ports_create();
    case UI_SCR_SNIFFER: return ui_sniffer_create();
    case UI_SCR_PACKET: return ui_packet_create();
    case UI_SCR_DEAUTH: return ui_deauth_create();
    case UI_SCR_BEACON: return ui_beacon_create();
    case UI_SCR_HANDSHAKE: return ui_handshake_create();
    case UI_SCR_KARMA: return ui_karma_create();
    case UI_SCR_BLESPAM: return ui_blespam_create();
    case UI_SCR_PWN: return ui_pwn_create();
    case UI_SCR_ARP: return ui_arp_create();
    case UI_SCR_BADBLE: return ui_badble_create();
    case UI_SCR_ROGUE: return ui_rogue_create();
    case UI_SCR_CSI: return ui_csi_create();
    case UI_SCR_LOCATE: return ui_locate_create();
    case UI_SCR_REPEATER: return ui_repeater_create();
    case UI_SCR_IDENTITY: return ui_identity_create();
    case UI_SCR_BLUETOOTH: return ui_bluetooth_create();
    case UI_SCR_TVCAST: return ui_tvcast_create();
    case UI_SCR_SSH: return ui_ssh_create();
    case UI_SCR_TASKS: return ui_tasks_create();
    case UI_SCR_SPECTRUM: return ui_spectrum_create();
    case UI_SCR_SDCARD: return ui_sdcard_create();
    case UI_SCR_FTP: return ui_ftp_create();
    case UI_SCR_FILES: return ui_files_create();
    case UI_SCR_PING: return ui_ping_create();
    case UI_SCR_FLIGHTS: return ui_flights_create();
    case UI_SCR_WG: return ui_wg_create();
    case UI_SCR_WEB: return ui_web_create();
    case UI_SCR_SYSTEM: return ui_system_create();
    case UI_SCR_CLOCK: return ui_clock_create();
    case UI_SCR_SETTINGS: return ui_settings_create();
    case UI_SCR_ABOUT: return ui_about_create();
    case UI_SCR_CALIBRATE: return ui_calibrate_create();
    default: return ui_menu_create();
    }
}

static void set_current(ui_screen_id_t id)
{
    s_current = id;
    /* lets the next RST press continue from the view that is on screen */
    boot_mode_note_view(id == UI_SCR_SYSTEM ? BOOT_VIEW_MONITOR : id == UI_SCR_CLOCK ? BOOT_VIEW_CLOCK : BOOT_VIEW_MENU);
}

void ui_load(lv_obj_t *scr, bool forward)
{
    lv_screen_load_anim(scr, forward ? LV_SCR_LOAD_ANIM_MOVE_LEFT : LV_SCR_LOAD_ANIM_MOVE_RIGHT, 220, 0, true);
}

void ui_modal_enter(ui_screen_id_t back_to)
{
    s_modal_back = back_to;
    s_modal_active = true;
}

void ui_go(ui_screen_id_t id)
{
    s_modal_active = false;                        /* leaving via navigation ends any modal */
    if (id == UI_SCR_MENU) s_nav_depth = 0;        /* home clears the trail */
    else if (id != s_current) nav_push(s_current); /* remember where we came from */
    bool forward = id != s_current && id != UI_SCR_MENU;
    set_current(id);
    lv_obj_t *scr = create_screen(id);
    if (id == UI_SCR_CALIBRATE || id == UI_SCR_CLOCK) {
        lv_screen_load_anim(scr, LV_SCR_LOAD_ANIM_FADE_IN, 250, 0, true);
        return;
    }
    ui_load(scr, forward);
}

/* Topmost open sheet on the active screen, if any. */
static lv_obj_t *open_sheet(void)
{
    lv_obj_t *scr = lv_screen_active();
    for (int i = (int)lv_obj_get_child_count(scr) - 1; i >= 0; i--) {
        lv_obj_t *c = lv_obj_get_child(scr, i);
        if (lv_obj_has_flag(c, LV_OBJ_FLAG_USER_1)) return c;
    }
    return nullptr;
}

void ui_back(void)
{
    if (lv_obj_t *sheet = open_sheet()) { /* Back closes an open panel before leaving the page */
        lv_obj_delete(sheet);
        return;
    }
    if (s_modal_active) { /* dismiss the keyboard back to the page that opened it */
        s_modal_active = false;
        set_current(s_modal_back);
        ui_load(create_screen(s_modal_back), false);
        return;
    }
    ui_screen_id_t target = s_nav_depth > 0 ? s_nav[--s_nav_depth] : UI_SCR_MENU;
    set_current(target);
    ui_load(create_screen(target), false);
}

void ui_set_back_target(ui_screen_id_t id)
{
    /* kept for compatibility; the nav history normally handles back on its own */
    if (s_nav_depth > 0) s_nav[s_nav_depth - 1] = id;
    else nav_push(id);
}

void ui_reload(void)
{
    lv_obj_t *scr = create_screen(s_current);
    lv_screen_load_anim(scr, LV_SCR_LOAD_ANIM_NONE, 0, 0, true);
}

/* ---------------- header status ---------------- */

static void update_status(lv_timer_t *)
{
    static uint32_t tick;
    ui_flights_bg_tick(); /* satellite pass alerts, on every screen */
    if (!s_hdr_net) return;
    tick++;

    wifi_conn_info_t info;
    switch (wifi_mgr_state()) {
    case WIFI_ST_CONNECTED:
        if (wifi_mgr_conn_info(&info)) {
            /* name + a rough distance estimate from RSSI (log-distance path loss,
               tuned for this board indoors so a typical connected signal reads a few
               metres); scrolls if long, tinted by signal quality */
            float d = powf(10.0f, (-50 - info.rssi) / 38.0f);
            char dist[12];
            if (d < 1.0f) snprintf(dist, sizeof(dist), "<1m");
            else if (d < 10.0f) snprintf(dist, sizeof(dist), "~%.1fm", d);
            else snprintf(dist, sizeof(dist), "~%dm", (int)(d + 0.5f));
            lv_label_set_text_fmt(s_hdr_net, "%s  %s", info.ssid[0] ? info.ssid : "connected", dist);
            lv_obj_set_style_text_color(s_hdr_net, ui_rssi_color(info.rssi), 0);
        }
        lv_obj_set_style_text_opa(s_hdr_net, LV_OPA_COVER, 0);
        break;
    case WIFI_ST_CONNECTING:
        lv_label_set_text(s_hdr_net, "joining");
        lv_obj_set_style_text_color(s_hdr_net, UI_COL_ACCENT, 0);
        lv_obj_set_style_text_opa(s_hdr_net, (tick & 1) ? LV_OPA_40 : LV_OPA_COVER, 0);
        break;
    case WIFI_ST_FAILED:
        lv_label_set_text(s_hdr_net, "failed");
        lv_obj_set_style_text_color(s_hdr_net, UI_COL_BAD, 0);
        lv_obj_set_style_text_opa(s_hdr_net, LV_OPA_COVER, 0);
        break;
    default:
        lv_label_set_text(s_hdr_net, "offline");
        lv_obj_set_style_text_color(s_hdr_net, UI_COL_TEXT_DIM, 0);
        lv_obj_set_style_text_opa(s_hdr_net, LV_OPA_COVER, 0);
        break;
    }

    sysmon_t s;
    sysmon_get(&s);
    if (s.on_usb) {
        lv_label_set_text(s_hdr_batt, "USB");
        lv_obj_set_style_text_color(s_hdr_batt, UI_COL_TEXT_DIM, 0);
    } else {
        lv_label_set_text_fmt(s_hdr_batt, "%d%%", s.batt_pct);
        lv_obj_set_style_text_color(s_hdr_batt, s.batt_pct <= 10 ? UI_COL_BAD : UI_COL_TEXT_DIM, 0);
    }
    /* the clock lives on its own screen, so the top bar spends its width on the
       breadcrumb (screen title) + network name + distance instead */
}

static void on_screen_delete(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_hdr_screen) {
        s_hdr_screen = nullptr;
        s_hdr_net = nullptr;
        s_hdr_batt = nullptr;
    }
}

/* Centre a single glyph/letter inside an icon button. lv_obj_center() centres the
   label's tight bounding box, which leaves FontAwesome symbols (and a narrow "i")
   looking a pixel or two off because of their side bearings; stretching the label
   to the button width and centring the text instead lands the glyph on the middle. */
static void icon_center(lv_obj_t *lbl)
{
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_all(lbl, 0, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
}

static void on_back_clicked(lv_event_t *)
{
    ui_back();
}

lv_obj_t *ui_screen_create(const char *title, bool with_back)
{
    lv_obj_t *scr = lv_obj_create(nullptr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, UI_COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(scr, on_screen_delete, LV_EVENT_DELETE, nullptr);

    lv_obj_t *hdr = lv_obj_create(scr);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_PCT(100), UI_HEADER_H);
    lv_obj_set_style_bg_color(hdr, UI_COL_HEADER, 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(hdr, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(hdr, 1, 0);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    /* a single flex row: [back] title  <SSID+distance grows>  time  batt */
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(hdr, with_back ? 4 : 10, 0);
    lv_obj_set_style_pad_right(hdr, 8, 0);
    lv_obj_set_style_pad_column(hdr, 6, 0);

    if (with_back) {
        lv_obj_t *back = lv_button_create(hdr);
        lv_obj_remove_style_all(back);
        lv_obj_set_size(back, 22, 22);
        lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(back, ui_col_neutral(2), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(back, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_ext_click_area(back, 6);
        lv_obj_add_event_cb(back, on_back_clicked, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *arrow = ui_label(back, &lv_font_montserrat_14, UI_COL_TEXT_DIM, LV_SYMBOL_LEFT);
        icon_center(arrow);
    }

    /* breadcrumb: the screen title takes the leftover width and is the last thing to
       ellipsize, so it stays readable ("where am I") no matter what else is shown */
    lv_obj_t *t = ui_label(hdr, &lv_font_montserrat_14, UI_COL_TEXT, title);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(t, 1);
    lv_obj_set_width(t, 1);
    lv_obj_set_style_min_width(t, 48, 0);

    /* network name + distance: capped so it can't crowd out the breadcrumb, scrolls if long */
    s_hdr_net = ui_label(hdr, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(s_hdr_net, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_max_width(s_hdr_net, 150, 0);
    lv_obj_set_style_text_align(s_hdr_net, LV_TEXT_ALIGN_RIGHT, 0);

    s_hdr_batt = ui_label(hdr, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "");
    s_hdr_screen = scr;
    update_status(nullptr);

    lv_obj_t *content = lv_obj_create(scr);
    lv_obj_remove_style_all(content);
    lv_obj_set_pos(content, 0, UI_HEADER_H);
    lv_obj_set_size(content, LV_PCT(100), UI_CONTENT_H);
    lv_obj_set_style_pad_all(content, 6, 0);
    lv_obj_set_scrollbar_mode(content, LV_SCROLLBAR_MODE_ACTIVE);
    return content;
}

/* ---------------- sheets (full-screen panels) ---------------- */

static void on_sheet_close(lv_event_t *e)
{
    ui_sheet_close((lv_obj_t *)lv_event_get_target(e));
}

lv_obj_t *ui_sheet(lv_obj_t *on, const char *title, lv_obj_t **title_out)
{
    lv_obj_t *sh = lv_obj_create(lv_obj_get_screen(on));
    lv_obj_remove_style_all(sh);
    lv_obj_set_size(sh, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(sh, UI_COL_BG, 0);
    lv_obj_set_style_bg_opa(sh, LV_OPA_COVER, 0);
    lv_obj_remove_flag(sh, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(sh, LV_OBJ_FLAG_CLICKABLE); /* swallow touches meant for the page below */
    lv_obj_add_flag(sh, LV_OBJ_FLAG_USER_1);    /* marks it as a sheet */

    lv_obj_t *hdr = lv_obj_create(sh);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_PCT(100), UI_HEADER_H);
    lv_obj_set_style_bg_color(hdr, UI_COL_HEADER, 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(hdr, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(hdr, 1, 0);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(hdr, 10, 0);
    lv_obj_set_style_pad_right(hdr, 4, 0);

    lv_obj_t *t = ui_label(hdr, &lv_font_montserrat_14, UI_COL_TEXT, title);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(t, 1);
    lv_obj_set_width(t, 1);
    if (title_out) *title_out = t;

    lv_obj_t *x = lv_button_create(hdr);
    lv_obj_remove_style_all(x);
    lv_obj_set_size(x, 20, 20);
    lv_obj_set_style_radius(x, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(x, ui_col_neutral(1), 0);
    lv_obj_set_style_bg_opa(x, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(x, ui_col_neutral(2), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(x, 6);
    lv_obj_add_event_cb(x, on_sheet_close, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *xl = ui_label(x, &lv_font_montserrat_10, UI_COL_TEXT_DIM, LV_SYMBOL_CLOSE);
    icon_center(xl);
    lv_obj_set_style_translate_x(xl, 1, 0); /* nudge the X glyph 1 px right onto centre */

    lv_obj_t *body = lv_obj_create(sh);
    lv_obj_remove_style_all(body);
    lv_obj_set_pos(body, 0, UI_HEADER_H);
    lv_obj_set_size(body, LV_PCT(100), UI_CONTENT_H);
    lv_obj_set_style_pad_all(body, 6, 0);
    lv_obj_set_style_pad_row(body, 5, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_ACTIVE);
    ui_anim_enter(body, 0);
    return body;
}

void ui_sheet_close(lv_obj_t *child)
{
    lv_obj_t *o = child;
    while (o && !lv_obj_has_flag(o, LV_OBJ_FLAG_USER_1)) o = lv_obj_get_parent(o);
    if (o) lv_obj_delete_async(o); /* async: usually called from an event of a child */
}

lv_color_t ui_heat_color(int v)
{
    static const uint32_t STOPS[] = {0x10162A, 0x1F4FB0, 0x16B3C8, 0x3CCB6B, 0xE8D43A, 0xF0882E, 0xE5384B};
    const int n = sizeof(STOPS) / sizeof(STOPS[0]);
    v = v < 0 ? 0 : v > 255 ? 255 : v;
    int seg = v * (n - 1) / 256;
    int f = (v * (n - 1) % 256); /* 0..255 within the segment */
    return lv_color_mix(lv_color_hex(STOPS[seg + 1]), lv_color_hex(STOPS[seg]), (uint8_t)f);
}

lv_color_t ui_layer_color(int osi)
{
    static const uint32_t C[8] = {0x8A919C, 0x8A919C, 0xA371F7, 0x58A6FF, 0x3FB950, 0xD29922, 0xDB6D28, 0xF778BA};
    return lv_color_hex(C[osi >= 1 && osi <= 7 ? osi : 0]);
}

/* ---------------- widgets ---------------- */

lv_obj_t *ui_card(lv_obj_t *parent)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_style_bg_color(c, UI_COL_CARD, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_radius(c, UI_RADIUS + 2, 0);
    lv_obj_set_style_pad_all(c, 6, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

lv_obj_t *ui_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, text);
    return l;
}

/* Taiga-style button sizes for this screen: 12 px text, ~24 px tall. */
static void btn_base(lv_obj_t *b)
{
    lv_obj_remove_style_all(b);
    lv_obj_set_style_radius(b, UI_RADIUS, 0);
    lv_obj_set_style_pad_ver(b, 5, 0);
    lv_obj_set_style_pad_hor(b, 10, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_opa(b, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_text_font(b, &lv_font_montserrat_12, 0);
}

lv_obj_t *ui_button(lv_obj_t *parent, const char *text, lv_color_t color)
{
    lv_obj_t *b = lv_button_create(parent);
    btn_base(b);
    lv_obj_set_style_bg_color(b, color, 0);
    lv_obj_set_style_bg_color(b, lv_color_darken(color, LV_OPA_20), LV_STATE_PRESSED);
    lv_obj_t *l = ui_label(b, &lv_font_montserrat_12, UI_COL_ON_FILL, text);
    lv_obj_center(l);
    return b;
}

lv_obj_t *ui_button_outline(lv_obj_t *parent, const char *text)
{
    lv_obj_t *b = lv_button_create(parent);
    btn_base(b);
    lv_obj_set_style_bg_color(b, ui_col_neutral(1), 0);
    lv_obj_set_style_bg_color(b, ui_col_neutral(2), LV_STATE_PRESSED);
    lv_obj_t *l = ui_label(b, &lv_font_montserrat_12, UI_COL_TEXT, text);
    lv_obj_center(l);
    return b;
}

lv_obj_t *ui_button_flat(lv_obj_t *parent, const char *text)
{
    lv_obj_t *b = lv_button_create(parent);
    btn_base(b);
    lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(b, ui_col_neutral(1), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_t *l = ui_label(b, &lv_font_montserrat_12, UI_COL_ACCENT, text);
    lv_obj_center(l);
    return b;
}

lv_obj_t *ui_caption(lv_obj_t *parent, const char *text)
{
    lv_obj_t *l = ui_label(parent, &lv_font_montserrat_10, UI_COL_TEXT_DIM, text);
    lv_obj_set_style_text_letter_space(l, 1, 0);
    return l;
}

lv_obj_t *ui_kv_row(lv_obj_t *parent, const char *key)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(row, 1, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *k = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT_DIM, key);
    lv_obj_align(k, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *v = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, "-");
    lv_obj_set_width(v, LV_PCT(62));
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(v, LV_ALIGN_RIGHT_MID, 0, 0);
    return v;
}

lv_obj_t *ui_bar(lv_obj_t *parent, int32_t w, int32_t h)
{
    lv_obj_t *bar = lv_bar_create(parent);
    lv_obj_set_size(bar, w, h);
    lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, UI_COL_BORDER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, UI_COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_anim_duration(bar, 400, 0);
    return bar;
}

static void on_owner_delete(lv_event_t *e)
{
    lv_timer_delete((lv_timer_t *)lv_event_get_user_data(e));
}

lv_timer_t *ui_screen_timer(lv_obj_t *owner, lv_timer_cb_t cb, uint32_t period_ms, void *user)
{
    lv_timer_t *t = lv_timer_create(cb, period_ms, user);
    lv_obj_add_event_cb(owner, on_owner_delete, LV_EVENT_DELETE, t);
    return t;
}

/* ---------------- dialogs ---------------- */

lv_obj_t *ui_dialog(const char *title, int32_t w, int32_t h)
{
    lv_obj_t *mb = lv_msgbox_create(nullptr); /* the theme gives it the Taiga look */
    lv_obj_set_width(mb, w);
    /* an explicit (non-content) height makes the msgbox give its content area the
       leftover space with flex-grow, so a long body scrolls instead of being clipped */
    lv_obj_set_height(mb, h);
    lv_obj_set_style_max_height(mb, 228, 0);
    if (title && title[0]) {
        lv_obj_t *t = lv_msgbox_add_title(mb, title);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_set_flex_grow(t, 1); /* fill the header so a close "X" can sit at the far right */
        lv_obj_set_width(t, 1);
        lv_obj_set_height(lv_msgbox_get_header(mb), 24); /* LVGL's default is DPI/3 = 43 px */
    }
    return mb;
}

static void on_dialog_x(lv_event_t *e)
{
    lv_msgbox_close((lv_obj_t *)lv_event_get_user_data(e));
}

/* A close "X" in the dialog's header, so it stays visible while the body scrolls
   (the header is fixed; only the content area scrolls). For long info popups this
   means the user never has to scroll to the bottom to find a way out. */
void ui_dialog_add_close(lv_obj_t *mb)
{
    lv_obj_t *hdr = lv_msgbox_get_header(mb);
    if (!hdr) return;
    lv_obj_t *x = lv_button_create(hdr);
    lv_obj_remove_style_all(x);
    lv_obj_set_size(x, 20, 20);
    lv_obj_set_style_radius(x, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(x, ui_col_neutral(1), 0);
    lv_obj_set_style_bg_opa(x, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(x, ui_col_neutral(2), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(x, 6);
    lv_obj_add_event_cb(x, on_dialog_x, LV_EVENT_CLICKED, mb);
    lv_obj_t *xl = ui_label(x, &lv_font_montserrat_10, UI_COL_TEXT_DIM, LV_SYMBOL_CLOSE);
    icon_center(xl);
    lv_obj_set_style_translate_x(xl, 1, 0); /* the X glyph's bearing sits ~1 px left of centre */
}

lv_obj_t *ui_dialog_button(lv_obj_t *mb, const char *text, ui_btn_kind_t kind)
{
    lv_obj_t *b = lv_msgbox_add_footer_button(mb, text);
    lv_obj_t *foot = lv_msgbox_get_footer(mb);
    /* LVGL's default: a DPI/3 (43 px) bar with full-height buttons spread over
       it; here 24 px buttons on the right, wrapping when there are many */
    lv_obj_set_height(foot, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(foot, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(foot, 6, 0);
    lv_obj_set_flex_align(foot, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_height(b, 24);
    lv_color_t bg = kind == UI_BTN_PRIMARY ? UI_COL_ACCENT : kind == UI_BTN_DANGER ? UI_COL_BAD : ui_col_neutral(1);
    lv_obj_set_style_bg_color(b, bg, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, kind == UI_BTN_SECONDARY ? ui_col_neutral(2) : lv_color_darken(bg, LV_OPA_20),
                              LV_STATE_PRESSED);
    lv_obj_set_style_text_color(b, kind == UI_BTN_SECONDARY ? UI_COL_TEXT : UI_COL_ON_FILL, 0);
    return b;
}

static void on_confirm_yes(lv_event_t *e)
{
    lv_obj_t *mb = (lv_obj_t *)lv_event_get_user_data(e);
    auto cb = (void (*)(void))lv_obj_get_user_data(mb);
    lv_msgbox_close(mb);
    if (cb) cb();
}

static void on_confirm_no(lv_event_t *e)
{
    lv_msgbox_close((lv_obj_t *)lv_event_get_user_data(e));
}

void ui_confirm(const char *title, const char *text, const char *yes, lv_color_t yes_color, void (*on_yes)(void))
{
    lv_obj_t *mb = ui_dialog(title, 260, LV_SIZE_CONTENT);
    lv_obj_set_user_data(mb, (void *)on_yes);
    lv_msgbox_add_text(mb, text);
    lv_obj_t *no = ui_dialog_button(mb, "Cancel", UI_BTN_SECONDARY);
    lv_obj_add_event_cb(no, on_confirm_no, LV_EVENT_CLICKED, mb);
    bool danger = lv_color_eq(yes_color, UI_COL_BAD);
    lv_obj_t *ok = ui_dialog_button(mb, yes, danger ? UI_BTN_DANGER : UI_BTN_PRIMARY);
    if (!danger) lv_obj_set_style_bg_color(ok, yes_color, 0);
    lv_obj_add_event_cb(ok, on_confirm_yes, LV_EVENT_CLICKED, mb);
}

/* ---- info popup + reusable "i" button ---- */

static void on_info_close(lv_event_t *e)
{
    lv_msgbox_close((lv_obj_t *)lv_event_get_user_data(e));
}

void ui_info(const char *title, const char *body)
{
    /* sized to the text, up to almost the whole screen (then it scrolls). No sticky
       title bar: the title rides along inside the scrolling body, and only a small
       close "X" is pinned to the corner so it is always reachable. */
    lv_obj_t *mb = ui_dialog("", 300, LV_SIZE_CONTENT);
    lv_obj_t *content = lv_msgbox_get_content(mb);
    if (content) {
        lv_obj_set_style_pad_top(content, 6, 0);
        lv_obj_set_style_pad_bottom(content, 8, 0); /* the last line was clipped ~2 px */
    }

    if (title && title[0]) {
        lv_obj_t *ttl = lv_msgbox_add_text(mb, title);
        lv_obj_set_style_text_font(ttl, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(ttl, UI_COL_ACCENT, 0);
        lv_obj_set_style_pad_right(ttl, 24, 0); /* clear of the floating X */
        lv_obj_set_style_pad_bottom(ttl, 2, 0);
        lv_label_set_long_mode(ttl, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(ttl, LV_PCT(100));
    }
    lv_obj_t *txt = lv_msgbox_add_text(mb, body);
    lv_label_set_long_mode(txt, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(txt, LV_PCT(100));

    /* floating close button: a direct child of the box (not the scrolling content),
       so it stays put while the body scrolls - the only sticky element. */
    lv_obj_t *x = lv_button_create(mb);
    lv_obj_remove_style_all(x);
    lv_obj_set_size(x, 22, 22);
    lv_obj_set_style_radius(x, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(x, ui_col_neutral(1), 0);
    lv_obj_set_style_bg_opa(x, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(x, ui_col_neutral(2), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(x, 6);
    lv_obj_align(x, LV_ALIGN_TOP_RIGHT, -2, 2);
    lv_obj_add_event_cb(x, on_info_close, LV_EVENT_CLICKED, mb);
    lv_obj_t *xl = ui_label(x, &lv_font_montserrat_12, UI_COL_TEXT, LV_SYMBOL_CLOSE);
    icon_center(xl);

    /* content-sized boxes don't let the body scroll: past the cap, fix the height */
    lv_obj_update_layout(mb);
    if (lv_obj_get_height(mb) >= 226) lv_obj_set_height(mb, 226);
}

typedef struct {
    const char *title;
    const char *body;
} info_desc_t;

static void on_info_btn_click(lv_event_t *e)
{
    info_desc_t *d = (info_desc_t *)lv_event_get_user_data(e);
    if (d) ui_info(d->title, d->body);
}

static void on_info_btn_del(lv_event_t *e)
{
    free(lv_event_get_user_data(e));
}

lv_obj_t *ui_info_btn(lv_obj_t *parent, const char *title, const char *body)
{
    info_desc_t *d = (info_desc_t *)malloc(sizeof(*d));
    if (d) {
        d->title = title;
        d->body = body;
    }
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 18, 18);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, lv_color_mix(UI_COL_ACCENT, UI_COL_CARD, 48), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_mix(UI_COL_ACCENT, UI_COL_CARD, 110), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(b, 5);
    lv_obj_add_event_cb(b, on_info_btn_click, LV_EVENT_CLICKED, d);
    lv_obj_add_event_cb(b, on_info_btn_del, LV_EVENT_DELETE, d);
    lv_obj_t *l = ui_label(b, &lv_font_montserrat_12, UI_COL_ACCENT, "i");
    icon_center(l);
    return b;
}

/* ---- not-enough-internal-RAM dialog (offers to stop a running feature) ---- */

static lv_obj_t *s_lowmem_mb;

static void on_lowmem_stop(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    resman_stop((res_id_t)id);
    if (s_lowmem_mb) lv_msgbox_close(s_lowmem_mb);
    s_lowmem_mb = nullptr;
}

static void on_lowmem_cancel(lv_event_t *)
{
    if (s_lowmem_mb) lv_msgbox_close(s_lowmem_mb);
    s_lowmem_mb = nullptr;
}

bool ui_lowmem(unsigned need)
{
    return resman_low(need);
}

void ui_lowmem_dialog(const char *trying, int exclude)
{
    ui_lowmem_dialog_msg(trying, exclude, nullptr);
}

void ui_lowmem_dialog_msg(const char *trying, int exclude, const char *why)
{
    res_item_t running[RES_COUNT];
    int n = resman_running(running, RES_COUNT, (res_id_t)exclude);

    lv_obj_t *mb = ui_dialog("Not enough free memory", 296, LV_SIZE_CONTENT);
    s_lowmem_mb = mb;

    char text[240];
    unsigned freek = (unsigned)(resman_free_internal() / 1024);
    unsigned blockk = (unsigned)(resman_largest_internal() / 1024);
    if (why)
        snprintf(text, sizeof(text), "%s%s", why,
                 n > 0 ? " Stop one of the features below and try again." : " Nothing else is running to stop.");
    else if (n > 0)
        snprintf(text, sizeof(text),
                 "Can't start %s: only %uK internal RAM free (%uK block). Stop one of the features below and try again.",
                 trying, freek, blockk);
    else
        snprintf(text, sizeof(text),
                 "Can't start %s: only %uK internal RAM free (%uK block), and nothing else to stop.",
                 trying, freek, blockk);
    lv_msgbox_add_text(mb, text);

    for (int i = 0; i < n; i++) {
        char lbl[32];
        snprintf(lbl, sizeof(lbl), LV_SYMBOL_STOP " %s", running[i].name);
        lv_obj_t *b = ui_dialog_button(mb, lbl, UI_BTN_DANGER);
        lv_obj_add_event_cb(b, on_lowmem_stop, LV_EVENT_CLICKED, (void *)(intptr_t)running[i].id);
    }
    lv_obj_t *no = ui_dialog_button(mb, "Cancel", UI_BTN_SECONDARY);
    lv_obj_add_event_cb(no, on_lowmem_cancel, LV_EVENT_CLICKED, nullptr);
}

/* ---------------- effects ---------------- */

static void enter_exec(void *obj, int32_t v)
{
    /* v: 0 -> 256 */
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)(v >= 256 ? 255 : v), 0);
    lv_obj_set_style_translate_y((lv_obj_t *)obj, 8 - v * 8 / 256, 0);
}

void ui_anim_enter(lv_obj_t *obj, uint32_t delay_ms)
{
    enter_exec(obj, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, enter_exec);
    lv_anim_set_values(&a, 0, 256);
    lv_anim_set_duration(&a, 240);
    lv_anim_set_delay(&a, delay_ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static void toast_out_ready(lv_anim_t *a)
{
    lv_obj_t *t = (lv_obj_t *)a->var;
    if (t == s_toast) s_toast = nullptr;
    lv_obj_delete(t);
}

static void toast_opa_exec(void *obj, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

void ui_toast(const char *text, lv_color_t color)
{
    if (s_toast) {
        lv_anim_delete(s_toast, nullptr);
        lv_obj_delete(s_toast);
    }
    lv_obj_t *t = lv_obj_create(lv_layer_top());
    s_toast = t;
    lv_obj_remove_style_all(t);
    lv_obj_set_size(t, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(t, 300, 0);
    lv_obj_set_style_bg_color(t, UI_COL_CARD_HI, 0);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(t, UI_RADIUS, 0);
    lv_obj_set_style_border_color(t, color, 0);
    lv_obj_set_style_border_width(t, 1, 0);
    lv_obj_set_style_border_side(t, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(t, 3, 0);
    lv_obj_set_style_radius(t, UI_RADIUS, 0);
    lv_obj_set_style_pad_hor(t, 10, 0);
    lv_obj_set_style_pad_ver(t, 6, 0);
    lv_obj_remove_flag(t, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *l = ui_label(t, &lv_font_montserrat_12, UI_COL_TEXT, text);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_width(l, 272, 0);
    lv_obj_align(t, LV_ALIGN_BOTTOM_MID, 0, -10);
    ui_anim_enter(t, 0);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, t);
    lv_anim_set_exec_cb(&a, toast_opa_exec);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_duration(&a, 300);
    lv_anim_set_delay(&a, 2200);
    lv_anim_set_completed_cb(&a, toast_out_ready);
    lv_anim_start(&a);
}

/* ---------------- signal glyph ---------------- */

lv_color_t ui_rssi_color(int rssi)
{
    if (rssi >= -60) return UI_COL_GOOD;
    if (rssi >= -75) return UI_COL_ACCENT;
    return UI_COL_BAD;
}

lv_obj_t *ui_signal_bars(lv_obj_t *parent, int rssi)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 15, 13);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < 4; i++) {
        lv_obj_t *bar = lv_obj_create(box);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 3, 4 + i * 3);
        lv_obj_align(bar, LV_ALIGN_BOTTOM_LEFT, i * 4, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    }
    ui_signal_bars_set(box, rssi);
    return box;
}

void ui_signal_bars_set(lv_obj_t *bars, int rssi)
{
    int level = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -78 ? 2 : rssi >= -88 ? 1 : 0;
    lv_color_t on = ui_rssi_color(rssi);
    for (int i = 0; i < 4; i++) {
        lv_obj_set_style_bg_color(lv_obj_get_child(bars, i), i < level ? on : UI_COL_BORDER, 0);
    }
}

void ui_fmt_mac(char *buf, size_t len, const uint8_t mac[6])
{
    snprintf(buf, len, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* ---------------- boot / init ---------------- */

/* The physical BOOT and USER (power) buttons. BOOT cycles the main views on
   top-level screens and backs out of sub-screens; USER hibernates the display. */
#define BOOT_LONG_TICKS 30 /* 30 * 50 ms = 1.5 s hold to power off */

static void boot_button_poll(lv_timer_t *)
{
    static bool boot_was_down, user_was_down;
    static int boot_ticks;
    static bool boot_long_fired, boot_woke;

    bool user_down = board_user_button_pressed();
    if (user_down && !user_was_down) {
        if (board_display_asleep()) board_display_wake(g_settings.brightness);
        else board_display_sleep();
    }
    user_was_down = user_down;

    bool boot_down = board_boot_button_pressed();
    if (boot_down && !boot_was_down) {
        /* press: start timing the hold; a press that wakes the display does nothing else */
        boot_ticks = 0;
        boot_long_fired = false;
        boot_woke = board_display_asleep();
        if (boot_woke) board_display_wake(g_settings.brightness);
    } else if (boot_down) {
        /* long hold -> deep sleep (the RST button only resets, so BOOT powers off) */
        if (!boot_long_fired && !boot_woke && ++boot_ticks >= BOOT_LONG_TICKS && !board_display_asleep()) {
            boot_long_fired = true;
            boot_mode_sleep();
        }
    } else if (boot_was_down && !boot_long_fired && !boot_woke) {
        /* short press on release: cycle the top-level views or back out of a sub-screen */
        if (s_current == UI_SCR_MENU) ui_go(UI_SCR_CLOCK);
        else if (s_current == UI_SCR_CLOCK) ui_go(UI_SCR_SYSTEM);
        else if (s_current == UI_SCR_SYSTEM) ui_go(UI_SCR_MENU);
        else if (s_current != UI_SCR_CALIBRATE) ui_back();
    }
    boot_was_down = boot_down;
}

void ui_init(bool need_calibration, ui_screen_id_t start)
{
    ui_theme_apply(g_settings.palette);
    lv_timer_create(update_status, 1000, nullptr);
    lv_timer_create(boot_button_poll, 50, nullptr);

    if (start != UI_SCR_MENU && !need_calibration) {
        /* RST shortcut: skip the splash so the view shows up right away */
        set_current(start);
        lv_screen_load(create_screen(start));
        return;
    }
    ui_splash_show(need_calibration, start);
}
