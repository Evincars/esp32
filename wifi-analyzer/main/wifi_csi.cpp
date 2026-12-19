#include "wifi_csi.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "esp_dsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/ip_addr.h"
#include "ping/ping_sock.h"
#include "wifi_mgr.h"

static const char *TAG = "csi";

#define LLTF_BYTES 128     /* 64 subcarriers x (imag, real) */
#define QUEUE_LEN 48
#define JITTER_WIN 25      /* frames averaged for the motion feature (~0.5 s at 50 Hz) */
#define CALIB_MS 8000
#define CALIB_MIN_FRAMES 120
#define PROFILE_ALPHA 0.04f /* slow profile for the presence feature */
#define HOLD_MS 6000        /* presence stays on this long after the last movement */
#define PUBLISH_MS 200

typedef struct {
    int8_t lltf[LLTF_BYTES];
    int8_t rssi;
} csi_item_t;

static volatile bool s_running;
static volatile int s_sensitivity = 50;
static volatile int s_traffic_hz = 50;
static volatile bool s_calib_request;
static QueueHandle_t s_q;
static TaskHandle_t s_task;
static volatile uint32_t s_ignored;
static uint8_t s_bssid[6];
static volatile bool s_have_bssid;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static csi_status_t *s_pub; /* PSRAM, guarded by s_lock */

/* processing state (CSI task only) */
typedef struct {
    float med_hist[3][CSI_SC]; /* last 3 normalized vectors for the median */
    int nmed;
    float prev[CSI_SC];        /* previous de-spiked vector */
    bool have_prev;
    float jit[JITTER_WIN];
    int njit, jit_pos;
    float jit_sum;
    float profile[CSI_SC];     /* slow average */
    bool have_profile;
    float base[CSI_SC];        /* calibrated empty-room profile */
    /* calibration accumulators */
    bool calibrating, calibrated;
    int64_t calib_t0;
    int calib_frames;
    double base_acc[CSI_SC];
    int base_n;
    double j_sum, j_sq, w_sum, w_sq;
    int j_n, w_n;
    float mu_j, sd_j, mu_w, sd_w;
    bool moving, present;
    int64_t last_motion_us;
} proc_t;

static proc_t *P;

/* ---------------- capture (Wi-Fi task) ---------------- */

static void csi_cb(void *, wifi_csi_info_t *info)
{
    if (!s_running || !info || !info->buf || info->len < LLTF_BYTES || !s_q) return;
    if (s_have_bssid && memcmp(info->mac, s_bssid, 6) != 0) {
        s_ignored = s_ignored + 1;
        return;
    }
    csi_item_t it;
    memcpy(it.lltf, info->buf, LLTF_BYTES);
    it.rssi = info->rx_ctrl.rssi;
    xQueueSend(s_q, &it, 0); /* a full queue just drops a frame */
}

/* ---------------- traffic generator ---------------- */

static esp_ping_handle_t s_ping;
static int s_ping_hz;
static volatile uint32_t s_ping_sent, s_ping_ok;

static void on_ping_ok(esp_ping_handle_t, void *)
{
    s_ping_sent = s_ping_sent + 1;
    s_ping_ok = s_ping_ok + 1;
}

static void on_ping_timeout(esp_ping_handle_t, void *)
{
    s_ping_sent = s_ping_sent + 1;
}

static void traffic_stop(void)
{
    if (!s_ping) return;
    esp_ping_stop(s_ping);
    esp_ping_delete_session(s_ping); /* the ping thread frees it */
    s_ping = nullptr;
    s_ping_hz = 0;
}

/* (re)starts the pinger when the rate or the connection changed */
static void traffic_update(bool connected, uint32_t gw)
{
    int hz = connected ? s_traffic_hz : 0;
    if (hz == s_ping_hz && (s_ping != nullptr) == (hz > 0)) return;
    traffic_stop();
    if (hz <= 0 || !gw) return;
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    ip_addr_set_ip4_u32_val(cfg.target_addr, gw);
    cfg.count = ESP_PING_COUNT_INFINITE;
    cfg.interval_ms = std::max(10, 1000 / hz);
    cfg.timeout_ms = 500;
    cfg.data_size = 16;
    cfg.task_stack_size = 3072;
    cfg.task_prio = 3;
    esp_ping_callbacks_t cbs = {};
    cbs.on_ping_success = on_ping_ok;
    cbs.on_ping_timeout = on_ping_timeout;
    if (esp_ping_new_session(&cfg, &cbs, &s_ping) != ESP_OK) {
        s_ping = nullptr;
        return;
    }
    esp_ping_start(s_ping);
    s_ping_hz = hz;
    ESP_LOGI(TAG, "traffic generator: %d pings/s to the gateway", hz);
}

