#pragma once

#include <cstdint>

/* ICMP echo ("ping") to one host at a time, shared by the device UI, the web
   dashboard and the SSH shell. Hostnames are resolved in a background task, so
   starting a ping never blocks the caller. */

#define NETPING_LOG 12  /* output lines kept, newest last */
#define NETPING_HIST 20 /* round-trip times kept for charts */
#define NETPING_LINE 136

typedef struct {
    bool running;   /* echo requests are being sent */
    bool resolving; /* looking up the host name */
    char target[64]; /* as entered */
    char ip[46];     /* resolved address */
    int count;       /* requested echoes, 0 = until stopped */
    uint32_t sent, received;
    uint32_t last_ms, min_ms, max_ms, sum_ms;
    int last_ttl;
    char error[128];
    int nlines;
    uint32_t total_lines; /* lines ever written in this session (for incremental readers) */
    char lines[NETPING_LOG][NETPING_LINE];
    int nhist;
    int16_t hist[NETPING_HIST]; /* RTT ms, -1 = timeout; oldest first */
} netping_status_t;

/* Starts pinging `host` (IPv4/IPv6 literal or hostname) `count` times (0 = until
   stopped), one echo per second. Stops any ping in progress. Returns nullptr on
   success or a reason. */
const char *netping_start(const char *host, int count);
void netping_stop(void);
bool netping_active(void); /* resolving or running */
void netping_status(netping_status_t *out);
