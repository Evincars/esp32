#pragma once

#include <cstddef>

/* Small registry of the memory-heavy features, so that when one cannot start
   (internal RAM too fragmented) the UI can offer to stop another and free it,
   instead of just failing. Used by both the device UI and the web dashboard. */

typedef enum {
    RES_SNIFFER,
    RES_FTP,
    RES_SSH,
    RES_WEB,
    RES_ROGUE,
    RES_REPEATER,
    RES_SPECTRUM,
    RES_CSI,
    RES_FLIGHTS,
    RES_COUNT,
} res_id_t;

typedef struct {
    res_id_t id;
    const char *name; /* human label, e.g. "FTP server" */
    const char *key;  /* short token used by the web API, e.g. "ftp" */
} res_item_t;

const res_item_t *resman_item(res_id_t id);
bool resman_is_running(res_id_t id);
void resman_stop(res_id_t id);

/* Copies the currently-running heavy features into out (excluding `except`,
   or pass RES_COUNT to include all). Returns the count. */
int resman_running(res_item_t *out, int max, res_id_t except);

/* Free / largest-contiguous internal (8-bit) RAM, bytes. */
size_t resman_free_internal(void);
size_t resman_largest_internal(void);

/* Heuristic: is there likely not enough internal RAM to start a feature that
   needs roughly `need` contiguous bytes (e.g. a task stack)? */
bool resman_low(size_t need);
