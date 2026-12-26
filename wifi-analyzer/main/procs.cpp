#include "procs.h"

#include <algorithm>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "procs";

/* Per-task bookkeeping that survives between samples, keyed by task number. */
typedef struct {
    uint32_t id; /* 0 = free */
    uint64_t prev_rt;
    uint8_t hist[PROC_HIST];
    uint8_t hlen, head;
    bool seen;
    bool sized;         /* stack_size has been measured (once per task) */
    uint32_t stack_size; /* cached total stack bytes, 0 if unknown */
} slot_t;

/* A task's total stack size is not exposed by FreeRTOS on a down-growing stack,
   but a dynamically created task's pxStackBase is the exact heap allocation, so we
   can read the block size. A static-stack task (IDLE, timers, main...) is not in any
   heap; heap_caps_check_integrity_addr returns false for it without asserting, which
   gates the query. The integrity walk is not cheap, so this is done once per task and
   cached. */
static uint32_t probe_stack_size(const void *base)
{
    if (!base) return 0;
    if (!heap_caps_check_integrity_addr((intptr_t)base, false)) return 0;
    return (uint32_t)heap_caps_get_allocated_size((void *)base);
}

typedef struct {
    TaskStatus_t ts[PROC_MAX];
    slot_t slots[PROC_MAX];
    proc_t snap[PROC_MAX];
    int nsnap;
    uint64_t prev_total;
    uint32_t interval_us;
    uint32_t stopped[8]; /* task numbers suspended from here */
    int nstopped;
} state_t;

static state_t *P; /* in PSRAM */
static SemaphoreHandle_t s_lock;

/* Tasks the system cannot live without (or that run the UIs doing the stopping).
   Prefix match. */
static const char *const SYSTEM_TASKS[] = {
    "IDLE", "ipc", "esp_timer", "Tmr Svc", "wifi", "tiT", "sys_evt", "sysmon", "lvgl", "httpd",
    "main", "btController", "BTC_TASK", "BTU_TASK", "hciT", "nimble", "ping",
};

static bool is_system(const char *name)
{
    for (const char *p : SYSTEM_TASKS)
        if (strncmp(name, p, strlen(p)) == 0) return true;
    return false;
}

static bool is_stopped(uint32_t id)
{
    for (int i = 0; i < P->nstopped; i++)
        if (P->stopped[i] == id) return true;
    return false;
}

static void unmark_stopped(uint32_t id)
{
    for (int i = 0; i < P->nstopped; i++) {
        if (P->stopped[i] != id) continue;
        P->stopped[i] = P->stopped[--P->nstopped];
        return;
    }
}

static slot_t *slot_for(uint32_t id, bool create)
{
    slot_t *free_slot = nullptr;
    for (slot_t &s : P->slots) {
        if (s.id == id) return &s;
        if (!s.id && !free_slot) free_slot = &s;
    }
    if (!create || !free_slot) return nullptr;
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->id = id;
    return free_slot;
}

