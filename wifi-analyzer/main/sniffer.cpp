#include "sniffer.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "app_settings.h"
#include "flashfs.h"
#include "sdcard.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "pkt_decode.h"
#include "spectrum.h"
#include "wifi_mgr.h"

static const char *TAG = "sniffer";

/* ---------------- sizing ---------------- */

#define STAGE_BYTES (160 * 1024)       /* capture hooks -> worker queue */
#define ARENA_MAX (3 * 1024 * 1024)    /* frame store, upper bound */
#define ARENA_MIN (256 * 1024)
#define PSRAM_RESERVE (1536 * 1024)    /* left free for everything else */
#define INDEX_N 16384                  /* frames addressable at once */
#define MSG_SLOTS 64                   /* reassembled HTTP messages kept */
#define MSG_MAX_BYTES (512 * 1024)     /* per message */
#define MSG_POOL_BYTES (1536 * 1024)   /* all messages together */
#define CONN_N 24                      /* TCP connections followed at once */
#define CONN_IDLE_MS 15000
#define MSG_IDLE_MS 4000               /* an undelimited message ends after this much silence */
/* Internal-RAM floor. All the sniffer's big buffers live in PSRAM and the only
   internal cost of a running capture is the 6 KB worker stack, so pausing frees
   almost nothing - this floor is just a last-resort guard against starving the
   Wi-Fi/lwIP stacks when the whole system runs low. It must sit well under this
   board's idle free internal (~12 KB) or a capture is stuck permanently "paused"
   on a loaded device (the old 16 KB floor did exactly that). */
#define LOWMEM_PAUSE (6 * 1024)        /* internal RAM floor: stop capturing below it */
#define LOWMEM_RESUME (9 * 1024)

/* ---------------- state ---------------- */

typedef struct {
    uint8_t src;
    int8_t rssi, noise;
    uint8_t channel, rate, sig_mode, mcs, cwb;
    uint16_t len, caplen;
    uint32_t t_ms;
} stage_hdr_t;

typedef struct {
    uint32_t seq, off;
} idx_t;

typedef struct {
    sniff_msg_t m;
    uint8_t *buf;
    uint32_t cap;
    bool hdr_done;
    bool body_sniffed;   /* JSON-ness decided from the first body byte */
    uint32_t chunk_pos;  /* next chunk-size line (chunked bodies) */
    uint32_t last_ms;
} msg_slot_t;

typedef struct {
    bool used, v6;
    uint8_t ip[2][16];
    uint16_t port[2];
    uint32_t last_ms;
    struct {
        uint32_t next;   /* next expected TCP sequence number */
        uint32_t msg;    /* message being assembled, 0 = none */
    } dir[2];
    uint32_t req_id;     /* last request seen on this connection */
    char req_line[SNIFF_NOTE];
} conn_t;

static SemaphoreHandle_t s_lock; /* frame store, stats and messages */
static RingbufHandle_t s_stage;
static TaskHandle_t s_worker;

static uint8_t *s_arena;
static uint32_t s_arena_size;
static uint32_t s_head;     /* next write offset */
static idx_t *s_idx;
static uint32_t s_seq;      /* newest stored */
static uint32_t s_oldest = 1;
static uint32_t s_floor;    /* frames up to here were cleared */
static uint64_t s_stored_bytes;

static msg_slot_t *s_msgs;
static uint32_t s_msg_seq;
static uint32_t s_msg_bytes;

static conn_t *s_conns;     /* worker-only */
static volatile bool s_reset_flows;

static sniff_stats_t s_stats;
static volatile uint32_t s_drops; /* counted by the hooks */
static volatile bool s_lowmem;
static volatile bool s_running;
static sniff_mode_t s_mode;
static volatile sniff_filter_t s_filter = SF_ALL;
static int64_t s_t0;
static int s_channel = 1;

/* ---------------- PCAP recorder ---------------- */

/* The sniffer stays authoritative about packet timestamps and link type;
   this layer just serializes each frame to a file. Wireshark reads classic
   PCAP with uint32 magic 0xa1b2c3d4, a global header per file, and a 16-byte
   record header per packet. */
#define PCAP_MAGIC 0xa1b2c3d4u
#define PCAP_LT_EN10MB 1   /* Ethernet */
#define PCAP_LT_IEEE80211 105
static portMUX_TYPE s_pcap_mux = portMUX_INITIALIZER_UNLOCKED; /* guards the small counters */
static SemaphoreHandle_t s_pcap_io; /* serializes the file write vs. fopen/fclose */
static FILE *s_pcap_f;
static bool s_pcap_flash; /* this recording is on internal flash, not SD */
static pcap_state_t s_pcap;
static uint64_t s_pcap_flushed_at;

static void pcap_write_global(FILE *f, int lt)
{
    struct {
        uint32_t magic;
        uint16_t vmaj, vmin;
        int32_t  thiszone;
        uint32_t sigfigs;
        uint32_t snaplen;
        uint32_t network;
    } g = { PCAP_MAGIC, 2, 4, 0, 0, SNIFF_CAP, (uint32_t)lt };
    fwrite(&g, sizeof(g), 1, f);
}

