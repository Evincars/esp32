#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "procs.h"
#include "sysmon.h"
#include "ui.h"

/* `ps` / `top` for the board's FreeRTOS tasks. The table comes from procs (sampled
   once per second by sysmon). CPU% is percent of ONE core: IDLE0 / IDLE1 are what
   each core runs when nothing else is ready, so their share is that core's idle
   time; they are pinned to the bottom of the list and the per-core load is shown
   in the header instead. Tap a column title to sort, tap a row for details. */

#define ROW_H 18
#define TOP_H 36
#define COLHDR_H 14

enum { COL_PID, COL_NAME, COL_CPU, COL_CORE, COL_PRI, COL_STACK, COL_ST, COL_N };

typedef struct {
    int x, w;
    lv_text_align_t align;
    const char *title;
} col_t;

static const col_t COLS[COL_N] = {
    {0, 20, LV_TEXT_ALIGN_RIGHT, "PID"},    {26, 84, LV_TEXT_ALIGN_LEFT, "NAME"},
    {112, 40, LV_TEXT_ALIGN_RIGHT, "CPU%"}, {156, 14, LV_TEXT_ALIGN_CENTER, "C"},
    {172, 22, LV_TEXT_ALIGN_RIGHT, "PRI"},  {198, 44, LV_TEXT_ALIGN_RIGHT, "STACK"},
    {250, 46, LV_TEXT_ALIGN_LEFT, "STATE"},
};

static int s_sort = COL_CPU; /* survives screen rebuilds */

static struct {
    lv_obj_t *core_pct[2], *core_bar[2], *info;
    lv_obj_t *colhdr[COL_N];
    lv_obj_t *list;
    lv_obj_t *rows[PROC_MAX];
    uint32_t row_id[PROC_MAX];
    int nrows;
    /* detail sheet (null when closed) */
    lv_obj_t *det;
    uint32_t det_id;
    lv_obj_t *det_title, *det_cpu, *det_state, *det_chart, *det_note, *det_stop, *det_kill;
    lv_chart_series_t *det_ser;
    lv_obj_t *det_kv[9];
} S;

static proc_t *s_procs; /* PROC_MAX entries, PSRAM */

/* ---------------- colors ---------------- */

static lv_color_t load_color(int pct)
{
    return pct >= 80 ? UI_COL_BAD : pct >= 40 ? UI_COL_ACCENT : UI_COL_GOOD;
}

static lv_color_t cpu_color(const proc_t &p)
{
    if (p.idle) return UI_COL_TEXT_DIM;
    return p.cpu >= 500 ? UI_COL_BAD : p.cpu >= 100 ? UI_COL_ACCENT : p.cpu >= 5 ? UI_COL_TEXT : UI_COL_TEXT_DIM;
}

static lv_color_t state_color(const proc_t &p)
{
    if (p.stopped || p.state == eDeleted || p.state == eSuspended) return UI_COL_BAD;
    if (p.state == eRunning) return UI_COL_GOOD;
    if (p.state == eReady) return UI_COL_ACCENT;
    return UI_COL_TEXT_DIM;
}

static lv_color_t core_color(int core)
{
    return core == 0 ? UI_COL_ACCENT : core == 1 ? UI_COL_GOOD : UI_COL_TEXT_DIM;
}

static lv_color_t stack_color(uint32_t free_b)
{
    return free_b < 512 ? UI_COL_BAD : free_b < 1024 ? UI_COL_ACCENT : UI_COL_TEXT_DIM;
}

/* ---------------- sorting ---------------- */

