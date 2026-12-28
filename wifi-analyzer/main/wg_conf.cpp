#include "wg_conf.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

/* (both the ESP32-S3 and the test host are little-endian) */
static uint32_t be(uint32_t v)
{
    return __builtin_bswap32(v);
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void wg_b64_encode(const uint8_t key[32], char out[45])
{
    int o = 0;
    for (int i = 0; i < 32; i += 3) {
        uint32_t v = key[i] << 16 | (i + 1 < 32 ? key[i + 1] << 8 : 0) | (i + 2 < 32 ? key[i + 2] : 0);
        out[o++] = B64[v >> 18 & 63];
        out[o++] = B64[v >> 12 & 63];
        out[o++] = i + 1 < 32 ? B64[v >> 6 & 63] : '=';
        out[o++] = i + 2 < 32 ? B64[v & 63] : '=';
    }
    out[o] = 0;
}

bool wg_b64_decode32(const char *s, uint8_t out[32])
{
    if (!s) return false;
    while (*s == ' ' || *s == '\t') s++;
    size_t n = 0;
    while (s[n] && !isspace((unsigned char)s[n])) n++;
    if (n != 44 || s[43] != '=' || s[42] == '=') return false;
    uint32_t acc = 0;
    int bits = 0, o = 0;
    for (size_t i = 0; i < 43; i++) {
        const char *p = strchr(B64, s[i]);
        if (!p || !s[i]) return false;
        acc = acc << 6 | (uint32_t)(p - B64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o < 32) out[o++] = (uint8_t)(acc >> bits);
        }
    }
    return o == 32 && (acc & ((1u << bits) - 1)) == 0; /* canonical: unused bits zero */
}

uint32_t wg_ip(int a, int b, int c, int d)
{
    return (uint32_t)(a & 255) | (uint32_t)(b & 255) << 8 | (uint32_t)(c & 255) << 16 | (uint32_t)(d & 255) << 24;
}

uint32_t wg_mask(int prefix)
{
    if (prefix <= 0) return 0;
    if (prefix >= 32) return 0xffffffffu;
    return be(0xffffffffu << (32 - prefix));
}

int wg_mask_prefix(uint32_t mask)
{
    uint32_t m = be(mask);
    int n = 0;
    while (n < 32 && (m & 0x80000000u)) {
        n++;
        m <<= 1;
    }
    return n;
}

bool wg_parse_ip(const char *s, uint32_t *ip)
{
    int v[4], k = 0;
    const char *p = s;
    while (*p == ' ') p++;
    for (; k < 4; k++) {
        if (!isdigit((unsigned char)*p)) return false;
        long x = strtol(p, (char **)&p, 10);
        if (x < 0 || x > 255) return false;
        v[k] = (int)x;
        if (k < 3) {
            if (*p != '.') return false;
            p++;
        }
    }
    while (*p == ' ') p++;
    if (*p && *p != '/' && *p != ',' && *p != ':') return false;
    *ip = wg_ip(v[0], v[1], v[2], v[3]);
    return true;
}

bool wg_parse_cidr(const char *s, uint32_t *ip, uint8_t *prefix)
{
    if (!wg_parse_ip(s, ip)) return false;
    const char *sl = strchr(s, '/');
    const char *comma = strchr(s, ',');
    if (sl && (!comma || sl < comma)) {
        char *e;
        long p = strtol(sl + 1, &e, 10);
        if (e == sl + 1 || p < 0 || p > 32) return false;
        *prefix = (uint8_t)p;
    } else {
        *prefix = 32;
    }
    return true;
}

void wg_ip_str(uint32_t ip, char *out, size_t n)
{
    snprintf(out, n, "%u.%u.%u.%u", (unsigned)(ip & 255), (unsigned)(ip >> 8 & 255), (unsigned)(ip >> 16 & 255),
             (unsigned)(ip >> 24));
}

/* ---------------- parsing ---------------- */

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    size_t k = 0;
    while (s[k] && isspace((unsigned char)s[k])) k++;
    if (k) memmove(s, s + k, n - k + 1);
}

static void set_err(char *err, size_t n, const char *msg)
{
    if (err && n && !err[0]) snprintf(err, n, "%s", msg);
}

