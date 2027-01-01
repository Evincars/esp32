#include "wifi_pwn.h"

#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sniffer.h"
#include "wifi_attack.h"

static const char *TAG = "pwn";

static struct {
    bool running;
    bool started_sniffer;
    TaskHandle_t task;
    uint8_t channel;
    uint32_t eapol_base;
    int64_t start_us;
    int64_t last_catch_us;
    uint32_t last_eapol;
} S;

static const char *FACES[] = {"(-_-) zzz", "(o_o) ...", "(^_^)", "(O_O)!"};

const char *wifi_pwn_face(int mood)
{
    if (mood < 0 || mood >= (int)(sizeof(FACES) / sizeof(FACES[0]))) mood = PWN_LOOKING;
    return FACES[mood];
}

/* Roams the 2.4 GHz band; the sniffer (Air mode) + its PCAP recorder do the actual
   capture. Passive: this task only moves the monitor channel along. */
static void pwn_task(void *)
{
    static const uint8_t CH[] = {1, 6, 11, 2, 7, 3, 8, 4, 9, 5, 10, 12, 13};
    int ci = 0;
    while (S.running) {
        uint8_t ch = CH[ci];
        sniffer_set_channel(ch);
        S.channel = ch;
        ci = (ci + 1) % (int)sizeof(CH);

        sniff_stats_t st;
        sniffer_stats(&st);
        if (st.eapol > S.last_eapol) {
            S.last_eapol = st.eapol;
            S.last_catch_us = esp_timer_get_time();
        }
        for (int i = 0; i < 30 && S.running; i++) vTaskDelay(pdMS_TO_TICKS(100)); /* ~3 s dwell */
    }
    S.task = nullptr;
    vTaskDelete(nullptr);
}

bool wifi_pwn_start(void)
{
    if (S.running) return false;
    if (wifi_attack_radio_busy()) return false; /* a raw-TX attack owns the radio */

    bool started_sniffer = false;
    if (sniffer_running() && sniffer_mode() != SNIFF_MODE_AIR) sniffer_stop();
    if (!sniffer_running()) {
        if (!sniffer_start(SNIFF_MODE_AIR)) return false;
        started_sniffer = true;
    }

    memset(&S, 0, sizeof(S));
    S.started_sniffer = started_sniffer;
    S.start_us = esp_timer_get_time();
    S.last_catch_us = 0;

    sniffer_set_filter(SF_EAPOL);
    sniff_stats_t st;
    sniffer_stats(&st);
    S.eapol_base = st.eapol;
    S.last_eapol = st.eapol;

    sniffer_pcap_start();

    S.running = true;
    if (xTaskCreatePinnedToCore(pwn_task, "pwn", 3072, nullptr, 4, &S.task, 0) != pdPASS) {
        S.running = false;
        sniffer_pcap_stop();
        if (started_sniffer) sniffer_stop();
        return false;
    }
    ESP_LOGW(TAG, "pwnagotchi-style harvest running");
    return true;
}

void wifi_pwn_stop(void)
{
    if (!S.running) return;
    S.running = false;
    while (S.task) vTaskDelay(pdMS_TO_TICKS(10));
    sniffer_pcap_stop();
    if (S.started_sniffer) sniffer_stop();
    S.started_sniffer = false;
}

bool wifi_pwn_running(void) { return S.running; }

void wifi_pwn_status(wifi_pwn_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->running = S.running;
    out->channel = S.channel;

    sniff_stats_t st;
    sniffer_stats(&st);
    uint32_t caught = st.eapol >= S.eapol_base ? st.eapol - S.eapol_base : st.eapol;
    out->eapol = caught;

    if (S.running) out->uptime_s = (uint32_t)((esp_timer_get_time() - S.start_us) / 1000000);

    int64_t now = esp_timer_get_time();
    if (!S.running) out->mood = PWN_SLEEPING;
    else if (S.last_catch_us && now - S.last_catch_us < 5000000) out->mood = PWN_EXCITED;
    else if (caught > 0) out->mood = PWN_HAPPY;
    else out->mood = PWN_LOOKING;

    pcap_state_t ps;
    sniffer_pcap_state(&ps);
    out->pcap_bytes = ps.bytes;
    strlcpy(out->pcap_path, ps.path, sizeof(out->pcap_path));
}

void wifi_pwn_init(void) {}