static void pcap_record(const sniff_pkt_t *pk, const uint8_t *data)
{
    /* The whole file write runs under s_pcap_io - NOT the global s_lock - so a slow
       SPIFFS/SD write can never block sniffer_get()/sniffer_stats() on the UI thread
       (that froze the device and made Stop unresponsive). s_pcap_io also serializes
       this write against sniffer_pcap_stop()'s fclose, so the handle can't be closed
       out from under an in-flight fwrite. */
    if (!s_pcap_io) return;
    xSemaphoreTake(s_pcap_io, portMAX_DELAY);
    FILE *f = s_pcap_f;
    bool failed = false;
    if (f) {
        /* Serialize the card write against web upload/download with a NON-blocking
           try-lock: if an upload is holding the card we skip this frame (live capture
           keeps running) and count the drop. Internal flash (SPIFFS) has no such
           lock, so none is taken there. */
        if (s_pcap_flash || sdcard_io_lock(0)) {
            /* wallclock-ish timestamp: boot base in seconds, offset by pk->t_ms */
            int64_t now_us = s_t0 + (int64_t)pk->t_ms * 1000;
            uint32_t sec = now_us / 1000000;
            uint32_t usec = now_us % 1000000;
            struct {
                uint32_t ts_sec, ts_usec, incl_len, orig_len;
            } rh = { sec, usec, pk->caplen, pk->len };
            bool ok = fwrite(&rh, sizeof(rh), 1, f) == 1 &&
                      fwrite(data, 1, pk->caplen, f) == pk->caplen;
            if (ok) {
                portENTER_CRITICAL(&s_pcap_mux);
                s_pcap.frames++;
                s_pcap.bytes += sizeof(rh) + pk->caplen;
                portEXIT_CRITICAL(&s_pcap_mux);
                /* flush every ~128 KiB so Wireshark can tail the live file */
                if (s_pcap.bytes - s_pcap_flushed_at > 128 * 1024) {
                    fflush(f);
                    s_pcap_flushed_at = s_pcap.bytes;
                }
            } else {
                strlcpy(s_pcap.last_err, s_pcap_flash ? "write failed (flash full?)" : "write failed (card full?)",
                        sizeof(s_pcap.last_err));
                failed = true;
            }
            if (!s_pcap_flash) sdcard_io_unlock();
        } else {
            portENTER_CRITICAL(&s_pcap_mux);
            s_pcap.dropped++;
            portEXIT_CRITICAL(&s_pcap_mux);
        }
    }
    xSemaphoreGive(s_pcap_io);
    if (failed) sniffer_pcap_stop(); /* close outside s_pcap_io to avoid self-deadlock */
}

bool sniffer_pcap_start(void)
{
    if (s_pcap_f) return true;
    bool flash = g_settings.capture_target == CAPTURE_TO_FLASH;
    const char *root = flash ? FLASHFS_MOUNT : "/sdcard";
    if (flash && !flashfs_mounted()) {
        strlcpy(s_pcap.last_err, "internal flash not mounted", sizeof(s_pcap.last_err));
        return false;
    }
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    char name[160];
    const char *modestr = s_mode == SNIFF_MODE_LAN ? "lan" : "air";
    if (flash) {
        /* SPIFFS is a FLAT filesystem with a 32-char object-name limit
           (CONFIG_SPIFFS_OBJ_NAME_LEN), and the "/flash" base path is stripped
           before SPIFFS sees the name. A "/captures/YYYYMMDD-HHMMSS-lan.pcap"
           name is 34 chars once the base is gone, so fopen() fails with
           ENAMETOOLONG - which the old code mis-reported as "flash full". Use a
           short, unique, subdir-free name that fits: /cap-MMDD-HHMMSS-x.pcap. */
        snprintf(name, sizeof(name), "%s/cap-%02d%02d-%02d%02d%02d-%c.pcap", root,
                 tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, modestr[0]);
    } else {
        /* SD card is FAT: long names and a tidy captures/ subfolder are fine.
           mkdir may fail with EEXIST, which we ignore. */
        char dir[64];
        snprintf(dir, sizeof(dir), "%s/captures", root);
        mkdir(dir, 0755);
        snprintf(name, sizeof(name), "%s/captures/%04d%02d%02d-%02d%02d%02d-%s.pcap", root,
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, modestr);
    }
    FILE *f = fopen(name, "wb");
    if (!f) {
        strlcpy(s_pcap.last_err, flash ? "fopen failed (flash full?)" : "fopen failed (SD not mounted?)",
                sizeof(s_pcap.last_err));
        return false;
    }
    s_pcap_flash = flash;
    int lt = s_mode == SNIFF_MODE_LAN ? PCAP_LT_EN10MB : PCAP_LT_IEEE80211;
    pcap_write_global(f, lt);
    portENTER_CRITICAL(&s_pcap_mux);
    s_pcap_f = f;
    s_pcap.recording = true;
    s_pcap.bytes = 24; /* global header */
    s_pcap.frames = 0;
    strlcpy(s_pcap.path, name, sizeof(s_pcap.path));
    s_pcap.last_err[0] = 0;
    s_pcap_flushed_at = 0;
    portEXIT_CRITICAL(&s_pcap_mux);
    ESP_LOGI(TAG, "pcap: recording to %s", name);
    return true;
}

void sniffer_pcap_stop(void)
{
    /* Hold s_pcap_io so we wait for any in-flight pcap_record() write to finish
       before closing the handle - never fclose() a FILE mid-fwrite(). */
    if (s_pcap_io) xSemaphoreTake(s_pcap_io, portMAX_DELAY);
    FILE *f;
    portENTER_CRITICAL(&s_pcap_mux);
    f = s_pcap_f;
    s_pcap_f = nullptr;
    s_pcap.recording = false;
    portEXIT_CRITICAL(&s_pcap_mux);
    if (f) {
        fflush(f);
        fsync(fileno(f));
        fclose(f);
        ESP_LOGI(TAG, "pcap: stopped (%lu frames, %llu bytes)",
                 (unsigned long)s_pcap.frames, (unsigned long long)s_pcap.bytes);
    }
    if (s_pcap_io) xSemaphoreGive(s_pcap_io);
}

void sniffer_pcap_state(pcap_state_t *out)
{
    portENTER_CRITICAL(&s_pcap_mux);
    *out = s_pcap;
    portEXIT_CRITICAL(&s_pcap_mux);
}