/* ---------------- processing (CSI task) ---------------- */

/* L-LTF buffer order is subcarrier 0..31, then -32..-1; keep the 52 data carriers */
static int lltf_amplitudes(const int8_t *b, float *amp)
{
    int k = 0;
    for (int sc = 1; sc <= 26; sc++) amp[k++] = sqrtf((float)b[2 * sc] * b[2 * sc] + (float)b[2 * sc + 1] * b[2 * sc + 1]);
    for (int i = 38; i < 64; i++) amp[k++] = sqrtf((float)b[2 * i] * b[2 * i] + (float)b[2 * i + 1] * b[2 * i + 1]);
    return k;
}

static float mean_of(const float *v, int n)
{
    float s = 0;
    for (int i = 0; i < n; i++) s += v[i];
    return n ? s / n : 0;
}

/* Pearson correlation of two vectors (dot products on the SIMD unit) */
static float corr(const float *a, const float *b, int n)
{
    static float da[CSI_SC], db[CSI_SC];
    float ma = mean_of(a, n), mb = mean_of(b, n);
    dsps_addc_f32(a, da, n, -ma, 1, 1);
    dsps_addc_f32(b, db, n, -mb, 1, 1);
    float ab = 0, aa = 0, bb = 0;
    dsps_dotprod_f32(da, db, &ab, n);
    dsps_dotprod_f32(da, da, &aa, n);
    dsps_dotprod_f32(db, db, &bb, n);
    float den = sqrtf(aa * bb);
    return den > 1e-9f ? ab / den : 1.0f;
}

static float median3(float a, float b, float c)
{
    return std::max(std::min(a, b), std::min(std::max(a, b), c));
}

static void begin_calibration(void)
{
    P->calibrating = true;
    P->calib_t0 = esp_timer_get_time();
    P->calib_frames = 0;
    memset(P->base_acc, 0, sizeof(P->base_acc));
    P->base_n = 0;
    P->j_sum = P->j_sq = P->w_sum = P->w_sq = 0;
    P->j_n = P->w_n = 0;
    ESP_LOGI(TAG, "calibrating the empty-room baseline");
}

static void end_calibration(void)
{
    P->calibrating = false;
    if (P->base_n < 10 || P->j_n < 10) return;
    for (int i = 0; i < CSI_SC; i++) P->base[i] = (float)(P->base_acc[i] / P->base_n);
    P->mu_j = (float)(P->j_sum / P->j_n);
    P->sd_j = (float)sqrt(std::max(0.0, P->j_sq / P->j_n - (double)P->mu_j * P->mu_j));
    if (P->w_n >= 10) {
        P->mu_w = (float)(P->w_sum / P->w_n);
        P->sd_w = (float)sqrt(std::max(0.0, P->w_sq / P->w_n - (double)P->mu_w * P->mu_w));
    } else {
        P->mu_w = 0;
        P->sd_w = 0;
    }
    P->calibrated = true;
    memcpy(P->profile, P->base, sizeof(P->profile));
    ESP_LOGI(TAG, "baseline: jitter %.5f +/- %.5f, drift %.5f +/- %.5f", P->mu_j, P->sd_j, P->mu_w, P->sd_w);
}

