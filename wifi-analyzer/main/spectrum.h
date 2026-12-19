#pragma once

#include <cstdint>

/* 2.4 GHz activity analyzer. The radio listens in promiscuous mode while it steps
   through channels 1..13 and measures, per channel: how many frames it heard, how
   much airtime they used, their signal strength, the receiver's noise floor and how
   many frames arrived corrupted (bad FCS).

   The ESP32 can only demodulate Wi-Fi, so other 2.4 GHz emitters (microwave ovens,
   wireless mice/keyboards, analog video links, drones' RC links, Bluetooth) show up
   indirectly: as a raised noise floor and a burst of corrupted frames on the channels
   they cover - the "interference" figure.

   Not connected: the analyzer hops channels itself (fast sweeps). Connected: it uses
   listen-only background scans, which hop away from the AP's channel for a moment and
   come back, so the station (and the web dashboard) stays online. */

#define SPEC_CH 13
#define SPEC_HIST 64 /* sweeps kept for the waterfall */

typedef struct {
    uint32_t frames;  /* heard during the last sweep */
    uint32_t bad;     /* ... of which had a bad FCS */
    uint32_t bytes;
    uint16_t dwell_ms; /* time spent listening on it */
    int8_t rssi_max;  /* strongest frame, -128 = nothing heard */
    int8_t rssi_avg;
    int8_t noise;     /* average noise floor, 0 = unknown */
    uint8_t busy;     /* estimated airtime use, 0..100 % */
    uint8_t aps;      /* access points beaconing on it */
    uint8_t interf;   /* 0..100: noise-floor rise + corrupted frames */
} spec_ch_t;

typedef struct {
    bool running;
    bool scan_mode;   /* background scans (station connected) instead of direct hopping */
    uint32_t sweeps;
    uint32_t sweep_ms; /* duration of the last sweep */
    int home_ch;      /* AP channel in scan mode, 0 = none */
    spec_ch_t ch[SPEC_CH];
    uint8_t peak[SPEC_CH]; /* airtime peak hold, decays slowly */
    int nhist;        /* waterfall rows filled, newest at (head - 1) */
    int head;
    uint8_t busy_hist[SPEC_HIST][SPEC_CH];
    int8_t rssi_hist[SPEC_HIST][SPEC_CH];
    uint8_t interf_hist[SPEC_HIST][SPEC_CH];
} spec_status_t;

bool spectrum_start(void);
void spectrum_stop(void);
bool spectrum_running(void);
void spectrum_status(spec_status_t *out);