/* LAN hook: the original lwIP entry points of the station netif */
static struct netif *s_nif;
static netif_input_fn s_orig_input;
static netif_linkoutput_fn s_orig_linkoutput;
static bool s_hooked; /* the originals are kept after unhooking: a frame may still be in flight */

static const char *FILTER_NAMES[] = {"All",      "ARP",  "ICMP",      "TCP",  "TCP data",
                                     "UDP",      "DNS",  "DHCP",      "HTTP/TLS", "HTTP",
                                     "HTTP body", "JSON", "Mgmt",     "EAPOL"};
static const uint32_t FILTER_MASK[] = {
    0xFFFFFFFF, PKT_C_ARP,  PKT_C_ICMP, PKT_C_TCP,      PKT_C_TCPDATA, PKT_C_UDP,  PKT_C_DNS,
    PKT_C_DHCP, PKT_C_WEB,  PKT_C_HTTP, PKT_C_HTTPBODY, PKT_C_JSON,    PKT_C_MGMT, PKT_C_EAPOL,
};
static_assert(sizeof(FILTER_NAMES) / sizeof(FILTER_NAMES[0]) == SF_COUNT, "one name per filter");
static_assert(sizeof(FILTER_MASK) / sizeof(FILTER_MASK[0]) == SF_COUNT, "one mask per filter");

struct Lock {
    Lock() { xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_lock); }
};

static uint32_t now_ms(void)
{
    return (uint32_t)((esp_timer_get_time() - s_t0) / 1000);
}

/* ---------------- capture hooks: copy into the staging queue, nothing else ---------------- */

static void drop_one(void)
{
    __atomic_fetch_add(&s_drops, 1, __ATOMIC_RELAXED);
}

static void stage_pbuf(struct pbuf *p, sniff_src_t src)
{
    if (!s_running || !p || !s_stage) return;
    if (s_lowmem) {
        drop_one();
        return;
    }
    int caplen = std::min<int>(p->tot_len, SNIFF_CAP);
    void *item = nullptr;
    if (xRingbufferSendAcquire(s_stage, &item, sizeof(stage_hdr_t) + caplen, 0) != pdTRUE || !item) {
        drop_one();
        return;
    }
    stage_hdr_t *h = (stage_hdr_t *)item;
    memset(h, 0, sizeof(*h));
    h->src = src;
    h->len = p->tot_len;
    h->caplen = pbuf_copy_partial(p, (uint8_t *)item + sizeof(stage_hdr_t), caplen, 0);
    h->t_ms = now_ms();
    xRingbufferSendComplete(s_stage, item);
}

static err_t hook_input(struct pbuf *p, struct netif *inp)
{
    stage_pbuf(p, SNIFF_SRC_RX);
    return s_orig_input(p, inp);
}

static err_t hook_linkoutput(struct netif *nif, struct pbuf *p)
{
    stage_pbuf(p, SNIFF_SRC_TX);
    return s_orig_linkoutput(nif, p);
}

static esp_err_t install_hook(void *)
{
    if (s_hooked) return ESP_OK;
    if (s_nif->input != hook_input) s_orig_input = s_nif->input;
    if (s_nif->linkoutput != hook_linkoutput) s_orig_linkoutput = s_nif->linkoutput;
    s_nif->input = hook_input;
    s_nif->linkoutput = hook_linkoutput;
    s_hooked = true;
    return ESP_OK;
}

static esp_err_t remove_hook(void *)
{
    if (!s_hooked) return ESP_OK;
    /* only restore if nobody re-created the netif under us */
    if (s_nif->input == hook_input) s_nif->input = s_orig_input;
    if (s_nif->linkoutput == hook_linkoutput) s_nif->linkoutput = s_orig_linkoutput;
    s_hooked = false;
    return ESP_OK;
}

static void promisc_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
    if (!s_running || type == WIFI_PKT_MISC || !s_stage) return;
    auto *pkt = (const wifi_promiscuous_pkt_t *)buf;
    int len = pkt->rx_ctrl.sig_len;
    if (type != WIFI_PKT_CTRL) len -= 4; /* sig_len includes the FCS */
    if (len <= 0) return;
    if (s_lowmem) {
        drop_one();
        return;
    }
    int caplen = std::min(len, SNIFF_CAP);
    void *item = nullptr;
    if (xRingbufferSendAcquire(s_stage, &item, sizeof(stage_hdr_t) + caplen, 0) != pdTRUE || !item) {
        drop_one();
        return;
    }
    stage_hdr_t *h = (stage_hdr_t *)item;
    h->src = SNIFF_SRC_AIR;
    h->rssi = pkt->rx_ctrl.rssi;
    h->noise = pkt->rx_ctrl.noise_floor;
    h->channel = pkt->rx_ctrl.channel;
    h->rate = pkt->rx_ctrl.rate;
    h->sig_mode = pkt->rx_ctrl.sig_mode;
    h->mcs = pkt->rx_ctrl.mcs;
    h->cwb = pkt->rx_ctrl.cwb;
    h->len = len;
    h->caplen = caplen;
    h->t_ms = now_ms();
    memcpy((uint8_t *)item + sizeof(stage_hdr_t), pkt->payload, caplen);
    xRingbufferSendComplete(s_stage, item);
}

/* ---------------- frame store (variable-size records in one PSRAM arena) ---------------- */

static inline bool store_has(uint32_t seq)
{
    return seq && seq > s_floor && seq >= s_oldest && seq <= s_seq;
}

static inline sniff_pkt_t *rec_at(uint32_t seq)
{
    return (sniff_pkt_t *)(s_arena + s_idx[seq % INDEX_N].off);
}

