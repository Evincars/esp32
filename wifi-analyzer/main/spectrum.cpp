#include "spectrum.h"

#include <algorithm>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "repeater.h"
#include "rogue_ap.h"
#include "sniffer.h"
#include "wifi_mgr.h"
#include "esp_attr.h"

static const char *TAG = "spectrum";

#define HOP_DWELL_MS 90   /* direct hopping: listen this long per channel */
#define SCAN_DWELL_MS 110 /* background scan: passive time per channel */
#define MAX_BSS 12        /* distinct beaconing APs counted per channel */

/* per-channel accumulators, filled by the promiscuous callback (Wi-Fi task) */
typedef struct {
    uint32_t frames, bad, bytes;
    uint32_t air_us;
    int32_t rssi_sum, noise_sum;
    uint32_t noise_n;
    int8_t rssi_max;
    uint8_t nbss;
    uint8_t bss[MAX_BSS][3]; /* low half of the BSSID is enough to tell APs apart */
} acc_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static acc_t s_acc[SPEC_CH];
static SemaphoreHandle_t s_pub_lock;
static spec_status_t *s_pub; /* in PSRAM */
static volatile bool s_run;
static TaskHandle_t s_task;

/* Rough on-air time of one frame: preamble + payload at the frame's rate. */
static uint32_t frame_us(int len, const wifi_pkt_rx_ctrl_t &rx)
{
    float mbps;
    int pre;
    if (rx.sig_mode == 0) {
        switch (rx.rate) {
        case 0x00: mbps = 1; pre = 192; break;
        case 0x01: mbps = 2; pre = 192; break;
        case 0x02: mbps = 5.5f; pre = 192; break;
        case 0x03: mbps = 11; pre = 192; break;
        case 0x05: mbps = 2; pre = 96; break;
        case 0x06: mbps = 5.5f; pre = 96; break;
        case 0x07: mbps = 11; pre = 96; break;
        case 0x08: mbps = 48; pre = 20; break;
        case 0x09: mbps = 24; pre = 20; break;
        case 0x0A: mbps = 12; pre = 20; break;
        case 0x0B: mbps = 6; pre = 20; break;
        case 0x0C: mbps = 54; pre = 20; break;
        case 0x0D: mbps = 36; pre = 20; break;
        case 0x0E: mbps = 18; pre = 20; break;
        case 0x0F: mbps = 9; pre = 20; break;
        default: mbps = 6; pre = 20; break;
        }
    } else {
        static const float R[8] = {6.5f, 13, 19.5f, 26, 39, 52, 58.5f, 65};
        int streams = rx.mcs / 8 + 1;
        mbps = R[rx.mcs % 8] * streams * (rx.cwb ? 2.08f : 1.0f);
        pre = 36;
    }
    return pre + (uint32_t)(len * 8 / mbps) + 16; /* + SIFS-ish gap */
}

static void promisc_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
    if (!s_run) return;
    auto *pkt = (const wifi_promiscuous_pkt_t *)buf;
    const wifi_pkt_rx_ctrl_t &rx = pkt->rx_ctrl;
    int ch = rx.channel;
    if (ch < 1 || ch > SPEC_CH) return;
    int len = rx.sig_len;
    bool bad = rx.rx_state != 0;
    const uint8_t *p = pkt->payload;
    bool beacon = !bad && type == WIFI_PKT_MGMT && len >= 24 && p[0] == 0x80;
    uint32_t air = frame_us(len, rx);

    taskENTER_CRITICAL(&s_mux);
    acc_t &a = s_acc[ch - 1];
    a.frames++;
    a.bytes += len;
    a.air_us += air;
    if (bad) {
        a.bad++;
    } else {
        a.rssi_sum += rx.rssi;
        if (rx.rssi > a.rssi_max) a.rssi_max = rx.rssi;
    }
    if (rx.noise_floor) {
        a.noise_sum += rx.noise_floor;
        a.noise_n++;
    }
    if (beacon && a.nbss < MAX_BSS) {
        const uint8_t *b = p + 16 + 3;
        bool seen = false;
        for (int i = 0; i < a.nbss && !seen; i++) seen = !memcmp(a.bss[i], b, 3);
        if (!seen) memcpy(a.bss[a.nbss++], b, 3);
    }
    taskEXIT_CRITICAL(&s_mux);
}

