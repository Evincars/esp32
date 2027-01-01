#pragma once

#include <cstddef>
#include <cstdint>

#include "lvgl.h"

/* ---------- palette ---------- */
/* Every screen draws from one palette: neutrals plus three signal colors
   (accent = interactive / highlight, good = healthy / connected, bad = errors / weak). */
typedef struct {
    const char *name;
    uint32_t bg, header, surface, surface_hi, border, text, text_dim;
    uint32_t accent, good, bad;
} ui_palette_t;

#define UI_PALETTE_COUNT 14
extern const ui_palette_t UI_PALETTES[UI_PALETTE_COUNT];
extern const ui_palette_t *g_pal;

/* Switches the palette and the LVGL theme; screens built afterwards use it. */
void ui_theme_apply(int index);

/* Dashboard background wallpapers (procedural, drawn with LVGL - no image assets).
   Index 0 is "None"; g_settings.wallpaper selects one. */
#define UI_WALLPAPER_COUNT 5
extern const char *const UI_WALLPAPER_NAMES[UI_WALLPAPER_COUNT];

/* Image wallpapers: PNGs the user drops in /sdcard/wallpapers or /flash/wallpapers.
   ui_wallpaper_images fills `paths` (full path) and `names` (file name without the
   .png) and returns the count, at most UI_WALLPAPER_IMG_MAX. */
#define UI_WALLPAPER_IMG_MAX 12
int ui_wallpaper_images(char paths[][64], char names[][40], int max);

#define UI_COL_BG lv_color_hex(g_pal->bg)
#define UI_COL_HEADER lv_color_hex(g_pal->header)
#define UI_COL_CARD lv_color_hex(g_pal->surface)
#define UI_COL_CARD_HI lv_color_hex(g_pal->surface_hi)
#define UI_COL_BORDER lv_color_hex(g_pal->border)
#define UI_COL_TEXT lv_color_hex(g_pal->text)
#define UI_COL_TEXT_DIM lv_color_hex(g_pal->text_dim)
#define UI_COL_ACCENT lv_color_hex(g_pal->accent)
#define UI_COL_GOOD lv_color_hex(g_pal->good)
#define UI_COL_BAD lv_color_hex(g_pal->bad)
/* Text on top of a filled accent/good/bad surface. */
#define UI_COL_ON_FILL lv_color_hex(g_pal->bg)

/* Taiga UI-like shapes: 8 px controls and cards, 6 px small chips/keys */
#define UI_RADIUS 8
#define UI_RADIUS_S 6
/* Neutral tinted fill (secondary buttons, fields): level 1 = rest, 2 = pressed. */
lv_color_t ui_col_neutral(int level);
#define UI_HEADER_H 26
#define UI_CONTENT_H (240 - UI_HEADER_H)

typedef enum {
    UI_SCR_MENU,
    UI_SCR_SCANNER,
    UI_SCR_CHANNELS,
    UI_SCR_NETWORK,
    UI_SCR_PORTS,
    UI_SCR_SNIFFER,
    UI_SCR_PACKET,
    UI_SCR_DEAUTH,
    UI_SCR_BEACON,
    UI_SCR_ROGUE,
    UI_SCR_CSI,
    UI_SCR_LOCATE,
    UI_SCR_REPEATER,
    UI_SCR_IDENTITY,
    UI_SCR_BLUETOOTH,
    UI_SCR_TVCAST,
    UI_SCR_SSH,
    UI_SCR_WEB,
    UI_SCR_SYSTEM,
    UI_SCR_TASKS,
    UI_SCR_CLOCK,
    UI_SCR_SETTINGS,
    UI_SCR_ABOUT,
    UI_SCR_CALIBRATE,
    UI_SCR_SPECTRUM,
    UI_SCR_SDCARD,
    UI_SCR_FTP,
    UI_SCR_FILES,
    UI_SCR_PING,
    UI_SCR_FLIGHTS,
    UI_SCR_WG,
    UI_SCR_HANDSHAKE,
    UI_SCR_KARMA,
    UI_SCR_BLESPAM,
    UI_SCR_PWN,
    UI_SCR_ARP,
    UI_SCR_BADBLE,
} ui_screen_id_t;

/* Entry point: shows the splash (normal boots), then calibration if needed, then `start`. */
void ui_init(bool need_calibration, ui_screen_id_t start);