/* one frame through the pipeline; returns the de-spiked normalized vector in `out` */
static void process_frame(const csi_item_t &it, float *out, int *motion, int *presence)
{
    float amp[CSI_SC];
    int n = lltf_amplitudes(it.lltf, amp);
    float m = mean_of(amp, n);
    if (m < 0.5f) return;
    float inv = 1.0f / m;
    float norm[CSI_SC];
    dsps_mulc_f32(amp, norm, n, inv, 1, 1);

    /* temporal median of 3 per subcarrier */
    memmove(P->med_hist[0], P->med_hist[1], sizeof(P->med_hist[0]) * 2);
    memcpy(P->med_hist[2], norm, sizeof(norm));
    if (P->nmed < 3) P->nmed++;
    for (int i = 0; i < n; i++) {
        out[i] = P->nmed < 3 ? norm[i] : median3(P->med_hist[0][i], P->med_hist[1][i], P->med_hist[2][i]);
    }

    /* motion feature: frame-to-frame disagreement, averaged */
    if (P->have_prev) {
        float j = std::max(0.0f, 1.0f - corr(out, P->prev, n));
        if (P->njit == JITTER_WIN) P->jit_sum -= P->jit[P->jit_pos];
        else P->njit++;
        P->jit[P->jit_pos] = j;
        P->jit_sum += j;
        P->jit_pos = (P->jit_pos + 1) % JITTER_WIN;
    }
    memcpy(P->prev, out, sizeof(float) * n);
    P->have_prev = true;
    float jit = P->njit ? P->jit_sum / P->njit : 0;

    /* presence feature: slow profile vs. the baseline */
    if (!P->have_profile) {
        memcpy(P->profile, out, sizeof(float) * n);
        P->have_profile = true;
    } else {
        for (int i = 0; i < n; i++) P->profile[i] += PROFILE_ALPHA * (out[i] - P->profile[i]);
    }

    if (P->calibrating) {
        int64_t el = esp_timer_get_time() - P->calib_t0;
        P->calib_frames++;
        bool second_half = el > CALIB_MS * 1000 / 2;
        if (!second_half) {
            for (int i = 0; i < n; i++) P->base_acc[i] += out[i];
            P->base_n++;
        } else if (P->base_n) {
            float b[CSI_SC];
            for (int i = 0; i < n; i++) b[i] = (float)(P->base_acc[i] / P->base_n);
            float w = std::max(0.0f, 1.0f - corr(P->profile, b, n));
            P->w_sum += w;
            P->w_sq += (double)w * w;
            P->w_n++;
        }
        if (P->njit == JITTER_WIN) {
            P->j_sum += jit;
            P->j_sq += (double)jit * jit;
            P->j_n++;
        }
        if (el > CALIB_MS * 1000 && P->calib_frames >= CALIB_MIN_FRAMES) end_calibration();
        *motion = 0;
        *presence = 0;
        return;
    }

    if (!P->calibrated) { /* not calibrated yet: a rough absolute scale */
        *motion = (int)std::min(100.0f, jit * 4000.0f);
        *presence = 0;
        return;
    }
    float sdj = std::max({P->sd_j, P->mu_j * 0.15f, 1e-5f});
    float zj = (jit - P->mu_j) / sdj;
    *motion = (int)std::clamp(zj * 12.0f, 0.0f, 100.0f);
    float w = std::max(0.0f, 1.0f - corr(P->profile, P->base, n));
    float sdw = std::max({P->sd_w, P->mu_w * 0.2f, 2e-5f});
    float zw = (w - P->mu_w) / sdw;
    *presence = (int)std::clamp(zw * 8.0f, 0.0f, 100.0f);
}

static void csi_task(void *)
{
    csi_item_t it;
    float vec[CSI_SC];
    int64_t last_pub = 0, rate_t0 = esp_timer_get_time(), last_check = 0;
    uint32_t rate_n = 0;
    int rate_hz = 0, motion = 0, presence = 0, rssi = 0;
    uint32_t used = 0;
    float motion_f = 0, presence_f = 0;

    while (s_running) {
        bool got = xQueueReceive(s_q, &it, pdMS_TO_TICKS(100)) == pdTRUE;
        int64_t now = esp_timer_get_time();

        if (now - last_check > 1000000) { /* connection, BSSID, pinger */
            last_check = now;
            wifi_conn_info_t ci;
            bool conn = wifi_mgr_conn_info(&ci);
            if (conn) {
                memcpy(s_bssid, ci.bssid, 6);
                s_have_bssid = true;
            } else {
                s_have_bssid = false;
            }
            traffic_update(conn, conn ? ci.ip.gw.addr : 0);
        }
        if (s_calib_request) {
            s_calib_request = false;
            begin_calibration();
        }

        if (got) {
            int m = 0, p = 0;
            memset(vec, 0, sizeof(vec));
            process_frame(it, vec, &m, &p);
            used++;
            rate_n++;
            rssi = it.rssi;
            motion_f += 0.25f * (m - motion_f);
            presence_f += 0.1f * (p - presence_f);
            motion = (int)motion_f;
            presence = (int)presence_f;

            int th = 60 - s_sensitivity / 2; /* 50 % -> 35, 100 % -> 10 */
            if (P->calibrated && !P->calibrating) {
                if (!P->moving && motion > th) P->moving = true;
                else if (P->moving && motion < th * 7 / 10) P->moving = false;
                if (P->moving) P->last_motion_us = now;
                P->present = P->moving || presence > th || (P->last_motion_us && now - P->last_motion_us < HOLD_MS * 1000LL);
            } else {
                P->moving = P->present = false;
            }

            /* latest amplitudes for the heat map, 128 = mean */
            taskENTER_CRITICAL(&s_lock);
            for (int i = 0; i < CSI_SC; i++) s_pub->amp[i] = (uint8_t)std::clamp(vec[i] * 128.0f, 0.0f, 255.0f);
            taskEXIT_CRITICAL(&s_lock);
        }
        if (now - rate_t0 >= 1000000) {
            rate_hz = (int)(rate_n * 1000000LL / (now - rate_t0));
            rate_n = 0;
            rate_t0 = now;
        }

        if (now - last_pub >= PUBLISH_MS * 1000) {
            last_pub = now;
            int th = 60 - s_sensitivity / 2;
            int64_t el = P->calibrating ? now - P->calib_t0 : 0;
            taskENTER_CRITICAL(&s_lock);
            csi_status_t &s = *s_pub;
            s.packets = used;
            s.ignored = s_ignored;
            s.rate_hz = rate_hz;
            s.subcarriers = CSI_SC;
            s.rssi = rssi;
            s.traffic_hz = s_ping_hz;
            s.pings_sent = s_ping_sent;
            s.pings_ok = s_ping_ok;
            s.calibrating = P->calibrating;
            s.calibrated = P->calibrated;
            s.calib_pct = P->calibrating ? (int)std::min<int64_t>(99, el / (CALIB_MS * 10)) : (P->calibrated ? 100 : 0);
            s.motion = motion;
            s.presence = presence;
            s.threshold = th;
            s.moving = P->moving;
            s.present = P->present;
            s.last_motion_ms = (uint32_t)(P->last_motion_us / 1000);
            s.wave[s.wave_head] = (int8_t)motion;
            s.pwave[s.wave_head] = (int8_t)presence;
            s.wave_head = (s.wave_head + 1) % CSI_WAVE_LEN;
            memcpy(s.heat[s.heat_head], s.amp, CSI_SC);
            s.heat_head = (s.heat_head + 1) % CSI_HEAT_LEN;
            taskEXIT_CRITICAL(&s_lock);
        }
    }
    traffic_stop();
    s_task = nullptr;
    vTaskDelete(nullptr);
}

