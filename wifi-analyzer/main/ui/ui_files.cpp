#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

#include "esp_flash.h"
#include "esp_partition.h"
#include "flashfs.h"
#include "sdcard.h"
#include "ui.h"
#include "esp_attr.h"

/* Device file browser for internal flash (/flash) and the SD card (/sdcard).
   Directories first, then files with their size. Tapping a directory descends;
   the Up button climbs back. Read-only: it shows what is where, nothing else. */

#define FILES_MAX 128

typedef struct {
    char name[64];
    bool dir;
    uint32_t size;
} entry_t;

static struct {
    lv_obj_t *seg_flash, *seg_sd, *path_lbl, *info_lbl, *list, *up_btn, *part_btn;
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
    if (b >= 1024u * 1024) snprintf(out, n, "%uM", (unsigned)(b / (1024u * 1024)));
    else snprintf(out, n, "%uK", (unsigned)(b / 1024));
}

/* Show the internal-flash partition map - the same layout the flasher prints. */
static void show_partitions(lv_event_t *)
{
    char buf[900];
    int off = 0;
    uint32_t chip = 0;
    if (esp_flash_get_size(nullptr, &chip) == ESP_OK)
        off += snprintf(buf + off, sizeof(buf) - off, "Flash chip: %u MB\n\n",
                        (unsigned)(chip / (1024u * 1024)));
    off += snprintf(buf + off, sizeof(buf) - off, "name       type/sub      size   offset\n");

    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    while (it && off < (int)sizeof(buf) - 1) {
        const esp_partition_t *p = esp_partition_get(it);
        char sz[8];
        fmt_part_size(sz, sizeof(sz), p->size);
        off += snprintf(buf + off, sizeof(buf) - off, "%-10s %s/%-7s %5s  0x%06lx\n",
                        p->label, p->type == ESP_PARTITION_TYPE_APP ? "app" : "data",
                        subtype_name(p), sz, (unsigned long)p->address);
        it = esp_partition_next(it);
    }
    if (it) esp_partition_iterator_release(it);
    ui_info("Flash partition table", buf);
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
            snprintf(buf, sizeof(buf), "internal flash  ·  %u / %u KB used",
                     (unsigned)(used / 1024), (unsigned)(total / 1024));
        else
            snprintf(buf, sizeof(buf), "internal flash not mounted");
    } else {
        sd_status_t sd;
        sdcard_status(&sd);
        if (sd.mounted)
            snprintf(buf, sizeof(buf), "SD %s  ·  %.1f / %.1f GB free",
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

    static EXT_RAM_BSS_ATTR entry_t items[FILES_MAX];
    int n = 0;
    DIR *d = opendir(S.path);
    if (!d) {
        lv_obj_t *l = ui_label(S.list, &lv_font_montserrat_12, UI_COL_TEXT_DIM,
                               S.root == 0 ? "no files here yet - tap \"Parts\" to see the flash layout"
                                           : "cannot open - is a card inserted?");
        lv_obj_set_width(l, LV_PCT(100));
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
                               S.root == 0 ? "empty - tap \"Parts\" to see the flash layout" : "empty folder");
        lv_obj_set_width(l, LV_PCT(100));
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
    lv_obj_set_style_bg_color(S.seg_flash, r == 0 ? UI_COL_ACCENT : UI_COL_CARD, 0);
    lv_obj_set_style_bg_color(S.seg_sd, r == 1 ? UI_COL_ACCENT : UI_COL_CARD, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(S.seg_flash, 0), r == 0 ? UI_COL_ON_FILL : UI_COL_TEXT, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(S.seg_sd, 0), r == 1 ? UI_COL_ON_FILL : UI_COL_TEXT, 0);
    /* the partition map is an internal-flash concept, so only offer it there */
    if (S.part_btn) {
        if (r == 0) lv_obj_remove_flag(S.part_btn, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(S.part_btn, LV_OBJ_FLAG_HIDDEN);
    }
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
    lv_obj_set_size(seg, LV_PCT(100), 26);
    lv_obj_set_flex_flow(seg, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(seg, 4, 0);
    S.seg_flash = lv_button_create(seg);
    lv_obj_remove_style_all(S.seg_flash);
    lv_obj_set_flex_grow(S.seg_flash, 1);
    lv_obj_set_height(S.seg_flash, 26);
    lv_obj_set_style_radius(S.seg_flash, UI_RADIUS, 0);
    lv_obj_set_style_bg_opa(S.seg_flash, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(S.seg_flash, on_flash, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *fl = ui_label(S.seg_flash, &lv_font_montserrat_12, UI_COL_TEXT, "Internal flash");
    lv_obj_center(fl);
    S.seg_sd = lv_button_create(seg);
    lv_obj_remove_style_all(S.seg_sd);
    lv_obj_set_flex_grow(S.seg_sd, 1);
    lv_obj_set_height(S.seg_sd, 26);
    lv_obj_set_style_radius(S.seg_sd, UI_RADIUS, 0);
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
    /* internal flash only: show the partition map, like the flasher prints */
    S.part_btn = ui_button_outline(prow, LV_SYMBOL_LIST " Parts");
    lv_obj_set_size(S.part_btn, 84, 24);
    lv_obj_add_event_cb(S.part_btn, show_partitions, LV_EVENT_CLICKED, nullptr);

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
