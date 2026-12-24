#include "netping.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/ip_addr.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "ping/ping_sock.h"
#include "wifi_mgr.h"

static const char *TAG = "ping";

#define DATA_SIZE 56 /* like Linux ping: 56 + 8 ICMP header = 64 bytes */

/* State is shared by the ping thread (callbacks), the resolver task and the
   callers; every access is inside this spinlock and none of it blocks. */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static netping_status_t s_st;
static esp_ping_handle_t s_hdl; /* live session, null once it has ended */
static uint32_t s_gen;          /* bumped per start/cancel; stale callbacks compare it */

/* caller holds s_mux */
static void add_line_locked(const char *text)
{
    if (s_st.nlines == NETPING_LOG) {
        memmove(s_st.lines[0], s_st.lines[1], (NETPING_LOG - 1) * NETPING_LINE);
        s_st.nlines--;
    }
    strlcpy(s_st.lines[s_st.nlines++], text, NETPING_LINE);
    s_st.total_lines++;
}

static void add_hist_locked(int ms)
{
    if (s_st.nhist == NETPING_HIST) {
        memmove(s_st.hist, s_st.hist + 1, (NETPING_HIST - 1) * sizeof(s_st.hist[0]));
        s_st.nhist--;
    }
    s_st.hist[s_st.nhist++] = (int16_t)std::min(ms, 32767);
}

static void fail(uint32_t gen, const char *why)
{
    taskENTER_CRITICAL(&s_mux);
    if (gen == s_gen) {
        s_st.resolving = false;
        s_st.running = false;
        strlcpy(s_st.error, why, sizeof(s_st.error));
        char line[NETPING_LINE];
        snprintf(line, sizeof(line), "ping: %s: %s", s_st.target, why);
        add_line_locked(line);
    }
    taskEXIT_CRITICAL(&s_mux);
}

/* esp_ping needs a FreeRTOS task stack and a raw ICMP socket, both of which
   must come from internal (8-bit) RAM — PSRAM does not count, which is why a
   ping can fail while PSRAM looks free. Report what is actually available so
   the message points at the real limit. */
#define PING_MIN_INTERNAL 12288 /* resolver + ping task stacks + socket buffers */
static size_t free_internal(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
static void mem_msg(char *out, size_t n, const char *what)
{
    size_t freeb = free_internal();
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    snprintf(out, n, "%s: only %uK internal RAM free (%uK block) - stop FTP/sniffer and retry",
             what, (unsigned)(freeb / 1024), (unsigned)(largest / 1024));
}

static void on_success(esp_ping_handle_t hdl, void *args)
{
    uint32_t gen = (uint32_t)(uintptr_t)args;
    uint16_t seq = 0;
    uint8_t ttl = 0;
    uint32_t ms = 0, size = 0;
    ip_addr_t from = {};
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seq, sizeof(seq));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TTL, &ttl, sizeof(ttl));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &ms, sizeof(ms));
    esp_ping_get_profile(hdl, ESP_PING_PROF_SIZE, &size, sizeof(size));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &from, sizeof(from));
    char ip[46];
    ipaddr_ntoa_r(&from, ip, sizeof(ip));
    char line[NETPING_LINE];
    snprintf(line, sizeof(line), "%lu bytes from %s: icmp_seq=%u ttl=%u time=%lu ms", (unsigned long)size, ip, seq,
             ttl, (unsigned long)ms);

    taskENTER_CRITICAL(&s_mux);
    if (gen == s_gen) {
        s_st.sent = seq;
        s_st.received++;
        s_st.last_ms = ms;
        s_st.last_ttl = ttl;
        s_st.sum_ms += ms;
        if (s_st.received == 1 || ms < s_st.min_ms) s_st.min_ms = ms;
        s_st.max_ms = std::max(s_st.max_ms, ms);
        add_hist_locked((int)ms);
        add_line_locked(line);
    }
    taskEXIT_CRITICAL(&s_mux);
}

static void on_timeout(esp_ping_handle_t hdl, void *args)
{
    uint32_t gen = (uint32_t)(uintptr_t)args;
    uint16_t seq = 0;
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seq, sizeof(seq));
    char line[NETPING_LINE];
    snprintf(line, sizeof(line), "Request timeout for icmp_seq %u", seq);
    taskENTER_CRITICAL(&s_mux);
    if (gen == s_gen) {
        s_st.sent = seq;
        add_hist_locked(-1);
        add_line_locked(line);
    }
    taskEXIT_CRITICAL(&s_mux);
}

static void on_end(esp_ping_handle_t hdl, void *args)
{
    uint32_t gen = (uint32_t)(uintptr_t)args;
    uint32_t tx = 0, rx = 0, dur = 0;
    esp_ping_get_profile(hdl, ESP_PING_PROF_REQUEST, &tx, sizeof(tx));
    esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &rx, sizeof(rx));
    esp_ping_get_profile(hdl, ESP_PING_PROF_DURATION, &dur, sizeof(dur));

    taskENTER_CRITICAL(&s_mux);
    if (s_hdl == hdl) s_hdl = nullptr; /* from here on nobody may touch this session */
    if (gen == s_gen) {
        char line[NETPING_LINE];
        s_st.running = false;
        s_st.sent = tx;
        snprintf(line, sizeof(line), "--- %s ping statistics ---", s_st.target);
        add_line_locked(line);
        snprintf(line, sizeof(line), "%lu transmitted, %lu received, %lu%% loss, time %lu ms", (unsigned long)tx,
                 (unsigned long)rx, tx ? (unsigned long)((tx - rx) * 100 / tx) : 0UL, (unsigned long)dur);
        add_line_locked(line);
        if (rx) {
            snprintf(line, sizeof(line), "rtt min/avg/max = %lu/%lu/%lu ms", (unsigned long)s_st.min_ms,
                     (unsigned long)(s_st.sum_ms / rx), (unsigned long)s_st.max_ms);
            add_line_locked(line);
        }
    }
    taskEXIT_CRITICAL(&s_mux);
    /* only flags the session; the ping thread frees it after this callback returns */
    esp_ping_delete_session(hdl);
}

