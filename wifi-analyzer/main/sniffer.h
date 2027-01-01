#pragma once

#include <cstddef>
#include <cstdint>

/* Packet capture with two sources:
   - LAN: every Ethernet frame the Wi-Fi station sends or receives (unicast to this board
     plus the LAN's broadcast/multicast: ARP, DHCP, mDNS, SSDP...), fully decodable.
   - Air: raw 802.11 management + data frames in monitor mode on one channel. Data of
     other stations is encrypted on WPA networks, so it decodes up to the 802.11 header.

   The capture hooks only copy each frame into a staging queue in PSRAM; a worker task
   classifies it, follows TCP streams (to reassemble whole HTTP messages that span many
   segments) and files it into a large PSRAM store. That keeps the Wi-Fi and lwIP tasks
   fast and the internal RAM untouched however much traffic is captured. */

#define SNIFF_CAP 1600 /* bytes kept per frame: every Ethernet frame fits whole */
#define SNIFF_NOTE 64

typedef enum {
    SNIFF_MODE_LAN,
    SNIFF_MODE_AIR,
} sniff_mode_t;

typedef enum {
    SNIFF_SRC_RX,  /* LAN, received */
    SNIFF_SRC_TX,  /* LAN, sent by this board */
    SNIFF_SRC_AIR, /* 802.11 frame from monitor mode */
} sniff_src_t;

typedef enum {
    SF_ALL,
    SF_ARP,
    SF_ICMP,
    SF_TCP,
    SF_TCPDATA, /* TCP with payload: hides bare ACK/SYN/FIN segments */
    SF_UDP,
    SF_DNS,
    SF_DHCP,
    SF_WEB,      /* HTTP + TLS + QUIC */
    SF_HTTP,     /* cleartext HTTP: message starts and their continuation segments */
    SF_HTTPBODY, /* HTTP messages carrying a body (drops "200 OK" with no data, GETs...) */
    SF_JSON,     /* HTTP messages with a JSON body */
    SF_MGMT,
    SF_EAPOL,
    SF_COUNT,
} sniff_filter_t;

/* sniff_pkt_t.xflags */
enum {
    SNIFF_X_HEAD = 1 << 0, /* first frame of a reassembled HTTP message */
    SNIFF_X_CONT = 1 << 1, /* a later segment of one */
};

typedef struct {
    uint32_t seq;
    uint32_t t_ms; /* since capture start */
    uint16_t len;  /* original frame length */
    uint16_t caplen;
    uint8_t src;   /* sniff_src_t */
    int8_t rssi;
    int8_t noise;
    uint8_t channel;
    uint8_t rate, sig_mode, mcs, cwb;
    uint8_t xflags;      /* SNIFF_X_* */
    uint8_t reserved;
    uint16_t part;       /* segment number inside its HTTP message (1 = head) */
    uint32_t cls;        /* PKT_C_* class bits, including what the stream tracker learned */
    uint32_t msg;        /* reassembled HTTP message id, 0 = none */
    char note[SNIFF_NOTE]; /* e.g. the request path a response answers */
    uint8_t data[SNIFF_CAP];
} sniff_pkt_t;

#define SNIFF_PKT_HDR offsetof(sniff_pkt_t, data)

/* PCAP recording state surfaced to the UI and web */
typedef struct {
    bool recording;      /* writing to disk right now */
    uint64_t bytes;      /* bytes written since start */
    uint32_t frames;     /* frames written since start */
    uint32_t dropped;    /* frames skipped because the card was busy with an upload/download */
    char path[96];       /* full /sdcard/... path of the open file */
    char last_err[64];   /* last write error, "" if none */
} pcap_state_t;

/* Start recording every captured frame to a .pcap file on the SD card
   or the internal flash, see g_settings.capture_target (needs
   the sniffer to be running, or it starts the next time it is). Link type
   follows the current sniffer mode: Ethernet for LAN, 802.11 for Air.
   The path is composed as <drive>/captures/YYYYMMDD-HHMMSS-<mode>.pcap. */
bool sniffer_pcap_start(void);
void sniffer_pcap_stop(void);
void sniffer_pcap_state(pcap_state_t *out);

typedef struct {
    uint32_t total;   /* everything seen, before the filter */
    uint32_t stored;  /* frames that passed the filter */
    uint32_t dropped; /* lost: the staging queue was full or memory ran low */
    uint64_t bytes;
    uint32_t arp, icmp, tcp, udp, dns, dhcp, web, http, json, mgmt, data, eapol, other;
    uint32_t msgs;     /* HTTP messages reassembled */
    uint32_t capacity; /* frames the store can hold (approx., at the current mix) */
    uint32_t oldest;   /* oldest frame still stored */
    uint32_t store_kb; /* size of the frame store */
    uint32_t queue_pct; /* staging queue fill, 0..100 */
    bool paused;       /* capture auto-paused: internal RAM fell too low (FTP/web pressure) */
    uint32_t free_internal; /* internal 8-bit RAM free right now, bytes */
} sniff_stats_t;

/* One HTTP request or response, reassembled from its TCP segments. */
typedef struct {
    uint32_t id;
    uint32_t head_seq;   /* frame with the start line (0 if it was filtered out) */
    uint32_t last_seq;
    uint32_t req_id;     /* for a response: the request it answers (0 = unknown) */
    bool response;
    bool complete;       /* the whole message was seen */
    bool truncated;      /* hit the per-message size limit */
    bool gap;            /* a segment was missed, the rest is not reassembled */
    uint16_t status;     /* response status code */
    uint16_t segments;
    char method[10];
    char path[96];       /* request target; copied into the response */
    char host[48];
    char ctype[48];
    char encoding[16];   /* Content-Encoding */
    uint32_t hdr_len;    /* bytes up to and including the blank line */
    uint32_t raw_len;    /* bytes stored (headers + body as sent, chunked framing included) */
    int32_t content_length; /* -1 = not given */
    bool chunked;
    uint32_t t_ms;
} sniff_msg_t;

void sniffer_init(void);
bool sniffer_start(sniff_mode_t mode);
void sniffer_stop(void);
bool sniffer_running(void);
sniff_mode_t sniffer_mode(void);

void sniffer_set_filter(sniff_filter_t f);
sniff_filter_t sniffer_filter(void);
const char *sniffer_filter_name(sniff_filter_t f);

/* Monitor-mode channel; only changeable while not connected to an AP. */
void sniffer_set_channel(int ch);
int sniffer_channel(void);

void sniffer_clear(void);
/* Sequence number of the newest stored frame (0 = none yet). */
uint32_t sniffer_last_seq(void);
/* Oldest frame still in the store. */
uint32_t sniffer_first_seq(void);
/* Copies a stored frame (header + caplen bytes); false once it has been overwritten. */
bool sniffer_get(uint32_t seq, sniff_pkt_t *out);
void sniffer_stats(sniff_stats_t *out);

/* Reassembled HTTP messages. sniffer_msg_info copies the metadata; sniffer_msg_data
   copies up to `cap` raw bytes (headers + body as on the wire) and returns how many. */
bool sniffer_msg_info(uint32_t id, sniff_msg_t *out);
int sniffer_msg_data(uint32_t id, uint8_t *out, int cap);
uint32_t sniffer_last_msg(void);
