#pragma once

#include <cstdint>

/* WPA handshake / PMKID capture (authorized testing only).

   Orchestrates the existing pieces rather than adding a second monitor path:
   the sniffer runs in Air (monitor) mode locked to the target's channel with the
   EAPOL filter on, its PCAP recorder writes every frame to disk, and - when asked -
   a gentle periodic deauth burst knocks clients off so they re-handshake. The
   resulting .pcap holds the 4-way handshake and any PMKID for offline analysis
   (e.g. hcxpcapngtool + hashcat). */

typedef struct {
    bool running;
    bool auto_deauth;
    uint8_t channel;
    uint8_t bssid[6];
    char ssid[33];
    uint32_t eapol;      /* EAPOL frames captured since start */
    uint32_t bursts;     /* deauth bursts fired */
    uint64_t pcap_bytes; /* bytes written to the capture file */
    char pcap_path[96];  /* full path of the open .pcap */
} wifi_hs_status_t;

void wifi_hs_init(void);
/* channel 1..14; auto_deauth fires a broadcast deauth burst at the AP every few
   seconds to speed up handshakes. Returns false if a raw-TX attack holds the radio
   or the sniffer could not start. */
bool wifi_hs_start(const uint8_t bssid[6], const char *ssid, uint8_t channel, bool auto_deauth);
void wifi_hs_stop(void);
bool wifi_hs_running(void);
void wifi_hs_status(wifi_hs_status_t *out);
