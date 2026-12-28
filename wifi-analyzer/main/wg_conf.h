#pragma once

#include <cstddef>
#include <cstdint>

/* WireGuard configuration text (wg-quick format) and the small encodings
   around it. Pure functions, no ESP-IDF: also built on the host for tests.
   IPv4 addresses are uint32_t in network byte order (as in lwIP / esp_ip4_addr_t). */

#define WG_CL_ROUTES 4

/* What a wg-quick client file ([Interface] + one [Peer]) says. */
typedef struct {
    uint8_t priv[32];
    bool has_priv;
    uint32_t addr; /* our tunnel address */
    uint8_t prefix;
    uint32_t dns; /* 0 = none */
    uint8_t peer_pub[32];
    uint8_t psk[32];
    bool has_psk;
    char endpoint[64]; /* host name or IPv4 */
    uint16_t port;
    uint32_t net[WG_CL_ROUTES]; /* AllowedIPs (IPv4 only) */
    uint8_t pfx[WG_CL_ROUTES];
    uint8_t nroutes;
    bool skipped; /* some AllowedIPs (IPv6, or more than WG_CL_ROUTES) were left out */
    uint16_t keepalive;
} wg_client_conf_t;

/* 32-byte key <-> 44-char base64 (out needs 45 bytes). */
void wg_b64_encode(const uint8_t key[32], char out[45]);
bool wg_b64_decode32(const char *s, uint8_t out[32]);

uint32_t wg_ip(int a, int b, int c, int d);
uint32_t wg_mask(int prefix);
/* number of leading one bits of a netmask */
int wg_mask_prefix(uint32_t mask);
/* "a.b.c.d" / "a.b.c.d/nn" (prefix 32 when absent); false if not IPv4. */
bool wg_parse_ip(const char *s, uint32_t *ip);
bool wg_parse_cidr(const char *s, uint32_t *ip, uint8_t *prefix);
void wg_ip_str(uint32_t ip, char *out, size_t n);

/* Reads a client config. Unknown keys are ignored; err names the first problem. */
bool wg_conf_parse(const char *text, wg_client_conf_t *out, char *err, size_t errn);

/* A client config for one peer of the board's server. */
typedef struct {
    const uint8_t *client_priv;
    uint32_t client_ip; /* /32 inside the tunnel */
    uint32_t dns;       /* 0 = no DNS line */
    const uint8_t *server_pub;
    const uint8_t *psk; /* nullptr = none */
    const char *endpoint_host;
    uint16_t endpoint_port;
    bool full_tunnel; /* 0.0.0.0/0 instead of the tunnel + LAN subnets */
    uint32_t tun_net;
    uint8_t tun_prefix;
    uint32_t lan_net; /* 0 = unknown */
    uint8_t lan_prefix;
    const char *name; /* comment line, may be nullptr */
} wg_peer_conf_t;

/* Returns the length written (0 if it did not fit). */
size_t wg_conf_write(const wg_peer_conf_t *c, char *out, size_t n);
