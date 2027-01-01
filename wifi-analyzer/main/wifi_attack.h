#pragma once

#include <cstdint>

#include "esp_wifi.h"

/* Raw 802.11 transmit tools for authorized RF resilience testing only:
   - Deauthentication flood against one BSSID (optionally one client).
   - Beacon spam: broadcasts many fake access points on cycling channels.
   Both take over the radio (promiscuous mode) and stop any STA connection,
   so starting one stops the other and the LAN sniffer. */

#define ATTACK_MAX_BEACONS 48

typedef struct {
    bool running;
    uint32_t frames;   /* frames transmitted so far */
    uint32_t pps;      /* most recent frames-per-second */
    uint8_t channel;   /* current channel */
} attack_status_t;

void wifi_attack_init(void);

/* Deauth one access point. client == nullptr floods the broadcast address. */
bool wifi_attack_deauth_start(const uint8_t bssid[6], uint8_t channel, const uint8_t client[6]);
void wifi_attack_deauth_stop(void);
bool wifi_attack_deauth_running(void);
void wifi_attack_deauth_status(attack_status_t *out);

/* Beacon spam. `count` fake SSIDs (<= ATTACK_MAX_BEACONS) built from `prefix`. */
bool wifi_attack_beacon_start(const char *prefix, int count);
void wifi_attack_beacon_stop(void);
bool wifi_attack_beacon_running(void);
void wifi_attack_beacon_status(attack_status_t *out);
int wifi_attack_beacon_count(void);

/* ---------------- deauth flood across many APs ---------------- */

#define ATTACK_MAX_TARGETS 48

typedef struct {
    uint8_t bssid[6];
    uint8_t channel;
} wifi_deauth_target_t;

/* Deauth every AP in the list, round-robin: hop to each one's channel and blast a
   broadcast deauth/disassoc burst, then move on. Disconnects this board's link. */
bool wifi_attack_deauth_all_start(const wifi_deauth_target_t *targets, int n);
/* Number of APs being flooded (0 = single-target or idle). */
int wifi_attack_deauth_target_count(void);

/* A short deauth/disassoc burst on the CURRENT radio channel that does NOT grab or
   release the radio, so it runs while the sniffer owns monitor mode (handshake
   capture uses this to force a reconnect). `rounds` = frame pairs sent. */
void wifi_attack_deauth_burst(const uint8_t bssid[6], const uint8_t client[6], int rounds);

/* ---------------- probe-request flood ---------------- */

/* Broadcasts directed probe requests for a rotating set of SSIDs (a built-in list
   of common names plus `prefix`, up to `count`), cycling channels 1/6/11. */
bool wifi_attack_probe_start(const char *prefix, int count);
void wifi_attack_probe_stop(void);
bool wifi_attack_probe_running(void);
void wifi_attack_probe_status(attack_status_t *out);

/* ---------------- karma (probe-response lure) ---------------- */

/* Listens for directed probe requests and answers each with a matching beacon +
   probe response, so a client searching for a known SSID sees "its" network here.
   Hops 1/6/11 while listening. Takes over the radio like the other attacks. */
bool wifi_attack_karma_start(void);
void wifi_attack_karma_stop(void);
bool wifi_attack_karma_running(void);
void wifi_attack_karma_status(attack_status_t *out); /* frames = responses sent */
/* Distinct SSIDs seen probed since the karma lure started. */
int wifi_attack_karma_ssids(void);

/* True while any raw-TX attack (deauth / beacon / probe / karma) holds the radio. */
bool wifi_attack_radio_busy(void);
