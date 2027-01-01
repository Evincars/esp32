#pragma once

#include <cstddef>
#include <cstdint>

/* Transport-agnostic command-line for the analyzer. The SSH server feeds it one
   line at a time and streams the text back to the client through write().
   The same engine could back a serial or telnet console. */

typedef struct {
    /* binary-safe; err = diagnostics, which must not end up in a downloaded file */
    void (*write)(const char *data, size_t len, bool err, void *ctx);
    /* The client's stdin: > 0 bytes read, 0 end of file, < 0 connection lost.
       nullptr = an interactive shell; otherwise one command is run on its own
       (`ssh root@board "get /flash/x" > x`) and its output is left untouched. */
    int (*read)(uint8_t *buf, size_t len, void *ctx);
    void *ctx;
} cli_io_t;

typedef struct {
    const char *group, *name;
    const char *alias; /* other names, comma separated, or nullptr */
    const char *args, *desc;
    int (*fn)(int argc, char **argv);
} cli_cmd_t;

#define CLI_LINE_MAX 320

/* One console at a time: resets the working directory. */
void cli_session_begin(void);

/* Runs one command line and returns its exit status (0 = success). Long
   operations (Wi-Fi scan, LAN discovery, port scan) block until finished,
   printing progress. The caller's stack may be in PSRAM: everything that touches
   the flash is handed to a helper task with an internal stack. */
int cli_execute(const char *line, const cli_io_t *io);

/* Called from write() when the client is gone: a running transfer gives up. */
void cli_connection_lost(void);

const char *cli_banner(void); /* shown once on connect */
const char *cli_prompt(void); /* e.g. "esp32:/flash> " */

/* The command table: the source of `help` and of the web dashboard's help. */
const cli_cmd_t *cli_commands(int *count);
