#include <cstdio>
#include <cstring>

#include "sdcard.h"
#include "ui.h"

static struct {
    lv_obj_t *state, *card, *cap, *bus, *fs, *space;
    lv_obj_t *prog_box, *prog_bar, *prog_lbl, *msg;
    lv_obj_t *rescan, *format;
    sd_state_t last_state;
} S;

/* Decimal units, like the size printed on the card (256 GB = 256e9 bytes). */
static void fmt_size(char *buf, size_t n, uint64_t bytes)
{
    if (bytes >= 1000000000ull) snprintf(buf, n, "%.1f GB", bytes / 1e9);
    else if (bytes >= 1000000ull) snprintf(buf, n, "%.0f MB", bytes / 1e6);
    else snprintf(buf, n, "%llu KB", (unsigned long long)(bytes / 1000));
}

static void set_enabled(lv_obj_t *btn, bool on)
{
    if (on) lv_obj_remove_state(btn, LV_STATE_DISABLED);
    else lv_obj_add_state(btn, LV_STATE_DISABLED);
    lv_obj_set_style_opa(btn, on ? LV_OPA_COVER : LV_OPA_50, 0);
}

static void poll(lv_timer_t *)
{
    sd_status_t st;
    sdcard_status(&st);
    bool busy = sdcard_busy();

    const char *state;
    lv_color_t col = UI_COL_TEXT;
    switch (st.state) {
    case SD_ST_PROBING: state = "Checking..."; col = UI_COL_ACCENT; break;
    case SD_ST_NO_CARD: state = "No card"; col = UI_COL_BAD; break;
    case SD_ST_READY:
        state = st.mounted ? "Mounted" : "Not mounted";
        col = st.mounted ? UI_COL_GOOD : UI_COL_ACCENT;
        break;
    case SD_ST_FORMATTING: state = "Formatting"; col = UI_COL_ACCENT; break;
    case SD_ST_ERROR: state = "Error"; col = UI_COL_BAD; break;
    default: state = "-"; break;
    }
    lv_label_set_text(S.state, state);
    lv_obj_set_style_text_color(S.state, col, 0);

    bool have_card = st.capacity > 0 && st.state != SD_ST_NO_CARD;
    if (have_card) {
        const char *vendor = sdcard_vendor(st.mfg_id);
        if (vendor) lv_label_set_text_fmt(S.card, "%s %s", vendor, st.name);
        else lv_label_set_text_fmt(S.card, "%s (mfg 0x%02X)", st.name, st.mfg_id);
        char cap[16];
        fmt_size(cap, sizeof(cap), st.capacity);
        lv_label_set_text_fmt(S.cap, "%s  %s", cap, st.type);
        lv_label_set_text_fmt(S.bus, "SDMMC 1-bit, %d MHz", st.freq_khz / 1000);
    } else {
        lv_label_set_text(S.card, "-");
        lv_label_set_text(S.cap, "-");
        lv_label_set_text(S.bus, "-");
    }

    if (st.mounted && st.cluster) {
        lv_label_set_text_fmt(S.fs, "%s, %lu KB clusters", st.fs, (unsigned long)(st.cluster / 1024));
        lv_obj_set_style_text_color(S.fs, UI_COL_GOOD, 0);
        char fr[16], tot[16];
        fmt_size(fr, sizeof(fr), st.free);
        fmt_size(tot, sizeof(tot), st.total);
        lv_label_set_text_fmt(S.space, "%s free of %s", fr, tot);
    } else {
        lv_label_set_text(S.fs, have_card ? st.fs : "-");
        bool foreign = have_card && strcmp(st.fs, "-") != 0;
        lv_obj_set_style_text_color(S.fs, foreign ? UI_COL_BAD : UI_COL_TEXT, 0);
        lv_label_set_text(S.space, "-");
    }

    bool formatting = st.state == SD_ST_FORMATTING;
    if (formatting) {
        lv_obj_remove_flag(S.prog_box, LV_OBJ_FLAG_HIDDEN);
        lv_bar_set_value(S.prog_bar, st.progress, LV_ANIM_ON);
        lv_label_set_text_fmt(S.prog_lbl, "%s  %d%%", st.msg, st.progress);
    } else {
        lv_obj_add_flag(S.prog_box, LV_OBJ_FLAG_HIDDEN);
    }

    lv_label_set_text(S.msg, formatting ? "" : st.msg);
    lv_obj_set_style_text_color(S.msg, st.state == SD_ST_ERROR || st.state == SD_ST_NO_CARD ? UI_COL_BAD
                                                                                          : UI_COL_TEXT_DIM, 0);

    set_enabled(S.rescan, !busy);
    set_enabled(S.format, !busy && have_card);

    if (S.last_state == SD_ST_FORMATTING && st.state != SD_ST_FORMATTING) {
        if (st.state == SD_ST_READY) ui_toast("SD card formatted as FAT32", UI_COL_GOOD);
        else ui_toast("Format failed", UI_COL_BAD);
    }
    S.last_state = st.state;
}