/* ---------------- control ---------------- */

bool wifi_csi_start(void)
{
    if (s_running) return true;
    if (s_task) return false; /* the previous run is still shutting down */
    if (!s_pub) s_pub = (csi_status_t *)heap_caps_calloc(1, sizeof(csi_status_t), MALLOC_CAP_SPIRAM);
    if (!P) P = (proc_t *)heap_caps_calloc(1, sizeof(proc_t), MALLOC_CAP_SPIRAM);
    if (!s_q) s_q = xQueueCreateWithCaps(QUEUE_LEN, sizeof(csi_item_t), MALLOC_CAP_SPIRAM);
    if (!s_pub || !P || !s_q) return false;
    xQueueReset(s_q);

    taskENTER_CRITICAL(&s_lock);
    memset(s_pub, 0, sizeof(*s_pub));
    taskEXIT_CRITICAL(&s_lock);
    memset(P, 0, sizeof(*P));
    s_ignored = 0;
    s_ping_sent = 0;
    s_ping_ok = 0;
    s_have_bssid = false;
    s_calib_request = true; /* learn the baseline right away */

    wifi_csi_config_t cfg = {};
    cfg.lltf_en = true;
    cfg.htltf_en = false;
    cfg.stbc_htltf2_en = false;
    cfg.ltf_merge_en = false;
    cfg.channel_filter_en = false;
    cfg.manu_scale = false;
    if (esp_wifi_set_csi_config(&cfg) != ESP_OK) return false;
    if (esp_wifi_set_csi_rx_cb(csi_cb, nullptr) != ESP_OK) return false;
    s_running = true;
    if (xTaskCreatePinnedToCore(csi_task, "csi", 4096, nullptr, 4, &s_task, 1) != pdPASS) {
        s_running = false;
        return false;
    }
    if (esp_wifi_set_csi(true) != ESP_OK) {
        s_running = false;
        return false;
    }
    ESP_LOGI(TAG, "CSI sensing started");
    return true;
}

void wifi_csi_stop(void)
{
    if (!s_running) return;
    esp_wifi_set_csi(false);
    s_running = false; /* the task stops the pinger and exits */
    ESP_LOGI(TAG, "CSI sensing stopped");
}

bool wifi_csi_running(void)
{
    return s_running;
}

void wifi_csi_status(csi_status_t *out)
{
    if (!s_pub) {
        memset(out, 0, sizeof(*out));
    } else {
        taskENTER_CRITICAL(&s_lock);
        *out = *s_pub;
        taskEXIT_CRITICAL(&s_lock);
    }
    out->running = s_running;
    out->connected = wifi_mgr_state() == WIFI_ST_CONNECTED;
    if (!s_running) out->traffic_hz = 0;
}

void wifi_csi_set_sensitivity(int pct)
{
    s_sensitivity = std::clamp(pct, 0, 100);
}

int wifi_csi_sensitivity(void)
{
    return s_sensitivity;
}

void wifi_csi_set_traffic(int hz)
{
    s_traffic_hz = std::clamp(hz, 0, 100);
}

int wifi_csi_traffic(void)
{
    return s_traffic_hz;
}

void wifi_csi_calibrate(void)
{
    s_calib_request = true;
}

void wifi_csi_init(void) {}