/* ---------- navigation ---------- */
void ui_go(ui_screen_id_t id);
/* Back = return to the main menu (BOOT button does the same), unless the
   current screen redirected it with ui_set_back_target(). */
void ui_back(void);
void ui_set_back_target(ui_screen_id_t id);
/* Marks a modal (the keyboard) as active so Back returns to `back_to`. */
void ui_modal_enter(ui_screen_id_t back_to);
/* Rebuilds the current screen in place (after a palette change). */
void ui_reload(void);
/* Loads an already-built screen with a slide animation. */
void ui_load(lv_obj_t *scr, bool forward);

/* ---------- building blocks (ui_common.cpp) ---------- */
/* Creates a screen with the shared header; returns the content area below it. */
lv_obj_t *ui_screen_create(const char *title, bool with_back);
lv_obj_t *ui_card(lv_obj_t *parent);
lv_obj_t *ui_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, const char *text);
/* Filled button in `color` (accent for primary actions, bad for destructive ones). */
lv_obj_t *ui_button(lv_obj_t *parent, const char *text, lv_color_t color);
/* Soft neutral ("secondary") button for secondary actions. */
lv_obj_t *ui_button_outline(lv_obj_t *parent, const char *text);
/* Text-only ("flat") button in the accent colour, for minor actions. */
lv_obj_t *ui_button_flat(lv_obj_t *parent, const char *text);
/* Small upper-case caption above a group of rows. */
lv_obj_t *ui_caption(lv_obj_t *parent, const char *text);
/* "key   value" row inside a card; returns the value label. */
lv_obj_t *ui_kv_row(lv_obj_t *parent, const char *key);
/* Thin progress bar in the accent color. */
lv_obj_t *ui_bar(lv_obj_t *parent, int32_t w, int32_t h);
/* Timer that is deleted together with the screen `owner` belongs to. */
lv_timer_t *ui_screen_timer(lv_obj_t *owner, lv_timer_cb_t cb, uint32_t period_ms, void *user);
void ui_toast(const char *text, lv_color_t color);
/* Short slide-up + fade-in entrance effect. */
void ui_anim_enter(lv_obj_t *obj, uint32_t delay_ms);
/* Signal-strength glyph: 4 bars filled by RSSI. */
lv_obj_t *ui_signal_bars(lv_obj_t *parent, int rssi);
void ui_signal_bars_set(lv_obj_t *bars, int rssi);
lv_color_t ui_rssi_color(int rssi);
void ui_fmt_mac(char *buf, size_t len, const uint8_t mac[6]);
/* Full-screen panel over the screen `on` belongs to (deleted with that screen), with
   a title bar and a close button; Back / BOOT close it first. Returns the scrollable
   body (flex column). `title_out`, if given, receives the title label. */
lv_obj_t *ui_sheet(lv_obj_t *on, const char *title, lv_obj_t **title_out = nullptr);
/* Closes the sheet that `child` is part of. */
void ui_sheet_close(lv_obj_t *child);
/* Fixed per-OSI-layer colors (1..7), shared by the packet views. */
lv_color_t ui_layer_color(int osi);
/* Heat-map ramp for 0..255 (dark blue - cyan - green - yellow - red), for waterfalls. */
lv_color_t ui_heat_color(int v);
/* Compact dialog (slim header, content-sized buttons on the right). `w`/`h` in
   px (h = LV_SIZE_CONTENT to fit). Add text with lv_msgbox_add_text and buttons
   with ui_dialog_button; close with lv_msgbox_close. */
lv_obj_t *ui_dialog(const char *title, int32_t w, int32_t h);
typedef enum { UI_BTN_PRIMARY, UI_BTN_SECONDARY, UI_BTN_DANGER } ui_btn_kind_t;
lv_obj_t *ui_dialog_button(lv_obj_t *mb, const char *text, ui_btn_kind_t kind);
/* Adds an always-visible close "X" to a dialog's header (the header stays put
   while a long body scrolls), so the user never scrolls to the bottom to close. */
void ui_dialog_add_close(lv_obj_t *mb);
/* Simple yes/no dialog; `on_yes` runs when the confirm button is pressed. */
void ui_confirm(const char *title, const char *text, const char *yes, lv_color_t yes_color, void (*on_yes)(void));
/* Scrollable, dismissable explanation popup (one "Got it" button). */
void ui_info(const char *title, const char *body);
/* Small round "i" button that opens ui_info(title, body) when tapped. `title` and
   `body` must stay valid for the button's lifetime (string literals are fine). */
