#pragma once

#include <cstdint>

/* Pwnagotchi-style passive handshake harvester (authorized testing only).

   Roams the band in monitor mode, hopping channels 1..13, with the sniffer's EAPOL
   filter on and its PCAP recorder writing every frame to disk. It never transmits -
   it just waits for clients to (re)connect and records the WPA handshakes / PMKIDs
   that fly by, for offline analysis. A little mood face reflects how it is doing. */

enum {
    PWN_SLEEPING, /* idle, nothing caught yet */
    PWN_LOOKING,  /* roaming, watching */
    PWN_HAPPY,    /* has caught something this session */
    PWN_EXCITED,  /* caught one just now */
};

typedef struct {
    bool running;
    uint8_t channel;
    uint32_t eapol;      /* EAPOL frames captured since start */
    uint32_t uptime_s;
    uint64_t pcap_bytes; /* bytes written to the capture file */
    char pcap_path[96];
    int mood;            /* PWN_* */
} wifi_pwn_status_t;

void wifi_pwn_init(void);
bool wifi_pwn_start(void);
void wifi_pwn_stop(void);
bool wifi_pwn_running(void);
void wifi_pwn_status(wifi_pwn_status_t *out);
/* ASCII mood face for the given PWN_* mood. */
const char *wifi_pwn_face(int mood);