static void resolve_task(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    char host[64];
    int count;
    taskENTER_CRITICAL(&s_mux);
    strlcpy(host, s_st.target, sizeof(host));
    count = s_st.count;
    taskEXIT_CRITICAL(&s_mux);

    ip_addr_t target = {};
    struct addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    struct addrinfo *res = nullptr;
    if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) {
        fail(gen, "unknown host");
        vTaskDelete(nullptr);
        return;
    }
    if (res->ai_family == AF_INET) {
        struct in_addr a4 = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        inet_addr_to_ip4addr(ip_2_ip4(&target), &a4);
        IP_SET_TYPE_VAL(target, IPADDR_TYPE_V4);
    } else {
        struct in6_addr a6 = ((struct sockaddr_in6 *)res->ai_addr)->sin6_addr;
        inet6_addr_to_ip6addr(ip_2_ip6(&target), &a6);
        IP_SET_TYPE_VAL(target, IPADDR_TYPE_V6);
    }
    freeaddrinfo(res);
    char ip[46];
    ipaddr_ntoa_r(&target, ip, sizeof(ip));

    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr = target;
    cfg.count = count;
    cfg.interval_ms = 1000;
    cfg.timeout_ms = 1000;
    cfg.data_size = DATA_SIZE;
    cfg.task_stack_size = 4096;
    esp_ping_callbacks_t cbs = {};
    cbs.cb_args = (void *)(uintptr_t)gen;
    cbs.on_ping_success = on_success;
    cbs.on_ping_timeout = on_timeout;
    cbs.on_ping_end = on_end;
    esp_ping_handle_t hdl = nullptr;
    if (esp_ping_new_session(&cfg, &cbs, &hdl) != ESP_OK) {
        char msg[NETPING_LINE];
        mem_msg(msg, sizeof(msg), "could not open an ICMP socket");
        fail(gen, msg);
        vTaskDelete(nullptr);
        return;
    }

    bool current;
    taskENTER_CRITICAL(&s_mux);
    current = gen == s_gen;
    if (current) {
        s_hdl = hdl;
        s_st.resolving = false;
        s_st.running = true;
        strlcpy(s_st.ip, ip, sizeof(s_st.ip));
        char line[NETPING_LINE];
        if (strcmp(host, ip) == 0) snprintf(line, sizeof(line), "PING %s: %d data bytes", ip, DATA_SIZE);
        else snprintf(line, sizeof(line), "PING %s (%s): %d data bytes", host, ip, DATA_SIZE);
        add_line_locked(line);
    }
    taskEXIT_CRITICAL(&s_mux);
    if (current) esp_ping_start(hdl);
    else esp_ping_delete_session(hdl); /* cancelled while resolving */
    vTaskDelete(nullptr);
}

/* caller holds s_mux */
static void stop_locked(void)
{
    if (s_hdl) esp_ping_stop(s_hdl); /* only clears a flag; on_end follows within ~1 s */
}

const char *netping_start(const char *host, int count)
{
    while (*host == ' ') host++;
    if (!*host) return "enter an IP address or host name";
    if (strlen(host) >= sizeof(s_st.target)) return "host name too long";
    if (wifi_mgr_state() != WIFI_ST_CONNECTED) return "not connected to Wi-Fi";
    if (free_internal() < PING_MIN_INTERNAL) {
        static char msg[128];
        mem_msg(msg, sizeof(msg), "cannot start ping");
        return msg;
    }

    uint32_t gen;
    taskENTER_CRITICAL(&s_mux);
    stop_locked();
    s_hdl = nullptr; /* the old session ends on its own; its callbacks see a stale gen */
    gen = ++s_gen;
    memset(&s_st, 0, sizeof(s_st));
    strlcpy(s_st.target, host, sizeof(s_st.target));
    /* trim trailing blanks from keyboards that add one */
    for (int i = (int)strlen(s_st.target) - 1; i >= 0 && s_st.target[i] == ' '; i--) s_st.target[i] = 0;
    s_st.count = std::max(0, count);
    s_st.resolving = true;
    taskEXIT_CRITICAL(&s_mux);

    if (xTaskCreatePinnedToCore(resolve_task, "ping_dns", 4096, (void *)(uintptr_t)gen, 3, nullptr, 0) != pdPASS) {
        static char msg[128];
        mem_msg(msg, sizeof(msg), "out of memory");
        taskENTER_CRITICAL(&s_mux);
        if (gen == s_gen) s_st.resolving = false;
        taskEXIT_CRITICAL(&s_mux);
        return msg;
    }
    ESP_LOGI(TAG, "pinging %s", host);
    return nullptr;
}

void netping_stop(void)
{
    taskENTER_CRITICAL(&s_mux);
    if (s_st.resolving) {
        s_gen++; /* the resolver drops its result */
        s_st.resolving = false;
        add_line_locked("cancelled");
    } else {
        stop_locked();
    }
    taskEXIT_CRITICAL(&s_mux);
}

bool netping_active(void)
{
    taskENTER_CRITICAL(&s_mux);
    bool a = s_st.running || s_st.resolving;
    taskEXIT_CRITICAL(&s_mux);
    return a;
}

void netping_status(netping_status_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_st;
    taskEXIT_CRITICAL(&s_mux);
}