static bool row_less(const proc_t &a, const proc_t &b)
{
    if (a.idle != b.idle) return !a.idle; /* IDLE tasks always last */
    switch (s_sort) {
    case COL_PID: return a.id < b.id;
    case COL_NAME: return strcasecmp(a.name, b.name) < 0;
    case COL_CORE: return a.core != b.core ? a.core > b.core : a.cpu > b.cpu;
    case COL_PRI: return a.prio != b.prio ? a.prio > b.prio : a.cpu > b.cpu;
    case COL_STACK: return a.stack_free < b.stack_free; /* tightest first */
    case COL_ST: return a.state != b.state ? a.state < b.state : a.cpu > b.cpu;
    default: return a.cpu != b.cpu ? a.cpu > b.cpu : a.runtime_us > b.runtime_us;
    }
}

static void refresh_colhdr(void)
{
    for (int c = 0; c < COL_N; c++) {
        bool on = c == s_sort;
        lv_obj_set_style_text_color(S.colhdr[c], on ? UI_COL_ACCENT : UI_COL_TEXT_DIM, 0);
        if (on) lv_label_set_text_fmt(S.colhdr[c], "%s" LV_SYMBOL_DOWN, COLS[c].title);
        else lv_label_set_text(S.colhdr[c], COLS[c].title);
    }
}

/* ---------------- detail sheet ---------------- */

static void fmt_runtime(char *buf, size_t len, uint64_t us)
{
    uint64_t ms = us / 1000;
    unsigned h = (unsigned)(ms / 3600000), m = (unsigned)(ms / 60000 % 60), s = (unsigned)(ms / 1000 % 60);
    snprintf(buf, len, "%u:%02u:%02u.%03u", h, m, s, (unsigned)(ms % 1000));
}

static void act(proc_op_t op)
{
    const char *err = procs_signal(S.det_id, op);
    if (err) {
        ui_toast(err, UI_COL_BAD);
        return;
    }
    ui_toast(op == PROC_OP_STOP ? "Task stopped" : op == PROC_OP_CONT ? "Task continued" : "Task killed",
             op == PROC_OP_KILL ? UI_COL_BAD : UI_COL_GOOD);
}

static void on_stop(lv_event_t *)
{
    proc_t p;
    if (!procs_find(S.det_id, &p)) return;
    act(p.stopped ? PROC_OP_CONT : PROC_OP_STOP);
}

static void on_kill_yes(void)
{
    act(PROC_OP_KILL);
}

static void on_kill(lv_event_t *)
{
    proc_t p;
    if (!procs_find(S.det_id, &p)) return;
    static char txt[200];
    snprintf(txt, sizeof(txt),
             "Delete task %lu \"%s\"?\n\nIts owner is not told: memory and locks it holds are not released, "
             "and the feature it runs stops until reboot.",
             (unsigned long)p.id, p.name);
    ui_confirm("Kill task", txt, "Kill", UI_COL_BAD, on_kill_yes);
}

static void on_det_delete(lv_event_t *)
{
    S.det = nullptr;
}

static lv_obj_t *det_button(lv_obj_t *parent, const char *text, lv_color_t color, lv_event_cb_t cb)
{
    lv_obj_t *b = ui_button(parent, text, color);
    lv_obj_set_height(b, 26);
    lv_obj_set_flex_grow(b, 1);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
    return b;
}