bool wg_conf_parse(const char *text, wg_client_conf_t *c, char *err, size_t errn)
{
    memset(c, 0, sizeof(*c));
    if (err && errn) err[0] = 0;
    enum { NONE, IFACE, PEER } sec = NONE;
    int peers = 0;
    bool have_pub = false, have_ep = false, have_addr = false;
    char line[256];
    const char *p = text;
    while (*p) {
        size_t n = strcspn(p, "\r\n");
        size_t take = n < sizeof(line) - 1 ? n : sizeof(line) - 1;
        memcpy(line, p, take);
        line[take] = 0;
        p += n;
        while (*p == '\r' || *p == '\n') p++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        trim(line);
        if (!line[0]) continue;
        if (line[0] == '[') {
            if (!strncasecmp(line, "[Interface]", 11)) sec = IFACE;
            else if (!strncasecmp(line, "[Peer]", 6)) {
                sec = PEER;
                if (++peers > 1) {
                    set_err(err, errn, "only one [Peer] is supported");
                    return false;
                }
            } else sec = NONE;
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = line, *val = eq + 1, *sv = nullptr;
        trim(key);
        trim(val);
        if (sec == IFACE) {
            if (!strcasecmp(key, "PrivateKey")) {
                if (!wg_b64_decode32(val, c->priv)) {
                    set_err(err, errn, "PrivateKey is not a valid key");
                    return false;
                }
                c->has_priv = true;
            } else if (!strcasecmp(key, "Address")) {
                /* first IPv4 entry of a list such as "10.0.0.2/32, fd00::2/128" */
                for (char *t = strtok_r(val, ",", &sv); t && !have_addr; t = strtok_r(nullptr, ",", &sv)) {
                    trim(t);
                    have_addr = wg_parse_cidr(t, &c->addr, &c->prefix);
                }
                if (!have_addr) {
                    set_err(err, errn, "Address has no IPv4 address");
                    return false;
                }
            } else if (!strcasecmp(key, "DNS")) {
                for (char *t = strtok_r(val, ",", &sv); t && !c->dns; t = strtok_r(nullptr, ",", &sv)) {
                    trim(t);
                    uint32_t ip;
                    if (wg_parse_ip(t, &ip)) c->dns = ip;
                }
            }
        } else if (sec == PEER) {
            if (!strcasecmp(key, "PublicKey")) {
                if (!wg_b64_decode32(val, c->peer_pub)) {
                    set_err(err, errn, "PublicKey is not a valid key");
                    return false;
                }
                have_pub = true;
            } else if (!strcasecmp(key, "PresharedKey")) {
                if (!wg_b64_decode32(val, c->psk)) {
                    set_err(err, errn, "PresharedKey is not a valid key");
                    return false;
                }
                c->has_psk = true;
            } else if (!strcasecmp(key, "Endpoint")) {
                if (val[0] == '[') {
                    set_err(err, errn, "IPv6 endpoints are not supported");
                    return false;
                }
                char *colon = strrchr(val, ':');
                long port = colon ? strtol(colon + 1, nullptr, 10) : 0;
                if (!colon || port < 1 || port > 65535 || colon == val || (size_t)(colon - val) >= sizeof(c->endpoint)) {
                    set_err(err, errn, "Endpoint must be host:port");
                    return false;
                }
                memcpy(c->endpoint, val, colon - val);
                c->endpoint[colon - val] = 0;
                c->port = (uint16_t)port;
                have_ep = true;
            } else if (!strcasecmp(key, "AllowedIPs")) {
                for (char *t = strtok_r(val, ",", &sv); t; t = strtok_r(nullptr, ",", &sv)) {
                    trim(t);
                    uint32_t ip;
                    uint8_t pf;
                    if (!wg_parse_cidr(t, &ip, &pf)) {
                        c->skipped = true; /* IPv6 */
                        continue;
                    }
                    if (c->nroutes >= WG_CL_ROUTES) {
                        c->skipped = true;
                        continue;
                    }
                    c->net[c->nroutes] = ip & wg_mask(pf);
                    c->pfx[c->nroutes++] = pf;
                }
            } else if (!strcasecmp(key, "PersistentKeepalive")) {
                long k = strtol(val, nullptr, 10);
                c->keepalive = (uint16_t)(k > 0 && k < 65536 ? k : 0);
            }
        }
    }
    if (!have_addr) set_err(err, errn, "[Interface] Address is missing");
    else if (!have_pub) set_err(err, errn, "[Peer] PublicKey is missing");
    else if (!have_ep) set_err(err, errn, "[Peer] Endpoint is missing (the board has to dial out)");
    else if (!c->nroutes) set_err(err, errn, "[Peer] AllowedIPs has no IPv4 range");
    return have_addr && have_pub && have_ep && c->nroutes;
}

/* ---------------- writing ---------------- */

size_t wg_conf_write(const wg_peer_conf_t *c, char *out, size_t n)
{
    char priv[45], pub[45], psk[45], ip[16], dns[16], tun[16], lan[16];
    wg_b64_encode(c->client_priv, priv);
    wg_b64_encode(c->server_pub, pub);
    if (c->psk) wg_b64_encode(c->psk, psk);
    wg_ip_str(c->client_ip, ip, sizeof(ip));
    wg_ip_str(c->dns, dns, sizeof(dns));
    wg_ip_str(c->tun_net & wg_mask(c->tun_prefix), tun, sizeof(tun));
    wg_ip_str(c->lan_net & wg_mask(c->lan_prefix), lan, sizeof(lan));

    char allowed[64];
    if (c->full_tunnel) snprintf(allowed, sizeof(allowed), "0.0.0.0/0");
    else if (c->lan_net) snprintf(allowed, sizeof(allowed), "%s/%u, %s/%u", tun, c->tun_prefix, lan, c->lan_prefix);
    else snprintf(allowed, sizeof(allowed), "%s/%u", tun, c->tun_prefix);

    int w = snprintf(out, n,
                     "%s%s%s"
                     "[Interface]\n"
                     "PrivateKey = %s\n"
                     "Address = %s/32\n"
                     "%s%s%s"
                     "\n"
                     "[Peer]\n"
                     "PublicKey = %s\n"
                     "%s%s%s"
                     "AllowedIPs = %s\n"
                     "Endpoint = %s:%u\n"
                     "PersistentKeepalive = 25\n",
                     c->name ? "# " : "", c->name ? c->name : "", c->name ? "\n" : "", priv, ip,
                     c->dns ? "DNS = " : "", c->dns ? dns : "", c->dns ? "\n" : "", pub, c->psk ? "PresharedKey = " : "",
                     c->psk ? psk : "", c->psk ? "\n" : "", allowed, c->endpoint_host, c->endpoint_port);
    return w > 0 && (size_t)w < n ? (size_t)w : 0;
}
