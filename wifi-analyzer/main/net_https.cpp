#include "net_https.h"

#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"

/* mbedTLS's bundle (wolfSSL ships a same-named header earlier on the include path) */
extern "C" esp_err_t esp_crt_bundle_attach(void *conf);

static const char *TAG = "https";

struct https_conn {
    esp_http_client_handle_t h;
    char host[64];
    /* collector for the request in flight */
    char *buf;
    size_t len, cap, max;
    bool truncated;
    int rl_remaining, rl_reset, retry_after;
};

static void host_of(const char *url, char *out, size_t n)
{
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    size_t k = 0;
    while (*p && *p != '/' && *p != ':' && k + 1 < n) out[k++] = *p++;
    out[k] = 0;
}

static esp_err_t on_event(esp_http_client_event_t *e)
{
    auto *c = (https_conn *)e->user_data;
    if (!c) return ESP_OK;
    switch (e->event_id) {
    case HTTP_EVENT_ON_HEADER:
        if (!strcasecmp(e->header_key, "x-ratelimit-remaining")) c->rl_remaining = atoi(e->header_value);
        else if (!strcasecmp(e->header_key, "x-ratelimit-reset")) c->rl_reset = atoi(e->header_value);
        else if (!strcasecmp(e->header_key, "retry-after")) c->retry_after = atoi(e->header_value);
        break;
    case HTTP_EVENT_ON_DATA: {
        if (e->data_len <= 0) break;
        size_t n = (size_t)e->data_len;
        if (c->len + n > c->max) {
            c->truncated = true;
            n = c->max > c->len ? c->max - c->len : 0;
        }
        if (!n) break;
        if (c->len + n + 1 > c->cap) {
            size_t ncap = c->cap ? c->cap : 8192;
            while (ncap < c->len + n + 1) ncap *= 2;
            if (ncap > c->max + 1) ncap = c->max + 1;
            auto *nb = (char *)heap_caps_realloc(c->buf, ncap, MALLOC_CAP_SPIRAM);
            if (!nb) {
                c->truncated = true;
                break;
            }
            c->buf = nb;
            c->cap = ncap;
        }
        memcpy(c->buf + c->len, e->data, n);
        c->len += n;
        c->buf[c->len] = 0;
        break;
    }
    default:
        break;
    }
    return ESP_OK;
}

https_conn_t *https_conn_new(void)
{
    return (https_conn_t *)heap_caps_calloc(1, sizeof(https_conn), MALLOC_CAP_SPIRAM);
}

void https_conn_close(https_conn_t *c)
{
    if (!c || !c->h) return;
    esp_http_client_cleanup(c->h);
    c->h = nullptr;
    c->host[0] = 0;
}

void https_conn_free(https_conn_t *c)
{
    if (!c) return;
    https_conn_close(c);
    free(c->buf);
    free(c);
}

bool https_request(https_conn_t *c, const char *url, const char *post_body, const char *hdr_key,
                   const char *hdr_val, size_t max_body, https_resp_t *out)
{
    memset(out, 0, sizeof(*out));
    out->status = -1;
    out->rl_remaining = out->rl_reset_s = out->retry_after_s = -1;
    if (!c) return false;

    char host[64];
    host_of(url, host, sizeof(host));
    if (c->h && strcmp(host, c->host) != 0) https_conn_close(c);

    if (!c->h) {
        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.user_agent = HTTPS_USER_AGENT;
        cfg.timeout_ms = 10000;
        cfg.event_handler = on_event;
        cfg.user_data = c;
        cfg.buffer_size = 2048;
        cfg.buffer_size_tx = 1024;
        cfg.keep_alive_enable = true;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        c->h = esp_http_client_init(&cfg);
        if (!c->h) return false;
        strlcpy(c->host, host, sizeof(c->host));
    } else {
        esp_http_client_set_url(c->h, url);
    }

    /* fresh collector (the buffer itself is handed to the caller) */
    c->buf = nullptr;
    c->len = c->cap = 0;
    c->max = max_body;
    c->truncated = false;
    c->rl_remaining = c->rl_reset = c->retry_after = -1;

    if (post_body) {
        esp_http_client_set_method(c->h, HTTP_METHOD_POST);
        esp_http_client_set_header(c->h, "Content-Type", "application/json");
        esp_http_client_set_post_field(c->h, post_body, (int)strlen(post_body));
    } else {
        esp_http_client_set_method(c->h, HTTP_METHOD_GET);
        esp_http_client_delete_header(c->h, "Content-Type");
        esp_http_client_set_post_field(c->h, nullptr, 0);
    }
    if (hdr_key) {
        if (hdr_val && hdr_val[0]) esp_http_client_set_header(c->h, hdr_key, hdr_val);
        else esp_http_client_delete_header(c->h, hdr_key);
    }

    esp_err_t err = esp_http_client_perform(c->h);
    if (hdr_key) esp_http_client_delete_header(c->h, hdr_key);

    out->body = c->buf;
    out->len = c->len;
    out->truncated = c->truncated;
    out->rl_remaining = c->rl_remaining;
    out->rl_reset_s = c->rl_reset;
    out->retry_after_s = c->retry_after;
    c->buf = nullptr;

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s: %s", host, esp_err_to_name(err));
        https_conn_close(c); /* a broken session must not be reused */
        return false;
    }
    out->status = esp_http_client_get_status_code(c->h);
    return true;
}