static void detail_update(void)
{
    if (!S.det) return;
    proc_t p;
    bool alive = procs_find(S.det_id, &p);
    if (!alive) {
        lv_label_set_text(S.det_cpu, "-");
        lv_label_set_text(S.det_state, "exited");
        lv_obj_set_style_text_color(S.det_state, UI_COL_BAD, 0);
        lv_obj_add_state(S.det_stop, LV_STATE_DISABLED);
        lv_obj_add_state(S.det_kill, LV_STATE_DISABLED);
        return;
    }
    lv_label_set_text_fmt(S.det_cpu, "%d.%d%%", p.cpu / 10, p.cpu % 10);
    lv_obj_set_style_text_color(S.det_cpu, cpu_color(p), 0);
    lv_label_set_text(S.det_state, procs_state_name(&p));
    lv_obj_set_style_text_color(S.det_state, state_color(p), 0);

    uint8_t h[PROC_HIST];
    int n = procs_history(p.id, h, PROC_HIST);
    int maxv = 10;
    for (int i = 0; i < n; i++) maxv = std::max<int>(maxv, h[i]);
    maxv = std::min(100, (maxv + 9) / 10 * 10);
    lv_chart_set_range(S.det_chart, LV_CHART_AXIS_PRIMARY_Y, 0, maxv);
    for (int i = 0; i < PROC_HIST; i++) {
        int k = i - (PROC_HIST - n);
        lv_chart_set_value_by_id(S.det_chart, S.det_ser, i, k >= 0 ? h[k] : LV_CHART_POINT_NONE);
    }
    lv_chart_refresh(S.det_chart);

    sysmon_t sm;
    sysmon_get(&sm);
    char buf[48];
    lv_label_set_text_fmt(S.det_kv[0], "%lu", (unsigned long)p.id);
    lv_label_set_text_fmt(S.det_kv[1], "%s (%c)", procs_state_name(&p), procs_state_letter(&p));
    lv_label_set_text(S.det_kv[2], p.core < 0 ? "either (not pinned)" : p.core == 0 ? "0 (pinned)" : "1 (pinned)");
    lv_obj_set_style_text_color(S.det_kv[2], core_color(p.core), 0);
    if (p.prio != p.base_prio)
        lv_label_set_text_fmt(S.det_kv[3], "%u (base %u, inherited)", p.prio, p.base_prio);
    else
        lv_label_set_text_fmt(S.det_kv[3], "%u", p.prio);
    if (p.stack_size)
        lv_label_set_text_fmt(S.det_kv[4], "%lu / %lu B used - %s", (unsigned long)(p.stack_size - p.stack_free),
                              (unsigned long)p.stack_size, p.stack_psram ? "PSRAM" : "internal");
    else
        lv_label_set_text_fmt(S.det_kv[4], "%lu B free (min) - %s", (unsigned long)p.stack_free,
                              p.stack_psram ? "PSRAM" : "internal");
    lv_obj_set_style_text_color(S.det_kv[4], p.stack_free < 1024 ? stack_color(p.stack_free) : UI_COL_TEXT, 0);
    fmt_runtime(buf, sizeof(buf), p.runtime_us);
    lv_label_set_text(S.det_kv[5], buf);
    uint64_t up_us = (uint64_t)std::max<uint32_t>(1, sm.uptime_s) * 1000000ULL;
    unsigned share = (unsigned)std::min<uint64_t>(1000, p.runtime_us * 1000 / up_us);
    lv_label_set_text_fmt(S.det_kv[6], "%u.%u%% of one core", share / 10, share % 10);
    lv_label_set_text_fmt(S.det_kv[7], "0x%08lx", (unsigned long)p.handle);
    lv_label_set_text_fmt(S.det_kv[8], "0x%08lx", (unsigned long)p.stack_base);

    lv_label_set_text(lv_obj_get_child(S.det_stop, 0), p.stopped ? LV_SYMBOL_PLAY "  Continue" : LV_SYMBOL_PAUSE "  Stop");
    lv_obj_set_style_bg_color(S.det_stop, p.stopped ? UI_COL_GOOD : UI_COL_ACCENT, 0);
    bool locked = p.system || p.state == eDeleted;
    if (locked) {
        lv_obj_add_state(S.det_stop, LV_STATE_DISABLED);
        lv_obj_add_state(S.det_kill, LV_STATE_DISABLED);
    } else {
        lv_obj_remove_state(S.det_stop, LV_STATE_DISABLED);
        lv_obj_remove_state(S.det_kill, LV_STATE_DISABLED);
    }
}