static void reset_acc(int ch_index)
{
    acc_t &a = s_acc[ch_index];
    memset(&a, 0, sizeof(a));
    a.rssi_max = -128;
}

/* turns one channel's accumulators into the published figures */
static void finish_channel(int i, uint32_t dwell_ms, spec_ch_t *out)
{
    acc_t a;
    taskENTER_CRITICAL(&s_mux);
    a = s_acc[i];
    reset_acc(i);
    taskEXIT_CRITICAL(&s_mux);

    spec_ch_t c = {};
    c.frames = a.frames;
    c.bad = a.bad;
    c.bytes = a.bytes;
    c.dwell_ms = (uint16_t)std::min<uint32_t>(dwell_ms, 65535);
    c.rssi_max = a.rssi_max;
    uint32_t good = a.frames - a.bad;
    c.rssi_avg = good ? (int8_t)(a.rssi_sum / (int32_t)good) : -128;
    c.noise = a.noise_n ? (int8_t)(a.noise_sum / (int32_t)a.noise_n) : 0;
    c.busy = dwell_ms ? (uint8_t)std::min<uint32_t>(a.air_us / 10 / dwell_ms, 100) : 0;
    c.aps = a.nbss;
    /* corrupted share of what was heard, plus how far the noise floor sits above a
       quiet -96 dBm; either alone can flag a non-Wi-Fi emitter */
    int bad_pct = a.frames >= 4 ? (int)(a.bad * 100 / a.frames) : 0;
    int rise = c.noise ? std::max(0, c.noise + 96) : 0;
    c.interf = (uint8_t)std::min(100, bad_pct * 3 / 2 + rise * 6);
    *out = c;
}

static void publish(const spec_ch_t *chs, uint32_t sweep_ms, bool scan_mode, int home)
{
    xSemaphoreTake(s_pub_lock, portMAX_DELAY);
    spec_status_t &s = *s_pub;
    memcpy(s.ch, chs, sizeof(s.ch));
    s.sweeps++;
    s.sweep_ms = sweep_ms;
    s.scan_mode = scan_mode;
    s.home_ch = home;
    int row = s.head;
    for (int i = 0; i < SPEC_CH; i++) {
        s.busy_hist[row][i] = chs[i].busy;
        s.rssi_hist[row][i] = chs[i].rssi_max;
        s.interf_hist[row][i] = chs[i].interf;
        s.peak[i] = std::max<int>(chs[i].busy, s.peak[i] > 2 ? s.peak[i] - 2 : 0);
    }
    s.head = (s.head + 1) % SPEC_HIST;
    if (s.nhist < SPEC_HIST) s.nhist++;
    xSemaphoreGive(s_pub_lock);
}

/* fills in the strongest AP per channel from the scan results (always available,
   even where the scan let no other frames through to the callback) */
static void merge_scan_results(spec_ch_t *chs)
{
    static EXT_RAM_BSS_ATTR wifi_ap_record_t aps[WIFI_MAX_APS];
    int n = wifi_mgr_get_aps(aps, WIFI_MAX_APS);
    uint8_t cnt[SPEC_CH] = {};
    for (int i = 0; i < n; i++) {
        int ch = aps[i].primary;
        if (ch < 1 || ch > SPEC_CH) continue;
        spec_ch_t &c = chs[ch - 1];
        if (aps[i].rssi > c.rssi_max) c.rssi_max = aps[i].rssi;
        cnt[ch - 1]++;
    }
    for (int i = 0; i < SPEC_CH; i++) chs[i].aps = std::max(chs[i].aps, cnt[i]);
}

static bool may_hop(void)
{
    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&mode);
    wifi_state_t st = wifi_mgr_state();
    return mode == WIFI_MODE_STA && (st == WIFI_ST_IDLE || st == WIFI_ST_FAILED) && !repeater_running() &&
           !rogue_ap_running();
}

