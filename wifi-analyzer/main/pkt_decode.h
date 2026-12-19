#pragma once

#include <cstddef>
#include <cstdint>

#include "sniffer.h"

/* Protocol dissectors for captured frames: a one-line summary for packet lists and
   a per-OSI-layer breakdown for the detail view (Wireshark style). */

/* Classes used by the capture filter and the statistics. */
enum {
    PKT_C_ARP = 1 << 0,
    PKT_C_ICMP = 1 << 1,
    PKT_C_TCP = 1 << 2,
    PKT_C_UDP = 1 << 3,
    PKT_C_DNS = 1 << 4,
    PKT_C_DHCP = 1 << 5,
    PKT_C_WEB = 1 << 6, /* HTTP / TLS / QUIC */
    PKT_C_MGMT = 1 << 7, /* 802.11 management */
    PKT_C_DATA = 1 << 8, /* 802.11 data */
    PKT_C_EAPOL = 1 << 9,
    PKT_C_HTTP = 1 << 10,     /* cleartext HTTP message (request or response start) */
    PKT_C_HTTPBODY = 1 << 11, /* ... that carries body bytes in this frame */
    PKT_C_JSON = 1 << 12,     /* ... and the body is JSON */
    PKT_C_TCPDATA = 1 << 13,  /* TCP segment with payload (not a bare ACK/SYN/FIN) */
};

typedef struct {
    char proto[12];
    char src[42];
    char dst[42];
    char info[96];
    uint32_t cls;
    uint8_t top_osi; /* highest OSI layer that was decoded */
} pkt_summary_t;

#define PKT_MAX_LAYERS 7
#define PKT_MAX_FIELDS 12

typedef struct {
    char k[18];
    char v[50];
} pkt_field_t;

typedef struct {
    uint8_t osi; /* 1..7 */
    char name[30];
    uint16_t off, len; /* byte range of this layer's header in the frame */
    uint8_t nfields;
    pkt_field_t f[PKT_MAX_FIELDS];
} pkt_layer_t;

/* Class bits only, cheap enough for the capture path. */
uint32_t pkt_classify(const uint8_t *data, int caplen, bool is_80211);
void pkt_summarize(const sniff_pkt_t *p, pkt_summary_t *out);
/* Fills up to `max` layers, lowest first; returns how many. */
int pkt_dissect(const sniff_pkt_t *p, pkt_layer_t *layers, int max);
const char *pkt_osi_name(int osi);
/* Writes "off  hex bytes  ascii" lines, `per_line` bytes each. Offsets start at `base`
   (for dumping one slice of a frame with its real offsets). */
void pkt_hexdump(const uint8_t *d, int len, int per_line, char *out, size_t out_len, int base = 0);

/* Extracts a readable application payload for cleartext HTTP frames (headers and,
   if present, the body - JSON is pretty-printed). Returns bytes written (0 if the
   frame has no readable payload, e.g. it is encrypted TLS or not HTTP). `kind`, if
   given, is set to "HTTP", "JSON", "XML" or "text". */
int pkt_payload(const sniff_pkt_t *p, char *out, size_t out_len, const char **kind);

/* Same for a whole HTTP message (as reassembled by the sniffer): headers, a blank line,
   then the decoded body (de-chunked, gzip/deflate inflated, JSON pretty-printed). */
int pkt_http_render(const uint8_t *msg, int n, char *out, size_t out_len, const char **kind);

/* Offset just past the blank line ending the HTTP headers, or -1 if not seen. */
int pkt_http_header_len(const uint8_t *b, int n);

/* Decoded body of a raw HTTP message: de-chunked and, for gzip/deflate, inflated
   (to at most `max_out` bytes). Returns a NUL-terminated PSRAM buffer the caller
   frees with heap_caps_free, or nullptr when there is no body. `note` is set when
   the body could not be fully decoded. */
uint8_t *pkt_http_body(const uint8_t *raw, int n, int max_out, int *hlen, int *blen, const char **note);

/* TCP segment inside an Ethernet frame. */
typedef struct {
    bool v6;
    uint8_t sip[16], dip[16];
    uint16_t sp, dp;
    uint32_t seq;
    uint8_t flags; /* FIN 0x01, SYN 0x02, RST 0x04, PSH 0x08, ACK 0x10 */
    int poff;      /* payload offset in the frame */
    int plen;      /* payload length on the wire */
    int pcap;      /* payload bytes actually captured */
} pkt_tcp_t;

bool pkt_tcp_parse(const uint8_t *frame, int caplen, pkt_tcp_t *out);