/* caller holds s_lock. Records sit in seq order around the arena, so whatever a new
   record overwrites is always the oldest data: drop records from the oldest end until
   the new one fits. */
static uint32_t store_put(const sniff_pkt_t *hdr, const uint8_t *data)
{
    uint32_t need = (SNIFF_PKT_HDR + hdr->caplen + 3) & ~3u;
    if (need > s_arena_size) return 0;
    uint32_t h = s_head;
    auto valid = []() { return s_oldest <= s_seq; };
    auto off = []() { return s_idx[s_oldest % INDEX_N].off; };
    if (h + need > s_arena_size) {
        while (valid() && off() >= h) s_oldest++; /* the skipped tail is older than what sits at 0 */
        h = 0;
    }
    while (valid() && off() >= h && off() < h + need) s_oldest++;
    while (s_seq + 1 - s_oldest >= INDEX_N) s_oldest++;

    uint32_t seq = s_seq + 1;
    sniff_pkt_t *r = (sniff_pkt_t *)(s_arena + h);
    memcpy(r, hdr, SNIFF_PKT_HDR);
    r->seq = seq;
    memcpy(r->data, data, hdr->caplen);
    s_idx[seq % INDEX_N] = {seq, h};
    s_head = h + need;
    s_seq = seq;
    if (s_oldest == 0) s_oldest = 1;
    s_stored_bytes += need;
    return seq;
}

/* ---------------- HTTP message store ---------------- */

static msg_slot_t *msg_slot(uint32_t id)
{
    if (!s_msgs || !id) return nullptr;
    msg_slot_t *s = &s_msgs[id % MSG_SLOTS];
    return s->m.id == id ? s : nullptr;
}

static void msg_free(msg_slot_t *s)
{
    if (s->buf) {
        heap_caps_free(s->buf);
        s_msg_bytes -= s->cap;
    }
    s->buf = nullptr;
    s->cap = 0;
}

/* caller holds s_lock */
static msg_slot_t *msg_new(void)
{
    uint32_t id = ++s_msg_seq;
    msg_slot_t *s = &s_msgs[id % MSG_SLOTS];
    msg_free(s);
    memset(s, 0, sizeof(*s));
    s->m.id = id;
    s->m.content_length = -1;
    s->m.t_ms = now_ms();
    s->last_ms = s->m.t_ms;
    s_stats.msgs++;
    return s;
}

/* frees the oldest finished messages' bytes until `need` more fit in the pool */
static bool msg_make_room(uint32_t need, uint32_t keep_id)
{
    uint32_t first = s_msg_seq > MSG_SLOTS ? s_msg_seq - MSG_SLOTS + 1 : 1;
    for (uint32_t id = first; s_msg_bytes + need > MSG_POOL_BYTES && id <= s_msg_seq; id++) {
        msg_slot_t *s = msg_slot(id);
        if (s && id != keep_id && s->buf) {
            msg_free(s);
            s->m.raw_len = 0;
            s->m.truncated = true;
        }
    }
    return s_msg_bytes + need <= MSG_POOL_BYTES;
}

/* caller holds s_lock */
static void msg_append(msg_slot_t *s, const uint8_t *d, int n)
{
    if (n <= 0 || s->m.truncated) return;
    uint32_t want = s->m.raw_len + n;
    if (want > MSG_MAX_BYTES) {
        n = MSG_MAX_BYTES - s->m.raw_len;
        s->m.truncated = true;
        if (n <= 0) return;
        want = MSG_MAX_BYTES;
    }
    if (want > s->cap) {
        uint32_t ncap = std::max<uint32_t>({want, s->cap * 2, 4096});
        ncap = std::min<uint32_t>(ncap, MSG_MAX_BYTES);
        uint32_t delta = ncap - s->cap;
        uint8_t *nb = nullptr;
        if (msg_make_room(delta, s->m.id) && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > delta + 512 * 1024) {
            nb = (uint8_t *)heap_caps_realloc(s->buf, ncap, MALLOC_CAP_SPIRAM);
        }
        if (!nb) {
            s->m.truncated = true;
            return;
        }
        s->buf = nb;
        s_msg_bytes += delta;
        s->cap = ncap;
    }
    memcpy(s->buf + s->m.raw_len, d, n);
    s->m.raw_len += n;
}

static bool hdr_value(const uint8_t *b, int hl, const char *name, char *out, size_t len)
{
    int nl = strlen(name);
    for (int i = 0; i < hl;) {
        int e = i;
        while (e < hl && b[e] != '\n') e++;
        if (e - i > nl && b[i + nl] == ':' && strncasecmp((const char *)b + i, name, nl) == 0) {
            int v = i + nl + 1;
            while (v < e && b[v] == ' ') v++;
            int ve = e;
            while (ve > v && (b[ve - 1] == '\r' || b[ve - 1] == ' ')) ve--;
            int k = std::min<int>(ve - v, len - 1);
            memcpy(out, b + v, k);
            out[k] = 0;
            return true;
        }
        i = e + 1;
    }
    return false;
}