void procs_init(void)
{
    if (P) return;
    P = (state_t *)heap_caps_calloc_prefer(1, sizeof(state_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    s_lock = xSemaphoreCreateMutex();
    if (!P || !s_lock) ESP_LOGE(TAG, "no memory for the process table");
}

void procs_sample(void)
{
    if (!P || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t n = uxTaskGetSystemState(P->ts, PROC_MAX, &total);
    uint64_t dt = total - P->prev_total;
    if (dt == 0) dt = 1;

    for (slot_t &s : P->slots) s.seen = false;
    int k = 0;
    int size_budget = 3; /* measure at most a few new tasks' stacks per tick */
    for (UBaseType_t i = 0; i < n && k < PROC_MAX; i++) {
        const TaskStatus_t &t = P->ts[i];
        /* a task created during the interval has no previous counter: prev_rt = 0
           is right, all of its run time falls inside this interval */
        slot_t *s = slot_for(t.xTaskNumber, true);
        if (s && !s->sized && size_budget > 0) {
            s->stack_size = probe_stack_size(t.pxStackBase);
            s->sized = true;
            size_budget--;
        }
        uint64_t prev = s ? s->prev_rt : 0;
        uint64_t d = t.ulRunTimeCounter >= prev ? t.ulRunTimeCounter - prev : 0;
        uint32_t pm = (uint32_t)std::min<uint64_t>(1000, d * 1000 / dt);
        if (s) {
            s->prev_rt = t.ulRunTimeCounter;
            s->seen = true;
            s->hist[s->head] = (uint8_t)((pm + 5) / 10);
            s->head = (s->head + 1) % PROC_HIST;
            if (s->hlen < PROC_HIST) s->hlen++;
        }

        proc_t &p = P->snap[k++];
        memset(&p, 0, sizeof(p));
        p.id = t.xTaskNumber;
        strlcpy(p.name, t.pcTaskName, sizeof(p.name));
        p.cpu = (uint16_t)pm;
        p.state = (uint8_t)t.eCurrentState;
        p.prio = (uint8_t)t.uxCurrentPriority;
        p.base_prio = (uint8_t)t.uxBasePriority;
        BaseType_t aff = xTaskGetCoreID(t.xHandle);
        p.core = (aff == 0 || aff == 1) ? (int8_t)aff : -1;
        p.idle = strncmp(p.name, "IDLE", 4) == 0;
        p.system = is_system(p.name);
        p.stopped = is_stopped(p.id);
        p.stack_free = (uint32_t)t.usStackHighWaterMark; /* ESP-IDF stacks are counted in bytes */
        p.stack_size = s ? s->stack_size : 0;
        p.stack_psram = t.pxStackBase && esp_ptr_external_ram(t.pxStackBase);
        p.runtime_us = t.ulRunTimeCounter;
        p.handle = (uintptr_t)t.xHandle;
        p.stack_base = (uintptr_t)t.pxStackBase;
    }
    /* forget tasks that are gone (their task numbers are never reused) */
    for (slot_t &s : P->slots) {
        if (s.id && !s.seen) {
            unmark_stopped(s.id);
            s.id = 0;
        }
    }
    P->nsnap = k;
    P->prev_total = total;
    P->interval_us = (uint32_t)std::min<uint64_t>(dt, UINT32_MAX);
    xSemaphoreGive(s_lock);
}

int procs_list(proc_t *out, int max, uint32_t *interval_us)
{
    if (!P || !s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = std::min(max, P->nsnap);
    memcpy(out, P->snap, n * sizeof(proc_t));
    if (interval_us) *interval_us = P->interval_us;
    xSemaphoreGive(s_lock);
    return n;
}

bool procs_find(uint32_t id, proc_t *out)
{
    if (!P || !s_lock) return false;
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < P->nsnap; i++) {
        if (P->snap[i].id != id) continue;
        *out = P->snap[i];
        ok = true;
        break;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

int procs_history(uint32_t id, uint8_t *pct, int max)
{
    if (!P || !s_lock) return 0;
    int n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    slot_t *s = slot_for(id, false);
    if (s) {
        n = std::min<int>(max, s->hlen);
        int start = (s->head - n + PROC_HIST) % PROC_HIST;
        for (int i = 0; i < n; i++) pct[i] = s->hist[(start + i) % PROC_HIST];
    }
    xSemaphoreGive(s_lock);
    return n;
}

const char *procs_state_name(const proc_t *p)
{
    if (p->stopped) return "stop";
    switch ((eTaskState)p->state) {
    case eRunning: return "run";
    case eReady: return "ready";
    case eBlocked: return "sleep";
    case eSuspended: return "susp";
    case eDeleted: return "exit";
    default: return "?";
    }
}

char procs_state_letter(const proc_t *p)
{
    if (p->stopped) return 'T';
    switch ((eTaskState)p->state) {
    case eRunning:
    case eReady: return 'R';
    case eBlocked: return 'S';
    case eSuspended: return 'T';
    case eDeleted: return 'Z';
    default: return '?';
    }
}

const char *procs_signal(uint32_t id, proc_op_t op)
{
    if (!P || !s_lock) return "process table not ready";
    const char *err = nullptr;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* look the task up fresh: a handle from an old snapshot may belong to a task
       that has exited since, and acting on it would corrupt the kernel lists */
    configRUN_TIME_COUNTER_TYPE total;
    UBaseType_t n = uxTaskGetSystemState(P->ts, PROC_MAX, &total);
    const TaskStatus_t *t = nullptr;
    for (UBaseType_t i = 0; i < n; i++) {
        if (P->ts[i].xTaskNumber == id) {
            t = &P->ts[i];
            break;
        }
    }
    if (!t) {
        err = "no such task";
    } else if (is_system(t->pcTaskName) || t->xHandle == xTaskGetCurrentTaskHandle()) {
        err = "protected system task";
    } else if (t->eCurrentState == eDeleted) {
        err = "task is already exiting";
    } else if (op == PROC_OP_STOP) {
        if (is_stopped(id)) {
            err = "already stopped";
        } else if (P->nstopped >= (int)(sizeof(P->stopped) / sizeof(P->stopped[0]))) {
            err = "too many stopped tasks";
        } else {
            vTaskSuspend(t->xHandle);
            P->stopped[P->nstopped++] = id;
        }
    } else if (op == PROC_OP_CONT) {
        /* only resume what was stopped here: resuming a task that is waiting
           indefinitely on a queue or notification would wake it spuriously */
        if (!is_stopped(id)) {
            err = "not stopped from here";
        } else {
            vTaskResume(t->xHandle);
            unmark_stopped(id);
        }
    } else {
        unmark_stopped(id);
        ESP_LOGW(TAG, "killing task %lu (%s)", (unsigned long)id, t->pcTaskName);
        vTaskDelete(t->xHandle);
    }
    if (!err) {
        /* reflect the change right away instead of on the next sample */
        for (int i = 0; i < P->nsnap; i++) {
            if (P->snap[i].id != id) continue;
            P->snap[i].stopped = op == PROC_OP_STOP;
            if (op == PROC_OP_KILL) P->snap[i].state = eDeleted;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}
