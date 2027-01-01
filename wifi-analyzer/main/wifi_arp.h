#pragma once

#include <cstddef>
#include <cstdint>

/* ARP cache poisoning / MITM positioning (authorized testing only).

   Requires the station to be associated with a network (an IP on the LAN).
   It repeatedly injects forged ARP replies over the associated data link:
     - to the victim, claiming the gateway's IP is at this device's MAC;
     - (two-way) to the gateway, claiming the victim's IP is at this device's MAC.
   The victim's upstream traffic is then steered to this device. No IP
   forwarding is configured, so while active the victim's internet is
   redirected here and effectively cut (a MITM foothold / disruption); pair it
   with the sniffer to observe. On stop it heals both caches with the real
   MAC/IP bindings so the LAN recovers cleanly. */

typedef struct {
    bool running;
    bool two_way;          /* also poison the gateway (full MITM vs victim-only) */
    uint32_t victim_ip;    /* network byte order, as esp_ip4_addr_t */
    uint8_t victim_mac[6];
    uint32_t gateway_ip;
    uint8_t gateway_mac[6];
    uint8_t self_mac[6];
    uint32_t packets;      /* forged ARP replies sent since start */
    uint32_t interval_ms;
} wifi_arp_status_t;

void wifi_arp_init(void);
/* victim_ip in network byte order (esp_ip4_addr_t layout). If victim_mac is all
   zero it is resolved from the lwIP ARP cache. The gateway IP/MAC are taken from
   the current connection. Returns false if not connected, the gateway or victim
   MAC cannot be resolved, or already running. */
bool wifi_arp_start(uint32_t victim_ip, const uint8_t victim_mac[6], bool two_way);
void wifi_arp_stop(void);
bool wifi_arp_running(void);
void wifi_arp_status(wifi_arp_status_t *out);