static void msg_parse_headers(msg_slot_t *s)
{
    const uint8_t *b = s->buf;
    int hl = pkt_http_header_len(b, s->m.raw_len);
    if (hl < 0) return;
    s->hdr_done = true;
    s->m.hdr_len = hl;
    sniff_msg_t &m = s->m;
    if (memcmp(b, "HTTP/", 5) == 0) {
        m.response = true;
        const uint8_t *sp = (const uint8_t *)memchr(b, ' ', std::min(hl, 16));
        if (sp) m.status = (uint16_t)atoi((const char *)sp + 1);
    } else {
        int i = 0;
        while (i < hl && i < (int)sizeof(m.method) - 1 && b[i] != ' ') {
            m.method[i] = b[i];
            i++;
        }
        m.method[i] = 0;
        int p = i + 1, k = 0;
        while (p < hl && b[p] != ' ' && b[p] != '\r' && k < (int)sizeof(m.path) - 1) m.path[k++] = b[p++];
        m.path[k] = 0;
    }
    char v[48];
    hdr_value(b, hl, "Host", m.host, sizeof(m.host));
    hdr_value(b, hl, "Content-Type", m.ctype, sizeof(m.ctype));
    hdr_value(b, hl, "Content-Encoding", m.encoding, sizeof(m.encoding));
    if (hdr_value(b, hl, "Content-Length", v, sizeof(v))) m.content_length = atol(v);
    m.chunked = hdr_value(b, hl, "Transfer-Encoding", v, sizeof(v)) && strcasestr(v, "chunked");
    s->chunk_pos = hl;
}

/* Has the message reached its end? Chunked bodies are walked chunk by chunk as they
   arrive, so a "0" inside the data never ends one early. */
static bool msg_check_done(msg_slot_t *s)
{
    sniff_msg_t &m = s->m;
    if (!s->hdr_done) return false;
    bool no_body = (m.response && (m.status < 200 || m.status == 204 || m.status == 304)) ||
                   (!m.response && !m.chunked && m.content_length <= 0);
    if (no_body) return true;
    if (m.chunked) {
        while (true) {
            uint32_t p = s->chunk_pos;
            uint32_t e = p;
            while (e < m.raw_len && s->buf[e] != '\n') e++;
            if (e >= m.raw_len) return false; /* size line not complete yet */
            long sz = strtol((const char *)s->buf + p, nullptr, 16);
            if (sz <= 0) return true;          /* last chunk (trailers ignored) */
            s->chunk_pos = e + 1 + sz + 2;     /* data + CRLF */
            if (s->chunk_pos > m.raw_len) return false;
        }
    }
    if (m.content_length >= 0) return m.raw_len >= m.hdr_len + (uint32_t)m.content_length;
    return false; /* ends with the connection */
}

/* ---------------- TCP stream tracking ---------------- */

static bool is_http_start(const uint8_t *d, int n)
{
    static const char *M[] = {"GET ", "POST ", "HEAD ", "PUT ", "DELETE ", "OPTIONS ", "PATCH ", "HTTP/1."};
    for (const char *m : M) {
        int l = strlen(m);
        if (n >= l && memcmp(d, m, l) == 0) return true;
    }
    return false;
}

static conn_t *conn_find(const pkt_tcp_t &t, int *dir, bool create)
{
    int iplen = t.v6 ? 16 : 4;
    conn_t *free_c = nullptr, *oldest = nullptr;
    for (int i = 0; i < CONN_N; i++) {
        conn_t &c = s_conns[i];
        if (!c.used) {
            if (!free_c) free_c = &c;
            continue;
        }
        if (!oldest || c.last_ms < oldest->last_ms) oldest = &c;
        if (c.v6 != t.v6) continue;
        if (c.port[0] == t.sp && c.port[1] == t.dp && !memcmp(c.ip[0], t.sip, iplen) && !memcmp(c.ip[1], t.dip, iplen)) {
            *dir = 0;
            return &c;
        }
        if (c.port[0] == t.dp && c.port[1] == t.sp && !memcmp(c.ip[0], t.dip, iplen) && !memcmp(c.ip[1], t.sip, iplen)) {
            *dir = 1;
            return &c;
        }
    }
    if (!create) return nullptr;
    conn_t *c = free_c ? free_c : oldest;
    memset(c, 0, sizeof(*c));
    c->used = true;
    c->v6 = t.v6;
    memcpy(c->ip[0], t.sip, iplen);
    memcpy(c->ip[1], t.dip, iplen);
    c->port[0] = t.sp;
    c->port[1] = t.dp;
    *dir = 0;
    return c;
}

/* caller holds s_lock */
static void msg_finish(msg_slot_t *s)
{
    if (!s) return;
    if (!s->m.complete) {
        s->m.complete = s->hdr_done && !s->m.gap && !s->m.chunked && s->m.content_length < 0;
    }
    /* let the head frame's class bits know about a body found only later */
    if (store_has(s->m.head_seq)) {
        sniff_pkt_t *r = rec_at(s->m.head_seq);
        if (s->m.raw_len > s->m.hdr_len) r->cls |= PKT_C_HTTPBODY;
        if (s->body_sniffed && (r->cls & PKT_C_JSON) == 0 && strcasestr(s->m.ctype, "json")) r->cls |= PKT_C_JSON;
    }
}

static void conn_end_dir(conn_t *c, int d)
{
    if (c->dir[d].msg) {
        msg_finish(msg_slot(c->dir[d].msg));
        c->dir[d].msg = 0;
    }
}

typedef struct {
    uint32_t msg;
    uint8_t xflags;
    uint16_t part;
    uint32_t cls;
    char note[SNIFF_NOTE];
    msg_slot_t *head; /* set for the first frame: gets head_seq once stored */
    msg_slot_t *cont; /* set for later frames: gets last_seq */
} track_t;

static bool body_is_json(msg_slot_t *s)
{
    if (strcasestr(s->m.ctype, "json")) return true;
    if (!s->body_sniffed && s->m.raw_len > s->m.hdr_len + (s->m.chunked ? 8 : 0)) {
        s->body_sniffed = true;
        uint32_t p = s->m.hdr_len;
        if (s->m.chunked) { /* skip the first chunk-size line */
            while (p < s->m.raw_len && s->buf[p] != '\n') p++;
            p++;
        }
        while (p < s->m.raw_len && isspace(s->buf[p])) p++;
        if (p < s->m.raw_len && (s->buf[p] == '{' || s->buf[p] == '[') && !s->m.encoding[0]) {
            if (!s->m.ctype[0]) strlcpy(s->m.ctype, "application/json", sizeof(s->m.ctype));
            else if (!strcasestr(s->m.ctype, "json")) strlcat(s->m.ctype, " (JSON)", sizeof(s->m.ctype));
        }
    }
    return strcasestr(s->m.ctype, "json") != nullptr;
}