static void on_rescan(lv_event_t *)
{
    if (!sdcard_probe_async()) ui_toast("SD card is busy", UI_COL_BAD);
}

static void do_format(void)
{
    if (!sdcard_format_fat32_async()) ui_toast("SD card is busy", UI_COL_BAD);
}

static void on_format(lv_event_t *)
{
    sd_status_t st;
    sdcard_status(&st);
    static char text[200];
    char cap[16];
    fmt_size(cap, sizeof(cap), st.capacity);
    snprintf(text, sizeof(text),
             "This ERASES EVERYTHING on the %s card (%s now) and creates one FAT32 partition. "
             "It can't be undone.",
             cap, st.fs);
    ui_confirm("Format SD card", text, "Format", UI_COL_BAD, do_format);
}

lv_obj_t *ui_sdcard_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("SD card", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 6, 0);

    lv_obj_t *card = ui_card(content);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    S.state = ui_kv_row(card, "State");
    S.card = ui_kv_row(card, "Card");
    S.cap = ui_kv_row(card, "Capacity");
    S.bus = ui_kv_row(card, "Bus");
    S.fs = ui_kv_row(card, "Filesystem");
    S.space = ui_kv_row(card, "Space");

    /* progress (only while formatting) */
    S.prog_box = lv_obj_create(content);
    lv_obj_remove_style_all(S.prog_box);
    lv_obj_set_size(S.prog_box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(S.prog_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(S.prog_box, 3, 0);
    S.prog_lbl = ui_label(S.prog_box, &lv_font_montserrat_12, UI_COL_ACCENT, "");
    S.prog_bar = ui_bar(S.prog_box, LV_PCT(100), 8);
    lv_bar_set_range(S.prog_bar, 0, 100);
    lv_obj_add_flag(S.prog_box, LV_OBJ_FLAG_HIDDEN);

    S.msg = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(S.msg, LV_PCT(100));

    lv_obj_t *row = lv_obj_create(content);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 6, 0);
    S.rescan = ui_button_outline(row, "Rescan");
    lv_obj_set_size(S.rescan, 92, 32);
    lv_obj_add_event_cb(S.rescan, on_rescan, LV_EVENT_CLICKED, nullptr);
    S.format = ui_button(row, "Format FAT32", UI_COL_BAD);
    lv_obj_set_flex_grow(S.format, 1);
    lv_obj_set_height(S.format, 32);
    lv_obj_add_event_cb(S.format, on_format, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *note = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM,
                              "Quick format: new MBR with one FAT32 partition (4 MiB aligned, 2 FATs, 32 KB "
                              "clusters on cards over 32 GB). Big cards ship as exFAT, which this firmware can't "
                              "mount. FAT32 limits a single file to 4 GB. A 256 GB card takes under a minute.");
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(note, LV_PCT(100));

    /* first visit (or card swapped after "no card"): look at the slot */
    sd_status_t st;
    sdcard_status(&st);
    if (!sdcard_busy() && (st.state == SD_ST_UNKNOWN || st.state == SD_ST_NO_CARD || st.state == SD_ST_ERROR))
        sdcard_probe_async();

    lv_timer_t *t = ui_screen_timer(content, poll, 250, nullptr);
    poll(t);
    return lv_obj_get_screen(content);
}
