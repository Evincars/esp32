#pragma once

#include <cstdint>

/* Wi-Fi Channel State Information (CSI) presence / motion sensing.

   While connected, every frame the AP sends us carries a channel estimate per OFDM
   subcarrier. People change the multipath, and with it those estimates. The pipeline:

   1. Steady input: CSI only exists when frames arrive, so a built-in traffic generator
      pings the gateway 10-100 times a second; only frames from the AP are used (other
      stations' frames travel different paths and would just add noise).
   2. Clean-up: the 52 data subcarriers of the L-LTF are taken, each frame's amplitudes
      are normalized by their mean (cancels the receiver's automatic gain jumps) and a
      per-subcarrier median of 3 removes single-frame spikes (Hampel-style outliers).
   3. Calibration: for a few seconds with the room empty/still it learns the baseline
      channel profile and how much both metrics wobble on their own.
   4. Two features (the same idea as Espressif's ESP-CSI radar "jitter" and "wander"):
      - motion   = how much consecutive frames disagree (1 - correlation), averaged
                   over ~0.5 s, scored against the calibrated noise;
      - presence = how far the slowly averaged profile has drifted from the empty-room
                   baseline - a person standing still still bends the multipath.
      Scores are z-scores against the calibration (0..100), compared with a threshold
      set by the sensitivity, with hysteresis and a hold time.
   The vector math runs on the ESP32-S3 SIMD unit through esp-dsp. */

#define CSI_WAVE_LEN 120 /* score history kept for charts (5 per second) */
#define CSI_SC 52        /* L-LTF data subcarriers */
#define CSI_HEAT_LEN 64  /* amplitude rows kept for the heat map */

typedef struct {
    bool running;
    bool connected;      /* CSI needs an associated AP */
    bool calibrating;
    bool calibrated;
    int calib_pct;
    uint32_t packets;    /* CSI frames used */
    uint32_t ignored;    /* frames from other stations, skipped */
    int rate_hz;         /* CSI frames per second, last second */
    int subcarriers;
    int rssi;
    int traffic_hz;      /* generator setting, 0 = off */
    uint32_t pings_sent, pings_ok;
    int motion;          /* 0..100 */
    int presence;        /* 0..100 */
    int threshold;       /* both scores are compared with this */
    bool moving;
    bool present;
    uint32_t last_motion_ms; /* uptime of the last detected movement */
    int8_t wave[CSI_WAVE_LEN];  /* motion score history */
    int8_t pwave[CSI_WAVE_LEN]; /* presence score history */
    int wave_head;       /* next write position (oldest sample) */
    uint8_t amp[CSI_SC]; /* latest normalized amplitudes, 128 = the frame's mean */
    uint8_t heat[CSI_HEAT_LEN][CSI_SC];
    int heat_head;
} csi_status_t;

void wifi_csi_init(void);
bool wifi_csi_start(void);
void wifi_csi_stop(void);
bool wifi_csi_running(void);
void wifi_csi_status(csi_status_t *out);
void wifi_csi_set_sensitivity(int pct); /* 0..100 */
int wifi_csi_sensitivity(void);
/* Pings sent to the gateway per second to keep CSI flowing (0 = off, max 100). */
void wifi_csi_set_traffic(int hz);
int wifi_csi_traffic(void);
/* Re-learns the empty-room baseline (keep still / leave the room for ~8 s). */
void wifi_csi_calibrate(void);