/* caller holds s_lock. Follows one LAN TCP segment through its connection. */
static void track(const uint8_t *data, int caplen, track_t *out)
{
    pkt_tcp_t t;
    if (!s_conns || !pkt_tcp_parse(data, caplen, &t)) return;
    uint32_t now = now_ms();
    const uint8_t *pl = data + t.poff;
    bool starts = t.pcap > 0 && is_http_start(pl, t.pcap);
    int d = 0;
    conn_t *c = conn_find(t, &d, starts);
    if (!c) return;
    c->last_ms = now;

    if (t.flags & 0x04) { /* RST: everything ends */
        conn_end_dir(c, 0);
        conn_end_dir(c, 1);
        c->used = false;
        return;
    }

    if (t.pcap > 0) {
        auto &dir = c->dir[d];
        msg_slot_t *s = msg_slot(dir.msg);
        if (starts && (!s || s->m.complete || t.seq == dir.next)) {
            conn_end_dir(c, d);
            s = msg_new();
            dir.msg = s->m.id;
            dir.next = t.seq + t.plen;
            msg_append(s, pl, t.pcap);
            s->m.segments = 1;
            msg_parse_headers(s);
            if (!s->m.response) {
                c->req_id = s->m.id;
                char line[sizeof(s->m.method) + sizeof(s->m.path) + 2];
                snprintf(line, sizeof(line), "%s %s", s->m.method, s->m.path);
                strlcpy(c->req_line, line, sizeof(c->req_line));
            } else if (c->req_id) {
                msg_slot_t *rq = msg_slot(c->req_id);
                s->m.req_id = c->req_id;
                if (rq) {
                    strlcpy(s->m.method, rq->m.method, sizeof(s->m.method));
                    strlcpy(s->m.path, rq->m.path, sizeof(s->m.path));
                    if (!s->m.host[0]) strlcpy(s->m.host, rq->m.host, sizeof(s->m.host));
                }
            }
            out->msg = s->m.id;
            out->xflags = SNIFF_X_HEAD;
            out->part = 1;
            out->head = s;
            strlcpy(out->note, c->req_line, sizeof(out->note)); /* the request, or the one it answers */
            if (body_is_json(s)) out->cls |= PKT_C_JSON;
            if (msg_check_done(s)) {
                s->m.complete = true;
                conn_end_dir(c, d);
            }
        } else if (s && !s->m.complete && !s->m.gap) {
            int32_t delta = (int32_t)(t.seq - dir.next);
            if (delta > 0) { /* a segment is missing */
                s->m.gap = true;
                conn_end_dir(c, d);
            } else if (delta + t.plen > 0) {
                int skip = -delta; /* overlap with what we already have (retransmission) */
                if (skip < t.pcap) msg_append(s, pl + skip, t.pcap - skip);
                dir.next = t.seq + t.plen;
                s->m.segments++;
                if (!s->hdr_done) msg_parse_headers(s); /* headers spread over several segments */
                s->last_ms = now;
                out->msg = s->m.id;
                out->xflags = SNIFF_X_CONT;
                out->part = s->m.segments;
                out->cont = s;
                out->cls |= PKT_C_WEB | PKT_C_HTTP | PKT_C_HTTPBODY;
                if (body_is_json(s)) out->cls |= PKT_C_JSON;
                if (s->m.response && c->req_line[0]) strlcpy(out->note, c->req_line, sizeof(out->note));
                else {
                    char line[sizeof(s->m.method) + sizeof(s->m.path) + 2];
                    snprintf(line, sizeof(line), "%s %s", s->m.method, s->m.path);
                    strlcpy(out->note, line, sizeof(out->note));
                }
                if (msg_check_done(s)) {
                    s->m.complete = true;
                    conn_end_dir(c, d);
                }
            }
        }
    }

    if (t.flags & 0x01) { /* FIN: this direction is done */
        conn_end_dir(c, d);
    }
}

/* caller holds s_lock */
static void expire_flows(void)
{
    uint32_t now = now_ms();
    for (int i = 0; i < CONN_N; i++) {
        conn_t &c = s_conns[i];
        if (!c.used) continue;
        for (int d = 0; d < 2; d++) {
            msg_slot_t *s = msg_slot(c.dir[d].msg);
            if (s && now - s->last_ms > MSG_IDLE_MS) conn_end_dir(&c, d);
        }
        if (now - c.last_ms > CONN_IDLE_MS) {
            conn_end_dir(&c, 0);
            conn_end_dir(&c, 1);
            c.used = false;
        }
    }
}

/* ---------------- worker ---------------- */

static void count(uint32_t cls, int len)
{
    s_stats.total++;
    s_stats.bytes += len;
    if (cls & PKT_C_ARP) s_stats.arp++;
    if (cls & PKT_C_ICMP) s_stats.icmp++;
    if (cls & PKT_C_TCP) s_stats.tcp++;
    if (cls & PKT_C_UDP) s_stats.udp++;
    if (cls & PKT_C_DNS) s_stats.dns++;
    if (cls & PKT_C_DHCP) s_stats.dhcp++;
    if (cls & PKT_C_WEB) s_stats.web++;
    if (cls & PKT_C_HTTP) s_stats.http++;
    if (cls & PKT_C_JSON) s_stats.json++;
    if (cls & PKT_C_MGMT) s_stats.mgmt++;
    if (cls & PKT_C_DATA) s_stats.data++;
    if (cls & PKT_C_EAPOL) s_stats.eapol++;
    if (!(cls & (PKT_C_ARP | PKT_C_ICMP | PKT_C_TCP | PKT_C_UDP | PKT_C_MGMT | PKT_C_DATA | PKT_C_EAPOL))) {
        s_stats.other++;
    }
}

