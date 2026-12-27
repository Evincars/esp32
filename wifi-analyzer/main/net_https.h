#pragma once

#include <cstddef>
#include <cstdint>

/* Tiny HTTPS client on top of esp_http_client + the IDF certificate bundle.
   One connection object keeps its TLS session open (keep-alive) for as long as
   requests go to the same host, so a burst of map tiles costs one handshake.
   Response bodies land in PSRAM. Not thread-safe: one connection per task. */

typedef struct https_conn https_conn_t;

typedef struct {
    int status;         /* HTTP status, or -1 on a transport/TLS error */
    char *body;         /* PSRAM, NUL-terminated; free() it. nullptr when empty */
    size_t len;
    bool truncated;     /* body was longer than max_body */
    int rl_remaining;   /* x-ratelimit-remaining (first number), -1 if absent */
    int rl_reset_s;     /* x-ratelimit-reset, seconds, -1 if absent */
    int retry_after_s;  /* Retry-After, seconds, -1 if absent */
} https_resp_t;

https_conn_t *https_conn_new(void);
/* Closes the connection and frees everything. Accepts nullptr. */
void https_conn_free(https_conn_t *c);
/* Drops the open TLS session (next request reconnects). */
void https_conn_close(https_conn_t *c);

/* GET (post_body == nullptr) or POST `post_body` as application/json.
   `hdr_key`/`hdr_val` add one extra request header (may be nullptr).
   Returns true when a complete HTTP response arrived (any status). */
bool https_request(https_conn_t *c, const char *url, const char *post_body, const char *hdr_key,
                   const char *hdr_val, size_t max_body, https_resp_t *out);

/* Same User-Agent for every request (tile servers and beaconDB ask for one). */
#define HTTPS_USER_AGENT "ESP32-WiFiToolkit/1.0 (ESP-IDF; flight radar)"
