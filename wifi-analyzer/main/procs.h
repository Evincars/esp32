#pragma once

#include <cstdint>

/* The board's process table (`ps` / `top` for FreeRTOS tasks).

   sysmon samples it once per second, so the device screen, the web dashboard and the
   SSH shell all show the same CPU shares instead of each computing its own deltas.

   CPU% is "percent of one core" (like top's default Irix mode): a task that keeps one
   core busy reads 100%, and the two cores together add up to ~200%. Each core runs an
   IDLE task whenever nothing else is ready, so IDLE0 = 98% simply means core 0 was
   98% idle (2% busy) during the last second. */

#define PROC_MAX 48
#define PROC_HIST 30 /* seconds of per-task CPU history */
#define PROC_NAME_LEN 16

typedef enum {
    PROC_OP_STOP, /* vTaskSuspend, like SIGSTOP */
    PROC_OP_CONT, /* vTaskResume, like SIGCONT (only tasks stopped from here) */
    PROC_OP_KILL, /* vTaskDelete, like SIGKILL */
} proc_op_t;

typedef struct {
    uint32_t id; /* FreeRTOS task number, used as the PID */
    char name[PROC_NAME_LEN];
    uint16_t cpu;   /* permille of one core over the last sample */
    uint8_t state;  /* eTaskState */
    uint8_t prio, base_prio;
    int8_t core;    /* pinned core, -1 = runs on either */
    bool idle;      /* IDLE0 / IDLE1 */
    bool system;    /* protected: cannot be stopped or killed from the UI */
    bool stopped;   /* suspended from here, can be continued */
    uint32_t stack_free; /* lowest free stack ever seen (high-water mark), bytes */
    uint32_t stack_size; /* total stack bytes (0 = unknown, e.g. a static-stack task) */
    bool stack_psram;    /* true: task stack lives in PSRAM, false: internal DRAM */
    uint64_t runtime_us; /* CPU time since boot */
    uintptr_t handle, stack_base;
} proc_t;

void procs_init(void);
/* Takes a new snapshot; sysmon calls it once per second. */
void procs_sample(void);
/* Copies the last snapshot (unsorted). `interval_us`, if given, is the sample length. */
int procs_list(proc_t *out, int max, uint32_t *interval_us);
bool procs_find(uint32_t id, proc_t *out);
/* CPU % history of one task, oldest first; returns the sample count. */
int procs_history(uint32_t id, uint8_t *pct, int max);
/* "run", "ready", "sleep", "susp", "stop", "exit" */
const char *procs_state_name(const proc_t *p);
/* ps(1) STAT letter: R running/runnable, S sleeping, T stopped, Z exiting */
char procs_state_letter(const proc_t *p);
/* Applies an operation; returns nullptr on success or a short reason. */
const char *procs_signal(uint32_t id, proc_op_t op);