lv_obj_t *ui_info_btn(lv_obj_t *parent, const char *title, const char *body);

/* Not-enough-internal-RAM dialog: names `trying` (what the user tried to start)
   and offers a Stop button for each running heavy feature so they can free RAM
   and try again. `exclude` is the feature being started (RES_COUNT for none).
   Takes a plain int to avoid pulling resman.h into every UI translation unit. */
void ui_lowmem_dialog(const char *trying, int exclude);
/* Same dialog with a custom explanation `why` (e.g. "not enough PSRAM ..."). */
void ui_lowmem_dialog_msg(const char *trying, int exclude, const char *why);
/* true if starting a feature that needs ~`need` bytes is likely to fail now. */
bool ui_lowmem(unsigned need);

/* ---------- screens ---------- */
lv_obj_t *ui_menu_create(void);
lv_obj_t *ui_scanner_create(void);
lv_obj_t *ui_channels_create(void);
lv_obj_t *ui_network_create(void);
lv_obj_t *ui_ports_create(void);
lv_obj_t *ui_sniffer_create(void);
lv_obj_t *ui_packet_create(void);
lv_obj_t *ui_deauth_create(void);
lv_obj_t *ui_beacon_create(void);
lv_obj_t *ui_handshake_create(void);
lv_obj_t *ui_karma_create(void);
lv_obj_t *ui_blespam_create(void);
lv_obj_t *ui_pwn_create(void);
lv_obj_t *ui_arp_create(void);
lv_obj_t *ui_badble_create(void);
lv_obj_t *ui_rogue_create(void);
lv_obj_t *ui_csi_create(void);
lv_obj_t *ui_locate_create(void);
lv_obj_t *ui_repeater_create(void);
lv_obj_t *ui_identity_create(void);
lv_obj_t *ui_bluetooth_create(void);
lv_obj_t *ui_tvcast_create(void);
/* Selected TV's name for the dashboard tile; out[0]=0 if none chosen yet. */
void ui_tvcast_selected_name(char *out, size_t cap);
lv_obj_t *ui_ssh_create(void);
lv_obj_t *ui_web_create(void);
lv_obj_t *ui_system_create(void);
lv_obj_t *ui_tasks_create(void);
lv_obj_t *ui_spectrum_create(void);
lv_obj_t *ui_sdcard_create(void);
lv_obj_t *ui_ftp_create(void);
lv_obj_t *ui_files_create(void);
lv_obj_t *ui_ping_create(void);
lv_obj_t *ui_flights_create(void);
lv_obj_t *ui_wg_create(void);
/* Once a second from the status timer: visible satellite pass alerts (any screen). */
void ui_flights_bg_tick(void);
/* Stop the flight radar task (dashboard tile button); pass alerts leave it off. */
void ui_flights_kill(void);
lv_obj_t *ui_clock_create(void);
lv_obj_t *ui_settings_create(void);
lv_obj_t *ui_about_create(void);
lv_obj_t *ui_calibrate_create(void);
void ui_splash_show(bool then_calibrate, ui_screen_id_t then);

/* Opens the port scanner pre-set to one host (ip in network byte order). */
void ui_ports_open(uint32_t ip);
/* Opens the dissection of one captured packet. */
void ui_packet_open(uint32_t seq);

/* ---------- text entry + connect flow (ui_keyboard.cpp) ---------- */
typedef void (*ui_text_done_cb_t)(const char *text, void *user);
/* On-screen keyboard as a full-screen layer over the current screen, so Back /
   Cancel only close it and whatever was open below (a settings sheet) stays.
   `on_done` runs with the text on OK; it may navigate (ui_go rebuilds the screen,
   which also removes the keyboard), call ui_text_input_close() to stay on the
   page as it is, or do neither to keep the keyboard open (invalid input).
   `back_to` is kept for older callers and no longer used. */
void ui_text_input(const char *title, const char *placeholder, const char *initial, bool password,
                   ui_text_done_cb_t on_done, void *user, ui_screen_id_t back_to);
void ui_text_input_close(void);
/* Asks for a password when needed, then connects and switches to the Network screen. */
void ui_connect_flow(const char *ssid, bool needs_password);