static void process(const stage_hdr_t *h, const uint8_t *data, sniff_pkt_t *pk)
{
    bool air = h->src == SNIFF_SRC_AIR;
    uint32_t cls = pkt_classify(data, h->caplen, air);
    track_t tr = {};

    memset(pk, 0, SNIFF_PKT_HDR);
    pk->t_ms = h->t_ms;
    pk->len = h->len;
    pk->caplen = h->caplen;
    pk->src = h->src;
    pk->rssi = h->rssi;
    pk->noise = h->noise;
    pk->channel = h->channel;
    pk->rate = h->rate;
    pk->sig_mode = h->sig_mode;
    pk->mcs = h->mcs;
    pk->cwb = h->cwb;

    {
        Lock l;
        if (!air && (cls & PKT_C_TCP)) track(data, h->caplen, &tr);
        cls |= tr.cls;
        pk->cls = cls;
        pk->msg = tr.msg;
        pk->xflags = tr.xflags;
        pk->part = tr.part;
        strlcpy(pk->note, tr.note, sizeof(pk->note));

        count(cls, h->len);
        if (!(cls & FILTER_MASK[s_filter])) return;
        uint32_t seq = store_put(pk, data);
        if (!seq) return;
        s_stats.stored++;
        if (tr.head) tr.head->m.head_seq = seq;
        if (tr.head || tr.cont) (tr.head ? tr.head : tr.cont)->m.last_seq = seq;
    } /* release s_lock BEFORE the file write */
    /* Append to the live .pcap without holding s_lock: writing a frame to SPIFFS
       (internal flash) or the SD card can block for a long time (SPIFFS GC), and
       must never stall the UI thread's sniffer_get()/sniffer_stats() - that froze
       the whole device and made the Stop button unresponsive. pcap_record() takes
       its own s_pcap_io lock. */
    pcap_record(pk, data);
}

static void worker(void *)
{
    sniff_pkt_t *pk = (sniff_pkt_t *)heap_caps_malloc(sizeof(sniff_pkt_t), MALLOC_CAP_SPIRAM);
    int64_t last_house = 0;
    for (;;) {
        size_t size = 0;
        void *item = xRingbufferReceive(s_stage, &size, pdMS_TO_TICKS(250));
        if (item) {
            const stage_hdr_t *h = (const stage_hdr_t *)item;
            if (size >= sizeof(stage_hdr_t) && pk) process(h, (const uint8_t *)item + sizeof(stage_hdr_t), pk);
            vRingbufferReturnItem(s_stage, item);
        }
        int64_t now = esp_timer_get_time();
        if (now - last_house > 250000) {
            last_house = now;
            size_t internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (!s_lowmem && internal < LOWMEM_PAUSE) {
                s_lowmem = true;
                ESP_LOGW(TAG, "internal RAM low (%u B): pausing capture", (unsigned)internal);
            } else if (s_lowmem && internal > LOWMEM_RESUME) {
                s_lowmem = false;
                ESP_LOGI(TAG, "internal RAM back to %u B: capture resumed", (unsigned)internal);
            }
            Lock l;
            if (s_reset_flows) {
                s_reset_flows = false;
                memset(s_conns, 0, sizeof(conn_t) * CONN_N);
            }
            expire_flows();
        }
    }
}

/* Everything big is allocated on the first start, so an unused sniffer costs nothing. */
static bool alloc_buffers(void)
{
    if (s_worker) return true;
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_stage) s_stage = xRingbufferCreateWithCaps(STAGE_BYTES, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM);
    if (!s_idx) s_idx = (idx_t *)heap_caps_calloc(INDEX_N, sizeof(idx_t), MALLOC_CAP_SPIRAM);
    if (!s_msgs) s_msgs = (msg_slot_t *)heap_caps_calloc(MSG_SLOTS, sizeof(msg_slot_t), MALLOC_CAP_SPIRAM);
    if (!s_conns) s_conns = (conn_t *)heap_caps_calloc(CONN_N, sizeof(conn_t), MALLOC_CAP_SPIRAM);
    if (!s_arena) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
        size_t want = largest > PSRAM_RESERVE + ARENA_MIN ? largest - PSRAM_RESERVE : ARENA_MIN;
        want = std::min<size_t>(want, ARENA_MAX) & ~3u;
        while (!s_arena && want >= ARENA_MIN) {
            s_arena = (uint8_t *)heap_caps_malloc(want, MALLOC_CAP_SPIRAM);
            if (!s_arena) want /= 2;
        }
        s_arena_size = s_arena ? want : 0;
        ESP_LOGI(TAG, "frame store: %u KB in PSRAM", (unsigned)(s_arena_size / 1024));
    }
    if (!s_lock || !s_stage || !s_idx || !s_msgs || !s_conns || !s_arena) {
        ESP_LOGE(TAG, "no memory for the capture buffers");
        return false;
    }
    /* The worker stack stays in INTERNAL RAM on purpose: this task calls
       pcap_record(), which writes the live .pcap to internal-flash SPIFFS when the
       capture target is flash, and a SPIFFS write disables the CPU cache (flash
       auto-suspend is off). A PSRAM stack is unreachable while the cache is off, so
       a PSRAM-stacked task would crash on the first flash write. 6 KB is modest and
       the task is created once and reused. */
    if (xTaskCreatePinnedToCore(worker, "sniffer", 6144, nullptr, 4, &s_worker, 1) != pdPASS) {
        s_worker = nullptr;
        return false;
    }
    return true;
}