static void open_detail(uint32_t id)
{
    proc_t p;
    if (!procs_find(id, &p)) return;
    S.det_id = id;
    char title[40];
    snprintf(title, sizeof(title), "%s  (PID %lu)", p.name, (unsigned long)p.id);
    S.det = ui_sheet(S.list, title, &S.det_title);
    lv_obj_add_event_cb(S.det, on_det_delete, LV_EVENT_DELETE, nullptr);

    /* headline: CPU now + state, then the CPU history */
    lv_obj_t *top = ui_card(S.det);
    lv_obj_set_size(top, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_t *cap = ui_caption(top, "CPU (OF ONE CORE)");
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
    S.det_cpu = ui_label(top, &lv_font_montserrat_20, UI_COL_TEXT, "-");
    lv_obj_align(S.det_cpu, LV_ALIGN_TOP_LEFT, 0, 14);
    lv_obj_t *scap = ui_caption(top, "STATE");
    lv_obj_align(scap, LV_ALIGN_TOP_RIGHT, 0, 0);
    S.det_state = ui_label(top, &lv_font_montserrat_16, UI_COL_TEXT, "-");
    lv_obj_align(S.det_state, LV_ALIGN_TOP_RIGHT, 0, 16);

    S.det_chart = lv_chart_create(top);
    lv_obj_set_size(S.det_chart, LV_PCT(100), 54);
    lv_obj_align(S.det_chart, LV_ALIGN_TOP_LEFT, 0, 42);
    lv_chart_set_type(S.det_chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(S.det_chart, PROC_HIST);
    lv_chart_set_div_line_count(S.det_chart, 3, 0);
    lv_obj_set_style_bg_opa(S.det_chart, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(S.det_chart, 0, 0);
    lv_obj_set_style_pad_all(S.det_chart, 2, 0);
    lv_obj_set_style_line_color(S.det_chart, UI_COL_BORDER, LV_PART_MAIN);
    lv_obj_set_style_width(S.det_chart, 0, LV_PART_INDICATOR);
    lv_obj_set_style_height(S.det_chart, 0, LV_PART_INDICATOR);
    lv_obj_set_style_line_width(S.det_chart, 2, LV_PART_ITEMS);
    S.det_ser = lv_chart_add_series(S.det_chart, UI_COL_ACCENT, LV_CHART_AXIS_PRIMARY_Y);
    lv_obj_t *hint = ui_label(top, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "last 30 s");
    lv_obj_align(hint, LV_ALIGN_TOP_RIGHT, 0, 98);
    lv_obj_set_height(top, 122);

    if (p.idle) {
        lv_obj_t *note = ui_label(S.det, &lv_font_montserrat_12, UI_COL_TEXT_DIM, "");
        lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(note, LV_PCT(100));
        lv_label_set_text_fmt(note,
                              "%s is what core %d runs when no other task is ready. Its CPU share is the core's "
                              "idle time: 98%% here means the core was busy only 2%% of the last second.",
                              p.name, p.core < 0 ? 0 : p.core);
    }

    lv_obj_t *kv = ui_card(S.det);
    lv_obj_set_size(kv, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(kv, LV_FLEX_FLOW_COLUMN);
    static const char *KEYS[9] = {"PID",        "State",     "Core",   "Priority", "Stack",
                                  "CPU time",   "Avg since boot", "Handle", "Stack base"};
    for (int i = 0; i < 9; i++) S.det_kv[i] = ui_kv_row(kv, KEYS[i]);

    lv_obj_t *btns = lv_obj_create(S.det);
    lv_obj_remove_style_all(btns);
    lv_obj_set_size(btns, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 6, 0);
    S.det_stop = det_button(btns, LV_SYMBOL_PAUSE "  Stop", UI_COL_ACCENT, on_stop);
    S.det_kill = det_button(btns, LV_SYMBOL_CLOSE "  Kill", UI_COL_BAD, on_kill);

    S.det_note = ui_label(S.det, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_label_set_long_mode(S.det_note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(S.det_note, LV_PCT(100));
    lv_label_set_text(S.det_note, p.system ? LV_SYMBOL_WARNING "  System task: protected, cannot be stopped or killed."
                                           : "Stop = suspend (like kill -STOP), Continue resumes it. Kill deletes "
                                             "the task (kill -9); there is no undo short of a reboot.");
    detail_update();
}

/* ---------------- table ---------------- */

static void on_row_clicked(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    open_detail(S.row_id[i]);
}

static void poll(lv_timer_t *);

static void on_sort(lv_event_t *e)
{
    s_sort = (int)(intptr_t)lv_event_get_user_data(e);
    refresh_colhdr();
    poll(nullptr);
}

static lv_obj_t *col_label(lv_obj_t *row, int c, const lv_font_t *font, int y)
{
    lv_obj_t *l = ui_label(row, font, UI_COL_TEXT, "");
    lv_obj_set_pos(l, COLS[c].x, y);
    lv_obj_set_width(l, COLS[c].w);
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(l, COLS[c].align, 0);
    return l;
}

static lv_obj_t *make_row(int i)
{
    lv_obj_t *row = lv_button_create(S.list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), ROW_H);
    lv_obj_set_style_pad_hor(row, 2, 0);
    lv_obj_set_style_bg_color(row, UI_COL_CARD_HI, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(row, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_add_event_cb(row, on_row_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    for (int c = 0; c < COL_N; c++) {
        bool big = c == COL_NAME || c == COL_CPU;
        col_label(row, c, big ? &lv_font_montserrat_12 : &lv_font_montserrat_10, big ? 2 : 4);
    }
    return row;
}

static void fill_row(int i, const proc_t &p)
{
    lv_obj_t *row = S.rows[i];
    S.row_id[i] = p.id;
    lv_obj_t *l[COL_N];
    for (int c = 0; c < COL_N; c++) l[c] = lv_obj_get_child(row, c);
    lv_color_t base = p.idle ? UI_COL_TEXT_DIM : UI_COL_TEXT;

    lv_label_set_text_fmt(l[COL_PID], "%lu", (unsigned long)p.id);
    lv_obj_set_style_text_color(l[COL_PID], UI_COL_TEXT_DIM, 0);
    lv_label_set_text(l[COL_NAME], p.name);
    lv_obj_set_style_text_color(l[COL_NAME], p.stopped ? UI_COL_BAD : base, 0);
    lv_label_set_text_fmt(l[COL_CPU], "%d.%d", p.cpu / 10, p.cpu % 10);
    lv_obj_set_style_text_color(l[COL_CPU], cpu_color(p), 0);
    lv_label_set_text(l[COL_CORE], p.core < 0 ? "*" : p.core == 0 ? "0" : "1");
    lv_obj_set_style_text_color(l[COL_CORE], core_color(p.core), 0);
    lv_label_set_text_fmt(l[COL_PRI], "%u", p.prio);
    lv_obj_set_style_text_color(l[COL_PRI], UI_COL_TEXT_DIM, 0);
    lv_label_set_text_fmt(l[COL_STACK], "%lu", (unsigned long)p.stack_free);
    lv_obj_set_style_text_color(l[COL_STACK], stack_color(p.stack_free), 0);
    lv_label_set_text(l[COL_ST], procs_state_name(&p));
    lv_obj_set_style_text_color(l[COL_ST], state_color(p), 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
}

static void poll(lv_timer_t *)
{
    if (!s_procs) return;
    int n = procs_list(s_procs, PROC_MAX, nullptr);
    std::sort(s_procs, s_procs + n, row_less);
    for (int i = 0; i < n; i++) {
        if (i >= S.nrows) S.rows[S.nrows++] = make_row(i);
        fill_row(i, s_procs[i]);
    }
    for (int i = n; i < S.nrows; i++) lv_obj_add_flag(S.rows[i], LV_OBJ_FLAG_HIDDEN);

    sysmon_t sm;
    sysmon_get(&sm);
    for (int c = 0; c < 2; c++) {
        int pct = (int)(sm.cpu[c] + 0.5f);
        lv_label_set_text_fmt(S.core_pct[c], "%d%%", pct);
        lv_obj_set_style_text_color(S.core_pct[c], load_color(pct), 0);
        lv_bar_set_value(S.core_bar[c], pct, LV_ANIM_ON);
        lv_obj_set_style_bg_color(S.core_bar[c], load_color(pct), LV_PART_INDICATOR);
    }
    int stopped = 0;
    for (int i = 0; i < n; i++) stopped += s_procs[i].stopped;
    if (stopped) lv_label_set_text_fmt(S.info, "%d tasks\n%d stopped", n, stopped);
    else lv_label_set_text_fmt(S.info, "%d tasks\n%lu MHz", n, (unsigned long)sm.cpu_freq_mhz);

    detail_update();
}

static lv_obj_t *core_card(lv_obj_t *parent, int core)
{
    lv_obj_t *c = ui_card(parent);
    lv_obj_set_height(c, TOP_H);
    lv_obj_set_flex_grow(c, 1);
    lv_obj_set_style_pad_all(c, 4, 0);
    lv_obj_set_style_border_color(c, core_color(core), 0);
    lv_obj_t *cap = ui_label(c, &lv_font_montserrat_10, core_color(core), core == 0 ? "CORE 0" : "CORE 1");
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
    S.core_pct[core] = ui_label(c, &lv_font_montserrat_16, UI_COL_TEXT, "-");
    lv_obj_align(S.core_pct[core], LV_ALIGN_TOP_RIGHT, 0, -2);
    S.core_bar[core] = ui_bar(c, LV_PCT(100), 4);
    lv_bar_set_range(S.core_bar[core], 0, 100);
    lv_obj_align(S.core_bar[core], LV_ALIGN_BOTTOM_LEFT, 0, 0);
    return c;
}

lv_obj_t *ui_tasks_create(void)
{
    memset(&S, 0, sizeof(S));
    if (!s_procs) s_procs = (proc_t *)heap_caps_calloc_prefer(PROC_MAX, sizeof(proc_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    lv_obj_t *content = ui_screen_create("Tasks", true);
    lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 3, 0);

    /* per-core load (the meaningful "busy" number) + task count */
    lv_obj_t *top = lv_obj_create(content);
    lv_obj_remove_style_all(top);
    lv_obj_set_size(top, LV_PCT(100), TOP_H);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(top, 4, 0);
    core_card(top, 0);
    core_card(top, 1);
    lv_obj_t *ic = ui_card(top);
    lv_obj_set_size(ic, 74, TOP_H);
    lv_obj_set_style_pad_all(ic, 4, 0);
    S.info = ui_label(ic, &lv_font_montserrat_10, UI_COL_TEXT_DIM, "");
    lv_obj_center(S.info);
    lv_obj_set_style_text_align(S.info, LV_TEXT_ALIGN_CENTER, 0);

    /* column titles: tap to sort */
    lv_obj_t *hdr = lv_obj_create(content);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_PCT(100), COLHDR_H);
    lv_obj_set_style_pad_hor(hdr, 2, 0);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    for (int c = 0; c < COL_N; c++) {
        lv_obj_t *l = col_label(hdr, c, &lv_font_montserrat_10, 0);
        lv_obj_add_flag(l, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(l, 4);
        lv_obj_add_event_cb(l, on_sort, LV_EVENT_CLICKED, (void *)(intptr_t)c);
        S.colhdr[c] = l;
    }
    refresh_colhdr();

    S.list = lv_obj_create(content);
    lv_obj_remove_style_all(S.list);
    lv_obj_set_width(S.list, LV_PCT(100));
    lv_obj_set_flex_grow(S.list, 1);
    lv_obj_set_flex_flow(S.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(S.list, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_border_color(S.list, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(S.list, 1, 0);
    lv_obj_set_style_border_side(S.list, LV_BORDER_SIDE_TOP, 0);

    lv_timer_t *t = ui_screen_timer(content, poll, 1000, nullptr);
    poll(t);
    return lv_obj_get_screen(content);
}
