#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

#include "esp_flash.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "flashfs.h"
#include "sdcard.h"
#include "ui.h"
#include "esp_attr.h"

/* Device file browser for internal flash (/flash) and the SD card (/sdcard).
   Directories first, then files with their size (at the internal-flash root
   also the partition table). Tapping a directory descends;
   the Up button climbs back. Read-only: it shows what is where, nothing else. */

#define FILES_MAX 128

typedef struct {
    char name[64];
    bool dir;
    uint32_t size;
} entry_t;

static struct {
    lv_obj_t *seg_flash, *seg_sd, *path_lbl, *info_lbl, *list, *up_btn;
    int root;              /* 0 = flash, 1 = sd */
    char path[256];        /* current absolute path, including the mount root */
} S;

static const char *root_mount(int r) { return r == 0 ? FLASHFS_MOUNT : SDCARD_MOUNT; }

/* short name for a partition's subtype, so the table reads like the one esptool
   prints when flashing (name / type / subtype / size @ offset) */
static const char *subtype_name(const esp_partition_t *p)
{
    if (p->type == ESP_PARTITION_TYPE_APP) {
        if (p->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY) return "factory";
        if (p->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN && p->subtype <= ESP_PARTITION_SUBTYPE_APP_OTA_MAX)
            return "ota";
        if (p->subtype == ESP_PARTITION_SUBTYPE_APP_TEST) return "test";
        return "app";
    }
    switch (p->subtype) {
    case ESP_PARTITION_SUBTYPE_DATA_OTA: return "otadata";
    case ESP_PARTITION_SUBTYPE_DATA_PHY: return "phy";
    case ESP_PARTITION_SUBTYPE_DATA_NVS: return "nvs";
    case ESP_PARTITION_SUBTYPE_DATA_NVS_KEYS: return "nvskeys";
    case ESP_PARTITION_SUBTYPE_DATA_COREDUMP: return "coredump";
    case ESP_PARTITION_SUBTYPE_DATA_SPIFFS: return "spiffs";
    case ESP_PARTITION_SUBTYPE_DATA_FAT: return "fat";
    default: return "data";
    }
}

static void fmt_part_size(char *out, size_t n, uint32_t b)
{
    if (b >= 1024u * 1024 && b % (1024u * 1024) == 0) snprintf(out, n, "%u MB", (unsigned)(b / (1024u * 1024)));
    else if (b >= 1024u * 1024) snprintf(out, n, "%.1f MB", b / (1024.0 * 1024.0));
    else snprintf(out, n, "%u KB", (unsigned)(b / 1024));
}

/* one colour per kind of partition, shared by the map bar and the rows */
static lv_color_t part_color(const esp_partition_t *p)
{
    if (p->type == ESP_PARTITION_TYPE_APP) return UI_COL_ACCENT;
    switch (p->subtype) {
    case ESP_PARTITION_SUBTYPE_DATA_NVS:
    case ESP_PARTITION_SUBTYPE_DATA_NVS_KEYS: return UI_COL_GOOD;
    case ESP_PARTITION_SUBTYPE_DATA_SPIFFS:
    case ESP_PARTITION_SUBTYPE_DATA_FAT: return lv_color_hex(0xD29922);
    case ESP_PARTITION_SUBTYPE_DATA_COREDUMP: return UI_COL_BAD;
    default: return UI_COL_TEXT_DIM;
    }
}

static const char *part_role(const esp_partition_t *p)
{
    if (p == esp_ota_get_running_partition()) return "running firmware";
    if (p->type == ESP_PARTITION_TYPE_APP) return "firmware slot";
    switch (p->subtype) {
    case ESP_PARTITION_SUBTYPE_DATA_NVS: return "settings (key-value store)";
    case ESP_PARTITION_SUBTYPE_DATA_NVS_KEYS: return "NVS encryption keys";
    case ESP_PARTITION_SUBTYPE_DATA_OTA: return "which firmware slot boots";
    case ESP_PARTITION_SUBTYPE_DATA_PHY: return "radio calibration";
    case ESP_PARTITION_SUBTYPE_DATA_COREDUMP: return "crash dump";
    case ESP_PARTITION_SUBTYPE_DATA_SPIFFS:
    case ESP_PARTITION_SUBTYPE_DATA_FAT: return "file system";
    default: return "data";
    }
}