static void sweep_task(void *)
{
    spec_ch_t chs[SPEC_CH];
    while (s_run) {
        int64_t t0 = esp_timer_get_time();
        if (may_hop()) {
            for (int i = 0; i < SPEC_CH && s_run; i++) {
                if (esp_wifi_set_channel(i + 1, WIFI_SECOND_CHAN_NONE) != ESP_OK) break;
                taskENTER_CRITICAL(&s_mux);
                reset_acc(i);
                taskEXIT_CRITICAL(&s_mux);
                int64_t c0 = esp_timer_get_time();
                vTaskDelay(pdMS_TO_TICKS(HOP_DWELL_MS));
                finish_channel(i, (uint32_t)((esp_timer_get_time() - c0) / 1000), &chs[i]);
            }
            if (s_run) publish(chs, (uint32_t)((esp_timer_get_time() - t0) / 1000), false, 0);
            continue;
        }

        /* scan mode: one listen-only scan is one sweep */
        uint8_t home = 0;
        wifi_second_chan_t sec;
        if (wifi_mgr_state() == WIFI_ST_CONNECTED) esp_wifi_get_channel(&home, &sec);
        uint32_t gen = wifi_mgr_scan_gen();
        for (int i = 0; i < SPEC_CH; i++) {
            taskENTER_CRITICAL(&s_mux);
            reset_acc(i);
            taskEXIT_CRITICAL(&s_mux);
        }
        t0 = esp_timer_get_time();
        if (!wifi_mgr_scan_passive(SCAN_DWELL_MS)) {
            vTaskDelay(pdMS_TO_TICKS(300)); /* someone else is scanning or connecting */
            continue;
        }
        while (s_run && wifi_mgr_scan_gen() == gen && esp_timer_get_time() - t0 < 6000000) vTaskDelay(pdMS_TO_TICKS(40));
        if (!s_run) break;
        uint32_t sweep_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
        uint32_t foreign = SCAN_DWELL_MS * (SPEC_CH - (home ? 1 : 0));
        for (int i = 0; i < SPEC_CH; i++) {
            uint32_t dwell = (home && i + 1 == home) ? (sweep_ms > foreign ? sweep_ms - foreign : SCAN_DWELL_MS) : SCAN_DWELL_MS;
            finish_channel(i, dwell, &chs[i]);
        }
        merge_scan_results(chs);
        publish(chs, sweep_ms, true, home);
    }
    s_task = nullptr;
    vTaskDelete(nullptr);
}

bool spectrum_start(void)
{
    if (s_run) return true;
    if (!s_pub_lock) s_pub_lock = xSemaphoreCreateMutex();
    if (!s_pub) s_pub = (spec_status_t *)heap_caps_calloc(1, sizeof(spec_status_t), MALLOC_CAP_SPIRAM);
    if (!s_pub_lock || !s_pub) return false;
    if (s_task) return false; /* previous sweep still winding down */
    if (sniffer_running() && sniffer_mode() == SNIFF_MODE_AIR) sniffer_stop(); /* one promiscuous user at a time */

    xSemaphoreTake(s_pub_lock, portMAX_DELAY);
    memset(s_pub, 0, sizeof(*s_pub));
    xSemaphoreGive(s_pub_lock);
    for (int i = 0; i < SPEC_CH; i++) reset_acc(i);

    wifi_promiscuous_filter_t f = {};
    f.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA | WIFI_PROMIS_FILTER_MASK_CTRL |
                    WIFI_PROMIS_FILTER_MASK_FCSFAIL;
    esp_wifi_set_promiscuous_filter(&f);
    wifi_promiscuous_filter_t cf = {};
    cf.filter_mask = WIFI_PROMIS_CTRL_FILTER_MASK_ALL;
    esp_wifi_set_promiscuous_ctrl_filter(&cf);
    esp_wifi_set_promiscuous_rx_cb(promisc_cb);
    s_run = true;
    if (esp_wifi_set_promiscuous(true) != ESP_OK) {
        s_run = false;
        return false;
    }
    if (xTaskCreatePinnedToCore(sweep_task, "spectrum", 4096, nullptr, 3, &s_task, 0) != pdPASS) {
        s_run = false;
        esp_wifi_set_promiscuous(false);
        return false;
    }
    ESP_LOGI(TAG, "spectrum sweep started");
    return true;
}

void spectrum_stop(void)
{
    if (!s_run) return;
    s_run = false;
    esp_wifi_set_promiscuous(false);
    ESP_LOGI(TAG, "spectrum sweep stopped");
}

bool spectrum_running(void)
{
    return s_run;
}

void spectrum_status(spec_status_t *out)
{
    if (!s_pub) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_pub_lock, portMAX_DELAY);
    *out = *s_pub;
    xSemaphoreGive(s_pub_lock);
    out->running = s_run;
}