/* ---------------- control ---------------- */

void sniffer_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_pcap_io) s_pcap_io = xSemaphoreCreateMutex();
}

bool sniffer_start(sniff_mode_t mode)
{
    if (s_running) sniffer_stop();
    if (!alloc_buffers()) return false;
    s_mode = mode;
    s_reset_flows = true;

    if (mode == SNIFF_MODE_LAN) {
        if (wifi_mgr_state() != WIFI_ST_CONNECTED) return false;
        s_nif = (struct netif *)esp_netif_get_netif_impl(wifi_mgr_netif());
        if (!s_nif) return false;
        s_t0 = esp_timer_get_time();
        s_running = true;
        esp_netif_tcpip_exec(install_hook, nullptr);
    } else {
        if (spectrum_running()) spectrum_stop(); /* both need the promiscuous callback */
        wifi_promiscuous_filter_t f = {};
        f.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA;
        esp_wifi_set_promiscuous_filter(&f);
        esp_wifi_set_promiscuous_rx_cb(promisc_cb);
        s_t0 = esp_timer_get_time();
        s_running = true;
        if (esp_wifi_set_promiscuous(true) != ESP_OK) {
            s_running = false;
            return false;
        }
        if (wifi_mgr_state() != WIFI_ST_CONNECTED) esp_wifi_set_channel(s_channel, WIFI_SECOND_CHAN_NONE);
    }
    ESP_LOGI(TAG, "capture started (%s)", mode == SNIFF_MODE_LAN ? "LAN" : "802.11");
    return true;
}

void sniffer_stop(void)
{
    if (!s_running) return;
    s_running = false;
    if (s_mode == SNIFF_MODE_LAN) {
        esp_netif_tcpip_exec(remove_hook, nullptr);
    } else {
        esp_wifi_set_promiscuous(false);
    }
    /* close any PCAP we're writing so Wireshark gets a sealed trailer */
    sniffer_pcap_stop();
    ESP_LOGI(TAG, "capture stopped");
}

bool sniffer_running(void)
{
    return s_running;
}

sniff_mode_t sniffer_mode(void)
{
    return s_mode;
}

void sniffer_set_filter(sniff_filter_t f)
{
    if (f < SF_COUNT) s_filter = f;
}

sniff_filter_t sniffer_filter(void)
{
    return s_filter;
}

const char *sniffer_filter_name(sniff_filter_t f)
{
    return f < SF_COUNT ? FILTER_NAMES[f] : "?";
}

void sniffer_set_channel(int ch)
{
    if (ch < 1 || ch > 13) ch = 1;
    s_channel = ch;
    if (s_running && s_mode == SNIFF_MODE_AIR && wifi_mgr_state() != WIFI_ST_CONNECTED) {
        esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
    }
}

int sniffer_channel(void)
{
    if (wifi_mgr_state() == WIFI_ST_CONNECTED) {
        uint8_t primary;
        wifi_second_chan_t second;
        if (esp_wifi_get_channel(&primary, &second) == ESP_OK) return primary;
    }
    return s_channel;
}

void sniffer_clear(void)
{
    if (!s_lock) return;
    {
        Lock l;
        s_floor = s_seq;
        s_stats = {};
        s_drops = 0;
    }
    s_reset_flows = true;
    s_t0 = esp_timer_get_time();
}

uint32_t sniffer_last_seq(void)
{
    return s_seq;
}

uint32_t sniffer_first_seq(void)
{
    uint32_t f = std::max(s_oldest, s_floor + 1);
    return f <= s_seq ? f : s_seq + 1;
}

bool sniffer_get(uint32_t seq, sniff_pkt_t *out)
{
    if (!s_arena || !s_lock) return false;
    Lock l;
    if (!store_has(seq)) return false;
    const sniff_pkt_t *r = rec_at(seq);
    if (r->seq != seq) return false;
    memcpy(out, r, SNIFF_PKT_HDR + std::min<int>(r->caplen, SNIFF_CAP));
    return true;
}

void sniffer_stats(sniff_stats_t *out)
{
    if (!s_lock) {
        *out = {};
        return;
    }
    Lock l;
    *out = s_stats;
    out->dropped = s_drops;
    uint32_t n = s_seq >= s_oldest ? s_seq - s_oldest + 1 : 0;
    out->oldest = sniffer_first_seq();
    out->store_kb = s_arena_size / 1024;
    uint32_t avg = s_seq ? (uint32_t)(s_stored_bytes / s_seq) : 0;
    out->capacity = avg ? std::min<uint32_t>(s_arena_size / avg, INDEX_N - 1) : 0;
    if (out->capacity < n) out->capacity = n;
    if (s_stage) {
        size_t free_b = xRingbufferGetCurFreeSize(s_stage);
        out->queue_pct = (uint32_t)(100 - std::min<size_t>(free_b * 100 / STAGE_BYTES, 100));
    }
    out->paused = s_running && s_lowmem;
    out->free_internal = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

bool sniffer_msg_info(uint32_t id, sniff_msg_t *out)
{
    if (!s_lock || !s_msgs) return false;
    Lock l;
    msg_slot_t *s = msg_slot(id);
    if (!s) return false;
    *out = s->m;
    return true;
}

int sniffer_msg_data(uint32_t id, uint8_t *out, int cap)
{
    if (!s_lock || !s_msgs) return -1;
    Lock l;
    msg_slot_t *s = msg_slot(id);
    if (!s) return -1;
    int n = std::min<int>(cap, s->buf ? s->m.raw_len : 0);
    if (n > 0) memcpy(out, s->buf, n);
    return n;
}

uint32_t sniffer_last_msg(void)
{
    return s_msg_seq;
}