/* plain-language explanation of what a partition is for, for non-firmware folks */
static const char *part_explain(const esp_partition_t *p)
{
    if (p->type == ESP_PARTITION_TYPE_APP)
        return "The program itself - this toolkit's compiled firmware. The chip boots "
               "from here. 'factory' is the slot flashed over USB; 'ota' slots would "
               "hold updates installed over the air.";
    switch (p->subtype) {
    case ESP_PARTITION_SUBTYPE_DATA_NVS:
        return "NVS = Non-Volatile Storage: a small key-value store that keeps your "
               "settings across reboots - brightness, palette, saved Wi-Fi, FTP login, "
               "radar favourites and so on.";
    case ESP_PARTITION_SUBTYPE_DATA_NVS_KEYS:
        return "Encryption keys used to protect the NVS settings store when flash "
               "encryption is enabled.";
    case ESP_PARTITION_SUBTYPE_DATA_OTA:
        return "otadata: a tiny marker that records which firmware slot the chip "
               "should boot next, used when updating over the air.";
    case ESP_PARTITION_SUBTYPE_DATA_PHY:
        return "phy_init: factory radio-calibration data for the Wi-Fi and Bluetooth "
               "PHY (transmit power, frequency trim). Set once, read at every boot.";
    case ESP_PARTITION_SUBTYPE_DATA_COREDUMP:
        return "Space reserved for a crash dump: if the firmware panics, a snapshot "
               "of memory is written here so the fault can be analysed later.";
    case ESP_PARTITION_SUBTYPE_DATA_SPIFFS:
        return "SPIFFS file system - the on-board 'internal flash' drive you see in "
               "this browser. It holds files directly on the chip, no SD card needed "
               "(captures, the Rogue-AP portal, etc).";
    case ESP_PARTITION_SUBTYPE_DATA_FAT:
        return "A FAT file system stored in the chip's own flash (not the SD card).";
    default:
        return "A reserved data region of the on-board flash.";
    }
}

static void on_part_row(lv_event_t *e)
{
    const esp_partition_t *p = (const esp_partition_t *)lv_event_get_user_data(e);
    static char body[900];
    char sz[16];
    fmt_part_size(sz, sizeof(sz), p->size);
    int n = snprintf(body, sizeof(body),
             "%s\n\n%s\n\nThis is a region of the chip's internal flash memory, not a file.\n\n"
             "Type: %s / %s\nSize: %s (%lu bytes)\nStart: 0x%06lx\nEnd: 0x%06lx\nEncrypted: %s%s",
             part_explain(p), part_role(p), p->type == ESP_PARTITION_TYPE_APP ? "app" : "data", subtype_name(p), sz,
             (unsigned long)p->size, (unsigned long)p->address, (unsigned long)(p->address + p->size - 1),
             p->encrypted ? "yes" : "no", p->readonly ? "\nRead-only" : "");
    /* Read-only peek at the first bytes so you can see what's actually stored
       (8 bytes per line keeps each line inside the screen width). Reading never
       changes anything; formatting a partition is offered in the web Files tab. */
    uint8_t buf[64];
    uint32_t rl = p->size < sizeof(buf) ? (uint32_t)p->size : (uint32_t)sizeof(buf);
    if (n > 0 && n < (int)sizeof(body) && esp_partition_read(p, 0, buf, rl) == ESP_OK) {
        n += snprintf(body + n, sizeof(body) - n, "\n\nFirst %u bytes (hex):", (unsigned)rl);
        for (uint32_t i = 0; i < rl && n > 0 && n < (int)sizeof(body) - 4; i++)
            n += snprintf(body + n, sizeof(body) - n, "%s%02x", (i % 8 == 0) ? "\n" : " ", buf[i]);
        if (n > 0 && n < (int)sizeof(body))
            snprintf(body + n, sizeof(body) - n, "\n\nTo read more or format it, open the web Files tab.");
    }
    static char title[24];
    strlcpy(title, p->label, sizeof(title));
    ui_info(title, body);
}

/* The internal-flash layout as part of the root listing: a proportional map
   of the chip, then one aligned row per partition (name, type, size, offset). */
static void add_partitions(lv_obj_t *list)
{
    uint32_t chip = 0;
    esp_flash_get_size(nullptr, &chip);
    const esp_partition_t *parts[24];
    int n = 0;
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    while (it && n < 24) {
        parts[n++] = esp_partition_get(it);
        it = esp_partition_next(it);
    }
    if (it) esp_partition_iterator_release(it);
    std::sort(parts, parts + n, [](const esp_partition_t *a, const esp_partition_t *b) { return a->address < b->address; });
    uint32_t end = 0;
    for (int i = 0; i < n; i++) end = std::max(end, parts[i]->address + parts[i]->size);
    if (chip < end) chip = end;

    char cap[48];
    snprintf(cap, sizeof(cap), "PARTITIONS - %u MB FLASH", (unsigned)((chip + 1024u * 1024 - 1) / (1024u * 1024)));
    lv_obj_t *c = ui_caption(list, cap);
    lv_obj_set_style_pad_top(c, 6, 0);

    /* map bar: each partition at its offset, 2 px minimum so tiny ones show */
    const int32_t BW = 308 - 2;
    lv_obj_t *bar = lv_obj_create(list);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, BW + 2, 10);
    lv_obj_set_style_radius(bar, 5, 0);
    lv_obj_set_style_clip_corner(bar, true, 0);
    lv_obj_set_style_bg_color(bar, ui_col_neutral(1), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < n && chip; i++) {
        int32_t x0 = (int32_t)((uint64_t)parts[i]->address * BW / chip);
        int32_t w = std::max<int32_t>(2, (int32_t)((uint64_t)parts[i]->size * BW / chip) - 1);
        lv_obj_t *seg = lv_obj_create(bar);
        lv_obj_remove_style_all(seg);
        lv_obj_set_pos(seg, x0 + 1, 0);
        lv_obj_set_size(seg, w, 10);
        lv_obj_set_style_bg_color(seg, part_color(parts[i]), 0);
        lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
        lv_obj_remove_flag(seg, LV_OBJ_FLAG_CLICKABLE);
    }

    lv_obj_t *hint = ui_label(list, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "tap a row for what it is");
    lv_obj_set_style_pad_bottom(hint, 2, 0);

    const esp_partition_t *running = esp_ota_get_running_partition();
    for (int i = 0; i < n; i++) {
        const esp_partition_t *p = parts[i];
        lv_obj_t *row = lv_button_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 30);
        lv_obj_set_style_bg_color(row, UI_COL_CARD, 0);
        lv_obj_set_style_bg_color(row, UI_COL_CARD_HI, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, UI_RADIUS, 0);
        lv_obj_set_style_pad_hor(row, 8, 0);
        lv_obj_add_event_cb(row, on_part_row, LV_EVENT_CLICKED, (void *)p);

        lv_obj_t *dot = lv_obj_create(row);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 8, 8);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, part_color(p), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_align(dot, LV_ALIGN_LEFT_MID, 0, 0);

        /* fixed columns: name | type/subtype | size | offset */
        lv_obj_t *nm = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, p->label);
        lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
        lv_obj_set_width(nm, 82);
        lv_obj_align(nm, LV_ALIGN_LEFT_MID, 14, p == running ? -6 : 0);
        if (p == running) {
            lv_obj_t *rl = ui_label(row, &lv_font_montserrat_10, UI_COL_GOOD, "running");
            lv_obj_align(rl, LV_ALIGN_LEFT_MID, 14, 7);
        }
        char ty[20];
        snprintf(ty, sizeof(ty), "%s/%s", p->type == ESP_PARTITION_TYPE_APP ? "app" : "data", subtype_name(p));
        lv_obj_t *tl = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, ty);
        lv_obj_set_width(tl, 82);
        lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);
        lv_obj_align(tl, LV_ALIGN_LEFT_MID, 100, 0);
        char sz[16];
        fmt_part_size(sz, sizeof(sz), p->size);
        lv_obj_t *sl = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, sz);
        lv_obj_set_width(sl, 56);
        lv_obj_set_style_text_align(sl, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align(sl, LV_ALIGN_RIGHT_MID, -62, 0);
        char of[12];
        snprintf(of, sizeof(of), "0x%06lx", (unsigned long)p->address);
        lv_obj_t *ol = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, of);
        lv_obj_set_width(ol, 58);
        lv_obj_set_style_text_align(ol, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align(ol, LV_ALIGN_RIGHT_MID, 0, 0);
    }
}

static void fmt_size(char *out, size_t n, uint32_t b)
{
    if (b >= 1024u * 1024) snprintf(out, n, "%.1f MB", b / 1e6);
    else if (b >= 1024) snprintf(out, n, "%.1f KB", b / 1e3);
    else snprintf(out, n, "%u B", (unsigned)b);
}

static void open_dir(const char *path); /* fwd */

static void on_row(lv_event_t *e)
{
    const char *name = (const char *)lv_event_get_user_data(e);
    char next[600];
    if (strcmp(S.path, "/") == 0 || S.path[strlen(S.path) - 1] == '/')
        snprintf(next, sizeof(next), "%s%s", S.path, name);
    else
        snprintf(next, sizeof(next), "%s/%s", S.path, name);
    open_dir(next);
}

static void set_info(void)
{
    char buf[80] = "";
    if (S.root == 0) {
        size_t total = 0, used = 0;
        if (flashfs_info(&total, &used))
            snprintf(buf, sizeof(buf), "internal flash  \xe2\x80\xa2  %u / %u KB used",
                     (unsigned)(used / 1024), (unsigned)(total / 1024));
        else
            snprintf(buf, sizeof(buf), "internal flash not mounted");
    } else {
        sd_status_t sd;
        sdcard_status(&sd);
        if (sd.mounted)
            snprintf(buf, sizeof(buf), "SD %s  \xe2\x80\xa2  %.1f / %.1f GB free",
                     sd.fs, sd.free / 1e9, sd.total / 1e9);
        else
            snprintf(buf, sizeof(buf), "no SD card mounted");
    }
    lv_label_set_text(S.info_lbl, buf);
}

static void open_dir(const char *path)
{
    strlcpy(S.path, path, sizeof(S.path));
    /* show the path relative to the mount root ("/" at the root) */
    const char *mnt = root_mount(S.root);
    const char *rel = S.path + strlen(mnt);
    lv_label_set_text_fmt(S.path_lbl, "%s", rel[0] ? rel : "/");
    if (S.up_btn) {
        if (rel[0]) lv_obj_remove_state(S.up_btn, LV_STATE_DISABLED);
        else lv_obj_add_state(S.up_btn, LV_STATE_DISABLED);
    }
    set_info();

    lv_obj_clean(S.list);
    bool show_parts = S.root == 0 && rel[0] == 0; /* the layout belongs to the flash root */

    static EXT_RAM_BSS_ATTR entry_t items[FILES_MAX];
    int n = 0;
    DIR *d = opendir(S.path);
    if (!d) {
        lv_obj_t *l = ui_label(S.list, &lv_font_montserrat_12, UI_COL_TEXT_DIM,
                               S.root == 0 ? "no files here yet" : "cannot open - is a card inserted?");
        lv_obj_set_width(l, LV_PCT(100));
        if (show_parts) add_partitions(S.list);
        return;
    }
    struct dirent *de;
    char full[600];
    while ((de = readdir(d)) != nullptr && n < FILES_MAX) {
        if (de->d_name[0] == '.' && (de->d_name[1] == 0 || (de->d_name[1] == '.' && de->d_name[2] == 0))) continue;
        entry_t *it = &items[n];
        strlcpy(it->name, de->d_name, sizeof(it->name));
        snprintf(full, sizeof(full), "%s/%s", S.path, de->d_name);
        struct stat st;
        it->dir = (de->d_type == DT_DIR);
        it->size = 0;
        if (stat(full, &st) == 0) {
            it->dir = S_ISDIR(st.st_mode);
            it->size = (uint32_t)st.st_size;
        }
        n++;
    }
    closedir(d);

    std::sort(items, items + n, [](const entry_t &a, const entry_t &b) {
        if (a.dir != b.dir) return a.dir > b.dir;      /* directories first */
        return strcasecmp(a.name, b.name) < 0;
    });

    if (n == 0) {
        lv_obj_t *l = ui_label(S.list, &lv_font_montserrat_12, UI_COL_TEXT_DIM,
                               S.root == 0 ? "no files yet" : "empty folder");
        lv_obj_set_width(l, LV_PCT(100));
        if (show_parts) add_partitions(S.list);
        return;
    }

    for (int i = 0; i < n; i++) {
        entry_t *it = &items[i];
        lv_obj_t *row = lv_button_create(S.list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 26);
        lv_obj_set_style_bg_color(row, UI_COL_CARD, 0);
        lv_obj_set_style_bg_color(row, UI_COL_CARD_HI, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, UI_RADIUS, 0);
        lv_obj_set_style_pad_hor(row, 6, 0);

        lv_obj_t *ic = ui_label(row, &lv_font_montserrat_12, it->dir ? UI_COL_ACCENT : UI_COL_TEXT_DIM,
                                it->dir ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_FILE);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_t *nm = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT, it->name);
        lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
        lv_obj_set_width(nm, 190);
        lv_obj_align(nm, LV_ALIGN_LEFT_MID, 20, 0);

        if (it->dir) {
            static EXT_RAM_BSS_ATTR char names[FILES_MAX][64];
            strlcpy(names[i], it->name, sizeof(names[i]));
            lv_obj_add_event_cb(row, on_row, LV_EVENT_CLICKED, names[i]);
            lv_obj_t *ar = ui_label(row, &lv_font_montserrat_12, UI_COL_TEXT_DIM, LV_SYMBOL_RIGHT);
            lv_obj_align(ar, LV_ALIGN_RIGHT_MID, 0, 0);
        } else {
            char sz[16];
            fmt_size(sz, sizeof(sz), it->size);
            lv_obj_t *s = ui_label(row, &lv_font_montserrat_10, UI_COL_TEXT_DIM, sz);
            lv_obj_align(s, LV_ALIGN_RIGHT_MID, 0, 0);
        }
    }
    if (show_parts) add_partitions(S.list);
}

static void on_up(lv_event_t *)
{
    const char *mnt = root_mount(S.root);
    if (strcmp(S.path, mnt) == 0) return;
    char up[256];
    strlcpy(up, S.path, sizeof(up));
    char *slash = strrchr(up, '/');
    if (slash && slash != up) *slash = 0;
    if (strlen(up) < strlen(mnt)) strlcpy(up, mnt, sizeof(up));
    open_dir(up);
}

static void select_root(int r)
{
    S.root = r;
    lv_obj_set_style_bg_color(S.seg_flash, r == 0 ? UI_COL_ACCENT : ui_col_neutral(1), 0);
    lv_obj_set_style_bg_color(S.seg_sd, r == 1 ? UI_COL_ACCENT : ui_col_neutral(1), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(S.seg_flash, 0), r == 0 ? UI_COL_ON_FILL : UI_COL_TEXT, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(S.seg_sd, 0), r == 1 ? UI_COL_ON_FILL : UI_COL_TEXT, 0);
    open_dir(root_mount(r));
}

static void on_flash(lv_event_t *) { select_root(0); }
static void on_sd(lv_event_t *)
{
    sd_status_t sd;
    sdcard_status(&sd);
    if (!sd.mounted && sd.state != SD_ST_READY) sdcard_probe_async();
    select_root(1);
}

lv_obj_t *ui_files_create(void)
{
    memset(&S, 0, sizeof(S));
    lv_obj_t *content = ui_screen_create("Files", true);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 5, 0);

    /* root selector: Flash | SD */
    lv_obj_t *seg = lv_obj_create(content);
    lv_obj_remove_style_all(seg);
    lv_obj_set_size(seg, LV_PCT(100), 24);
    lv_obj_set_flex_flow(seg, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(seg, 4, 0);
    S.seg_flash = lv_button_create(seg);
    lv_obj_remove_style_all(S.seg_flash);
    lv_obj_set_flex_grow(S.seg_flash, 1);
    lv_obj_set_height(S.seg_flash, 24);
    lv_obj_set_style_radius(S.seg_flash, UI_RADIUS, 0);
    lv_obj_set_style_bg_color(S.seg_flash, ui_col_neutral(2), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(S.seg_flash, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(S.seg_flash, on_flash, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *fl = ui_label(S.seg_flash, &lv_font_montserrat_12, UI_COL_TEXT, "Internal flash");
    lv_obj_center(fl);
    S.seg_sd = lv_button_create(seg);
    lv_obj_remove_style_all(S.seg_sd);
    lv_obj_set_flex_grow(S.seg_sd, 1);
    lv_obj_set_height(S.seg_sd, 24);
    lv_obj_set_style_radius(S.seg_sd, UI_RADIUS, 0);
    lv_obj_set_style_bg_color(S.seg_sd, ui_col_neutral(2), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(S.seg_sd, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(S.seg_sd, on_sd, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *sl = ui_label(S.seg_sd, &lv_font_montserrat_12, UI_COL_TEXT, "SD card");
    lv_obj_center(sl);

    /* path + up */
    lv_obj_t *prow = lv_obj_create(content);
    lv_obj_remove_style_all(prow);
    lv_obj_set_size(prow, LV_PCT(100), 24);
    lv_obj_set_flex_flow(prow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(prow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(prow, 6, 0);
    S.up_btn = ui_button_outline(prow, LV_SYMBOL_UP);
    lv_obj_set_size(S.up_btn, 38, 24);
    lv_obj_add_event_cb(S.up_btn, on_up, LV_EVENT_CLICKED, nullptr);
    S.path_lbl = ui_label(prow, &lv_font_montserrat_12, UI_COL_ACCENT, "/");
    lv_label_set_long_mode(S.path_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(S.path_lbl, 1);

    S.info_lbl = ui_label(content, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.info_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(S.info_lbl, LV_PCT(100));

    S.list = lv_obj_create(content);
    lv_obj_remove_style_all(S.list);
    lv_obj_set_width(S.list, LV_PCT(100));
    lv_obj_set_flex_grow(S.list, 1);
    lv_obj_set_flex_flow(S.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(S.list, 2, 0);
    lv_obj_set_scroll_dir(S.list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(S.list, LV_SCROLLBAR_MODE_ACTIVE);

    select_root(0);
    return lv_obj_get_screen(content);
}
