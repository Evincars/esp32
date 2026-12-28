#include "wg_vpn.h"

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <strings.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h" /* only for its bundled qrcodegen */
#include "libs/qrcode/qrcodegen.h"
#include "lwip/ip_addr.h"
#include "lwip/lwip_napt.h"
#include "lwip/netdb.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/tcpip.h"
#include "lwip/priv/tcpip_priv.h" /* tcpip_api_call() */
#include "nvs.h"
#include "net_https.h"
#include "time_sync.h"
#include "wg_extra.h"
#include "wifi_mgr.h"
#include "wireguard.h"
#include "wireguardif.h"

static const char *TAG = "wg";

#define NVS_NS "wg"
#define NVS_KEY "cfg"
#define TASK_STACK 10240
#define UPNP_LEASE_S 3600
#define UPNP_RENEW_S (20 * 60)
#define PUBIP_EVERY_S (30 * 60)
#define DUCK_EVERY_S (30 * 60)
#define RETRY_S 15
#define RESOLVE_EVERY_S (5 * 60)

/* ---------------- state ---------------- */

static wg_cfg_t s_cfg EXT_RAM_BSS_ATTR;
static uint8_t s_pub[32]; /* the board's public key (server key, or the client config's) */
static StaticSemaphore_t s_mx_buf;
static SemaphoreHandle_t s_mx;

typedef struct {
    bool valid, up;
    uint32_t ip;
    uint16_t port;
    uint64_t rx, tx;
    int32_t hs_ago, rx_ago;
} live_t;

static wg_status_t s_st EXT_RAM_BSS_ATTR;
static live_t s_live[WG_MAX_PEERS] EXT_RAM_BSS_ATTR;

static TaskHandle_t s_task;
static volatile bool s_stop, s_reload;

/* lwIP side: only touched in the tcpip thread */
static struct netif s_nif EXT_RAM_BSS_ATTR;
static bool s_nif_added;
static int8_t s_idx[WG_MAX_PEERS];

static void lock(void)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_mx);
}

static int64_t now_s(void)
{
    return esp_timer_get_time() / 1000000;
}

static void set_msg(bool bad, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_msg(bool bad, const char *fmt, ...)
{
    char b[sizeof(s_st.msg)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    lock();
    strlcpy(s_st.msg, b, sizeof(s_st.msg));
    s_st.msg_bad = bad;
    unlock();
}

/* ---------------- settings ---------------- */

static void defaults(wg_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->mode = WG_MODE_SERVER;
    c->port = 51820;
    c->subnet[0] = 10;
    c->subnet[1] = 6;
    c->subnet[2] = 0;
    c->upnp = true;
    c->lan_access = true;
    c->dns = WG_DNS_ROUTER;
}

/* caller holds the lock; UI / httpd task only (NVS) */
static void save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_KEY, &s_cfg, sizeof(s_cfg));
    nvs_commit(h);
    nvs_close(h);
}

static void refresh_pub(void)
{
    memset(s_pub, 0, sizeof(s_pub));
    if (s_cfg.mode == WG_MODE_SERVER && s_cfg.have_key) wg_key_public(s_cfg.priv, s_pub);
    else if (s_cfg.mode == WG_MODE_CLIENT && s_cfg.cl_valid && s_cfg.cl.has_priv) wg_key_public(s_cfg.cl.priv, s_pub);
    char b[45] = "";
    static const uint8_t zero[32] = {0};
    if (memcmp(s_pub, zero, 32)) wg_b64_encode(s_pub, b);
    strlcpy(s_st.pub, b, sizeof(s_st.pub));
}

static void worker(void *);

void wg_init(void)
{
    if (s_mx) return;
    s_mx = xSemaphoreCreateMutexStatic(&s_mx_buf);
    defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        /* fields are only ever appended: a shorter blob keeps the newer defaults */
        wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
        if (c) {
            *c = s_cfg;
            size_t len = sizeof(*c);
            if (nvs_get_blob(h, NVS_KEY, c, &len) == ESP_OK && len <= sizeof(*c)) s_cfg = *c;
            free(c);
        }
        nvs_close(h);
    }
    for (int i = 0; i < WG_MAX_PEERS; i++) s_idx[i] = -1;
    refresh_pub();
    s_st.mode = s_cfg.mode;
    bool ready = s_cfg.mode == WG_MODE_SERVER ? s_cfg.have_key : s_cfg.cl_valid;
    if (s_cfg.autostart && ready) {
        s_stop = false;
        if (xTaskCreatePinnedToCoreWithCaps(worker, "wireguard", TASK_STACK, nullptr, 2, &s_task, 0,
                                            MALLOC_CAP_SPIRAM) != pdPASS)
            s_task = nullptr;
    }
}

void wg_cfg_get(wg_cfg_t *out)
{
    lock();
    *out = s_cfg;
    unlock();
}

/* settings changed under a running tunnel: rebuild it */
static void changed(void)
{
    save();
    if (s_task) {
        s_reload = true;
        xTaskNotifyGive(s_task);
    }
}

bool wg_set_mode(int mode)
{
    if (mode != WG_MODE_SERVER && mode != WG_MODE_CLIENT) return false;
    lock();
    s_cfg.mode = (uint8_t)mode;
    refresh_pub();
    s_st.mode = s_cfg.mode;
    changed();
    unlock();
    return true;
}

void wg_set_autostart(bool on)
{
    lock();
    s_cfg.autostart = on;
    save();
    unlock();
}

bool wg_set_port(int port)
{
    if (port < 1 || port > 65535) return false;
    lock();
    s_cfg.port = (uint16_t)port;
    changed();
    unlock();
    return true;
}

bool wg_set_subnet(int a, int b, int c)
{
    /* private ranges only: 10/8, 172.16/12, 192.168/16 */
    bool ok = (a == 10) || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
    if (!ok || b < 0 || b > 255 || c < 0 || c > 255) return false;
    lock();
    s_cfg.subnet[0] = (uint8_t)a;
    s_cfg.subnet[1] = (uint8_t)b;
    s_cfg.subnet[2] = (uint8_t)c;
    changed();
    unlock();
    return true;
}

void wg_set_upnp(bool on)
{
    lock();
    s_cfg.upnp = on;
    save();
    unlock();
    if (s_task) xTaskNotifyGive(s_task);
}

void wg_set_lan_access(bool on)
{
    lock();
    s_cfg.lan_access = on;
    changed();
    unlock();
}

void wg_set_full_tunnel(bool on)
{
    lock();
    s_cfg.full_tunnel = on;
    save();
    unlock();
}

void wg_set_dns(int dns)
{
    lock();
    s_cfg.dns = (uint8_t)std::clamp(dns, 0, 3);
    save();
    unlock();
}

void wg_set_host(const char *host)
{
    char b[sizeof(s_cfg.host)];
    size_t k = 0;
    for (const char *p = host ? host : ""; *p && k + 1 < sizeof(b); p++)
        if (isalnum((unsigned char)*p) || *p == '.' || *p == '-') b[k++] = (char)tolower((unsigned char)*p);
    b[k] = 0;
    lock();
    strlcpy(s_cfg.host, b, sizeof(s_cfg.host));
    save();
    unlock();
}

void wg_set_duckdns(const char *domain, const char *token)
{
    char d[sizeof(s_cfg.duck_domain)], t[sizeof(s_cfg.duck_token)];
    size_t k = 0;
    for (const char *p = domain ? domain : ""; *p && *p != '.' && k + 1 < sizeof(d); p++)
        if (isalnum((unsigned char)*p) || *p == '-') d[k++] = (char)tolower((unsigned char)*p);
    d[k] = 0;
    k = 0;
    for (const char *p = token ? token : ""; *p && k + 1 < sizeof(t); p++)
        if (isalnum((unsigned char)*p) || *p == '-') t[k++] = *p;
    t[k] = 0;
    lock();
    strlcpy(s_cfg.duck_domain, d, sizeof(s_cfg.duck_domain));
    if (token) strlcpy(s_cfg.duck_token, t, sizeof(s_cfg.duck_token));
    s_st.ddns = 0;
    save();
    unlock();
    if (s_task) xTaskNotifyGive(s_task);
}

void wg_regen_key(void)
{
    lock();
    wg_key_generate(s_cfg.priv, s_pub);
    s_cfg.have_key = true;
    refresh_pub();
    changed();
    unlock();
}

/* ---------------- server peers ---------------- */

int wg_peer_add(const char *name, char *err, size_t errn)
{
    lock();
    int slot = -1;
    for (int i = 0; i < WG_MAX_PEERS && slot < 0; i++)
        if (!s_cfg.peers[i].used) slot = i;
    if (slot < 0) {
        unlock();
        snprintf(err, errn, "All %d client slots are used", WG_MAX_PEERS);
        return -1;
    }
    if (!s_cfg.have_key) {
        wg_key_generate(s_cfg.priv, s_pub);
        s_cfg.have_key = true;
        refresh_pub();
    }
    /* lowest free address from .2 */
    uint8_t host = 2;
    for (bool clash = true; clash && host < 255;) {
        clash = false;
        for (const wg_peer_cfg_t &p : s_cfg.peers)
            if (p.used && p.host == host) clash = true;
        if (clash) host++;
    }
    wg_peer_cfg_t &p = s_cfg.peers[slot];
    memset(&p, 0, sizeof(p));
    p.used = p.enabled = true;
    p.host = host;
    char nb[sizeof(p.name)];
    size_t k = 0;
    for (const char *c = name ? name : ""; *c && k + 1 < sizeof(nb); c++)
        if ((unsigned char)*c >= 0x20 && *c != '"' && *c != '\\') nb[k++] = *c;
    nb[k] = 0;
    if (!nb[0]) snprintf(nb, sizeof(nb), "Client %d", slot + 1);
    strlcpy(p.name, nb, sizeof(p.name));
    wg_key_generate(p.priv, p.pub);
    wg_key_psk(p.psk);
    p.created = time(nullptr);
    changed();
    unlock();
    return slot;
}

bool wg_peer_del(int slot)
{
    if (slot < 0 || slot >= WG_MAX_PEERS) return false;
    lock();
    bool ok = s_cfg.peers[slot].used;
    memset(&s_cfg.peers[slot], 0, sizeof(s_cfg.peers[slot]));
    if (ok) changed();
    unlock();
    return ok;
}

bool wg_peer_enable(int slot, bool on)
{
    if (slot < 0 || slot >= WG_MAX_PEERS) return false;
    lock();
    bool ok = s_cfg.peers[slot].used;
    if (ok && s_cfg.peers[slot].enabled != on) {
        s_cfg.peers[slot].enabled = on;
        changed();
    }
    unlock();
    return ok;
}

bool wg_peer_rename(int slot, const char *name)
{
    if (slot < 0 || slot >= WG_MAX_PEERS || !name || !name[0]) return false;
    lock();
    bool ok = s_cfg.peers[slot].used;
    if (ok) {
        size_t k = 0;
        char *d = s_cfg.peers[slot].name;
        for (const char *c = name; *c && k + 1 < sizeof(s_cfg.peers[slot].name); c++)
            if ((unsigned char)*c >= 0x20 && *c != '"' && *c != '\\') d[k++] = *c;
        d[k] = 0;
        save();
    }
    unlock();
    return ok;
}

static uint32_t lan_dns_for(uint8_t mode, uint32_t router)
{
    switch (mode) {
    case WG_DNS_NONE: return 0;
    case WG_DNS_CLOUDFLARE: return wg_ip(1, 1, 1, 1);
    case WG_DNS_QUAD9: return wg_ip(9, 9, 9, 9);
    default: return router;
    }
}

/* the address the client configs dial; caller holds the lock */
static void endpoint_locked(char *out, size_t n, bool *guess)
{
    char ip[16];
    *guess = false;
    if (s_cfg.host[0]) snprintf(out, n, "%s:%u", s_cfg.host, s_cfg.port);
    else if (s_cfg.duck_domain[0]) snprintf(out, n, "%s.duckdns.org:%u", s_cfg.duck_domain, s_cfg.port);
    else if (s_st.public_ip) {
        wg_ip_str(s_st.public_ip, ip, sizeof(ip));
        snprintf(out, n, "%s:%u", ip, s_cfg.port);
    } else {
        /* nothing better known yet: the LAN address works at home only */
        wg_ip_str(s_st.lan_ip, ip, sizeof(ip));
        snprintf(out, n, "%s:%u", s_st.lan_ip ? ip : "YOUR-PUBLIC-IP", s_cfg.port);
        *guess = true;
    }
}

bool wg_peer_conf(int slot, char *out, size_t n)
{
    if (slot < 0 || slot >= WG_MAX_PEERS) return false;
    wifi_conn_info_t wi;
    bool have_wifi = wifi_mgr_conn_info(&wi);
    lock();
    const wg_peer_cfg_t &p = s_cfg.peers[slot];
    static const uint8_t zero[32] = {0};
    if (!p.used || !memcmp(p.priv, zero, 32) || !s_cfg.have_key) {
        unlock();
        return false;
    }
    if (have_wifi) {
        s_st.lan_ip = wi.ip.ip.addr;
        s_st.lan_prefix = (uint8_t)wg_mask_prefix(wi.ip.netmask.addr);
        s_st.lan_net = wi.ip.ip.addr & wi.ip.netmask.addr;
        s_st.lan_dns = wi.dns[0].addr;
    }
    char ep[80];
    bool guess;
    endpoint_locked(ep, sizeof(ep), &guess);
    char *colon = strrchr(ep, ':');
    if (colon) *colon = 0;
    wg_peer_conf_t c = {};
    c.client_priv = p.priv;
    c.client_ip = wg_ip(s_cfg.subnet[0], s_cfg.subnet[1], s_cfg.subnet[2], p.host);
    c.dns = lan_dns_for(s_cfg.dns, s_st.lan_dns ? s_st.lan_dns : wi.ip.gw.addr);
    c.server_pub = s_pub;
    c.psk = p.psk;
    c.endpoint_host = ep;
    c.endpoint_port = s_cfg.port;
    c.full_tunnel = s_cfg.full_tunnel;
    c.tun_net = wg_ip(s_cfg.subnet[0], s_cfg.subnet[1], s_cfg.subnet[2], 0);
    c.tun_prefix = 24;
    c.lan_net = s_cfg.lan_access ? s_st.lan_net : 0;
    c.lan_prefix = s_st.lan_prefix;
    c.name = nullptr;
    size_t w = wg_conf_write(&c, out, n);
    unlock();
    return w > 0;
}

/* ---------------- client mode ---------------- */

bool wg_client_import(const char *text, char *err, size_t errn)
{
    wg_client_conf_t *c = (wg_client_conf_t *)heap_caps_malloc(sizeof(wg_client_conf_t), MALLOC_CAP_SPIRAM);
    if (!c) {
        snprintf(err, errn, "out of memory");
        return false;
    }
    bool ok = wg_conf_parse(text, c, err, errn);
    if (ok) {
        if (!c->has_priv) {
            uint8_t pub[32];
            wg_key_generate(c->priv, pub);
            c->has_priv = true;
        }
        lock();
        s_cfg.cl = *c;
        s_cfg.cl_valid = true;
        s_cfg.mode = WG_MODE_CLIENT;
        s_st.mode = s_cfg.mode;
        refresh_pub();
        changed();
        unlock();
    }
    free(c);
    return ok;
}

void wg_client_share_lan(bool on)
{
    lock();
    s_cfg.cl_share_lan = on;
    changed();
    unlock();
}

void wg_client_forget(void)
{
    lock();
    memset(&s_cfg.cl, 0, sizeof(s_cfg.cl));
    s_cfg.cl_valid = false;
    refresh_pub();
    save();
    unlock();
}

/* ---------------- tcpip-thread side ---------------- */

typedef struct {
    struct tcpip_api_call_data call;
    const wg_cfg_t *cfg;
    struct netif *sta;
    uint32_t ep_ip; /* client: resolved endpoint */
    uint16_t port_out;
    char err[64];
} up_args_t;

static err_t up_cb(struct tcpip_api_call_data *d)
{
    up_args_t *a = (up_args_t *)d;
    const wg_cfg_t *c = a->cfg;
    bool server = c->mode == WG_MODE_SERVER;
    char priv[45];
    wg_b64_encode(server ? c->priv : c->cl.priv, priv);
    struct wireguardif_init_data init = {};
    init.private_key = priv;
    init.listen_port = server ? c->port : 0;
    init.bind_netif = a->sta;

    ip4_addr_t ip, mask, gw;
    if (server) {
        IP4_ADDR(&ip, c->subnet[0], c->subnet[1], c->subnet[2], 1);
        ip4_addr_set_u32(&mask, wg_mask(24));
    } else {
        ip4_addr_set_u32(&ip, c->cl.addr);
        ip4_addr_set_u32(&mask, wg_mask(c->cl.prefix));
    }
    ip4_addr_set_zero(&gw);
    memset(&s_nif, 0, sizeof(s_nif));
    if (!netif_add(&s_nif, &ip, &mask, &gw, &init, wireguardif_init, ip_input)) {
        snprintf(a->err, sizeof(a->err), "could not open UDP port %u (in use?)", init.listen_port);
        return ERR_IF;
    }
    s_nif_added = true;
    netif_set_up(&s_nif);
    for (int i = 0; i < WG_MAX_PEERS; i++) s_idx[i] = -1;

    if (server) {
        for (int i = 0; i < WG_MAX_PEERS; i++) {
            const wg_peer_cfg_t &p = c->peers[i];
            if (!p.used || !p.enabled) continue;
            char pub[45];
            wg_b64_encode(p.pub, pub);
            struct wireguardif_peer wp;
            wireguardif_peer_init(&wp);
            wp.public_key = pub;
            wp.preshared_key = p.psk;
            IP_ADDR4(&wp.allowed_ip, c->subnet[0], c->subnet[1], c->subnet[2], p.host);
            IP_ADDR4(&wp.allowed_mask, 255, 255, 255, 255);
            wp.endport_port = 0;
            u8_t idx = WIREGUARDIF_INVALID_INDEX;
            if (wireguardif_add_peer(&s_nif, &wp, &idx) == ERR_OK && idx != WIREGUARDIF_INVALID_INDEX)
                s_idx[i] = (int8_t)idx;
        }
        if (c->lan_access) ip_napt_enable_netif(&s_nif, 1);
    } else {
        const wg_client_conf_t &cl = c->cl;
        char pub[45];
        wg_b64_encode(cl.peer_pub, pub);
        struct wireguardif_peer wp;
        wireguardif_peer_init(&wp);
        wp.public_key = pub;
        wp.preshared_key = cl.has_psk ? cl.psk : nullptr;
        ip_addr_set_ip4_u32(&wp.allowed_ip, cl.net[0]);
        ip_addr_set_ip4_u32(&wp.allowed_mask, wg_mask(cl.pfx[0]));
        ip_addr_set_ip4_u32(&wp.endpoint_ip, a->ep_ip);
        wp.endport_port = cl.port;
        /* the board sits behind NAT: keep the mapping open so the far side can reach it */
        wp.keep_alive = cl.keepalive ? cl.keepalive : 25;
        u8_t idx = WIREGUARDIF_INVALID_INDEX;
        if (wireguardif_add_peer(&s_nif, &wp, &idx) != ERR_OK || idx == WIREGUARDIF_INVALID_INDEX) {
            snprintf(a->err, sizeof(a->err), "the server key was refused");
            return ERR_ARG;
        }
        s_idx[0] = (int8_t)idx;
        uint32_t nets[WG_ROUTE_MAX], masks[WG_ROUTE_MAX];
        int n = 0;
        for (int r = 0; r < cl.nroutes && n < WG_ROUTE_MAX; r++) {
            ip_addr_t rip, rmask;
            ip_addr_set_ip4_u32(&rip, cl.net[r]);
            ip_addr_set_ip4_u32(&rmask, wg_mask(cl.pfx[r]));
            if (r) wireguardif_add_allowed_ip(&s_nif, idx, &rip, &rmask);
            nets[n] = cl.net[r];
            masks[n++] = wg_mask(cl.pfx[r]);
        }
        wg_route_set(&s_nif, nets, masks, n, a->ep_ip);
        wireguardif_connect(&s_nif, idx);
        if (c->cl_share_lan) ip_napt_enable_netif(&s_nif, 1);
    }
    struct wireguard_device *dev = (struct wireguard_device *)s_nif.state;
    a->port_out = dev && dev->udp_pcb ? dev->udp_pcb->local_port : 0;
    return ERR_OK;
}

static err_t down_cb(struct tcpip_api_call_data *);
/* (tcpip_api_call writes its result into the call struct: never pass nullptr) */
static void down(void)
{
    struct tcpip_api_call_data call = {};
    tcpip_api_call(down_cb, &call);
}

static err_t down_cb(struct tcpip_api_call_data *)
{
    if (!s_nif_added) return ERR_OK;
    wg_route_set(nullptr, nullptr, nullptr, 0, 0);
    if (s_nif.napt) ip_napt_enable_netif(&s_nif, 0);
    if (s_nif.state) wireguardif_shutdown(&s_nif);
    netif_set_down(&s_nif);
    netif_remove(&s_nif);
    if (s_nif.state) wireguardif_fini(&s_nif);
    s_nif_added = false;
    for (int i = 0; i < WG_MAX_PEERS; i++) s_idx[i] = -1;
    return ERR_OK;
}

typedef struct {
    struct tcpip_api_call_data call;
    struct wireguardif_peer_stats st[WG_MAX_PEERS];
    bool have[WG_MAX_PEERS];
    uint32_t now;
} stats_args_t;

static err_t stats_cb(struct tcpip_api_call_data *d)
{
    stats_args_t *a = (stats_args_t *)d;
    a->now = sys_now();
    for (int i = 0; i < WG_MAX_PEERS; i++) {
        a->have[i] = s_nif_added && s_idx[i] >= 0 && wireguardif_peer_stats(&s_nif, (u8_t)s_idx[i], &a->st[i]);
    }
    return ERR_OK;
}

typedef struct {
    struct tcpip_api_call_data call;
    uint32_t ip;
    uint16_t port;
} ep_args_t;

static err_t ep_cb(struct tcpip_api_call_data *d)
{
    ep_args_t *a = (ep_args_t *)d;
    if (!s_nif_added || s_idx[0] < 0) return ERR_IF;
    ip_addr_t ip;
    ip_addr_set_ip4_u32(&ip, a->ip);
    wireguardif_update_endpoint(&s_nif, (u8_t)s_idx[0], &ip, a->port);
    wireguardif_connect(&s_nif, (u8_t)s_idx[0]);
    return ERR_OK;
}

/* ---------------- slow helpers (worker task) ---------------- */

static bool resolve(const char *host, uint32_t *ip)
{
    if (wg_parse_ip(host, ip)) return true;
    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = nullptr;
    if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return false;
    *ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    return true;
}

/* plain-HTTP request (UPnP lives on the LAN, no TLS); returns the status or -1 */
static int http_plain(const char *url, const char *soap_action, const char *body, char *out, size_t outn)
{
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 4000;
    cfg.method = body ? HTTP_METHOD_POST : HTTP_METHOD_GET;
    cfg.disable_auto_redirect = true;
    cfg.buffer_size = 1024;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) return -1;
    int len = body ? (int)strlen(body) : 0;
    if (body) {
        esp_http_client_set_header(h, "Content-Type", "text/xml; charset=\"utf-8\"");
        if (soap_action) esp_http_client_set_header(h, "SOAPAction", soap_action);
    }
    int status = -1;
    if (esp_http_client_open(h, len) == ESP_OK) {
        if (!len || esp_http_client_write(h, body, len) == len) {
            esp_http_client_fetch_headers(h);
            status = esp_http_client_get_status_code(h);
            size_t got = 0;
            while (out && got + 1 < outn) {
                int r = esp_http_client_read(h, out + got, outn - 1 - got);
                if (r <= 0) break;
                got += r;
            }
            if (out) out[got] = 0;
        }
        esp_http_client_close(h);
    }
    esp_http_client_cleanup(h);
    return status;
}

/* text between <tag> and </tag> (namespace prefixes on the tag are fine) */
static bool xml_value(const char *xml, const char *tag, char *out, size_t n)
{
    char open[48];
    snprintf(open, sizeof(open), "%s>", tag);
    for (const char *p = xml; (p = strstr(p, open));) {
        if (p > xml && (p[-1] == '<' || p[-1] == ':')) {
            const char *v = p + strlen(open);
            const char *e = strchr(v, '<');
            if (!e) return false;
            size_t k = std::min((size_t)(e - v), n - 1);
            memcpy(out, v, k);
            out[k] = 0;
            return true;
        }
        p += strlen(open);
    }
    return false;
}

typedef struct {
    char control[160];
    char service[64];
} igd_t;

static const char *IGD_SERVICES[] = {
    "urn:schemas-upnp-org:service:WANIPConnection:2",
    "urn:schemas-upnp-org:service:WANIPConnection:1",
    "urn:schemas-upnp-org:service:WANPPPConnection:1",
};

/* SSDP search for the router, then its description for the WAN service */
static bool igd_find(uint32_t sta_ip, uint32_t gw_ip, igd_t *igd, char *why, size_t whyn)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) {
        snprintf(why, whyn, "no socket");
        return false;
    }
    struct sockaddr_in me = {};
    me.sin_family = AF_INET;
    me.sin_addr.s_addr = sta_ip;
    bind(s, (struct sockaddr *)&me, sizeof(me));
    struct timeval tv = {0, 300000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(1900);
    to.sin_addr.s_addr = wg_ip(239, 255, 255, 250);
    static const char *ST[] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                               "urn:schemas-upnp-org:service:WANIPConnection:1",
                               "urn:schemas-upnp-org:device:InternetGatewayDevice:2"};
    char *buf = (char *)malloc(1536);
    char loc[160] = "";
    bool loc_from_gw = false;
    if (!buf) {
        close(s);
        return false;
    }
    for (int round = 0; round < 2 && !loc_from_gw; round++) {
        for (const char *st : ST) {
            int n = snprintf(buf, 1536,
                             "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\n"
                             "MX: 2\r\nST: %s\r\n\r\n",
                             st);
            sendto(s, buf, n, 0, (struct sockaddr *)&to, sizeof(to));
        }
        int64_t until = esp_timer_get_time() + 2500000;
        while (esp_timer_get_time() < until && !loc_from_gw) {
            struct sockaddr_in from = {};
            socklen_t fl = sizeof(from);
            int r = recvfrom(s, buf, 1535, 0, (struct sockaddr *)&from, &fl);
            if (r <= 0) continue;
            buf[r] = 0;
            for (char *line = buf; line && *line;) {
                char *next = strstr(line, "\r\n");
                if (next) *next = 0;
                if (!strncasecmp(line, "LOCATION:", 9)) {
                    const char *v = line + 9;
                    while (*v == ' ') v++;
                    bool gw = from.sin_addr.s_addr == gw_ip;
                    if (!loc[0] || (gw && !loc_from_gw)) {
                        strlcpy(loc, v, sizeof(loc));
                        loc_from_gw = gw;
                    }
                }
                line = next ? next + 2 : nullptr;
            }
        }
        if (loc[0]) break;
    }
    free(buf);
    close(s);
    if (!loc[0]) {
        snprintf(why, whyn, "no UPnP router answered (UPnP off on the router?)");
        return false;
    }

    const size_t XN = 24 * 1024;
    char *xml = (char *)heap_caps_malloc(XN, MALLOC_CAP_SPIRAM);
    if (!xml) return false;
    int st = http_plain(loc, nullptr, nullptr, xml, XN);
    bool found = false;
    if (st == 200) {
        char base[96] = "";
        if (!xml_value(xml, "URLBase", base, sizeof(base))) {
            /* scheme://host:port of the description URL */
            const char *h = strstr(loc, "://");
            const char *e = h ? strchr(h + 3, '/') : nullptr;
            size_t k = e ? (size_t)(e - loc) : strlen(loc);
            k = std::min(k, sizeof(base) - 1);
            memcpy(base, loc, k);
            base[k] = 0;
        }
        size_t bl = strlen(base);
        if (bl && base[bl - 1] == '/') base[bl - 1] = 0;
        for (const char *svc : IGD_SERVICES) {
            const char *p = strstr(xml, svc);
            if (!p) continue;
            const char *end = strstr(p, "</service>");
            const char *cu = strstr(p, "controlURL>");
            if (!cu || (end && cu > end)) continue;
            cu += strlen("controlURL>");
            const char *ce = strchr(cu, '<');
            if (!ce) continue;
            char path[128];
            size_t k = std::min((size_t)(ce - cu), sizeof(path) - 1);
            memcpy(path, cu, k);
            path[k] = 0;
            if (!strncmp(path, "http", 4)) strlcpy(igd->control, path, sizeof(igd->control));
            else snprintf(igd->control, sizeof(igd->control), "%s%s%s", base, path[0] == '/' ? "" : "/", path);
            strlcpy(igd->service, svc, sizeof(igd->service));
            found = true;
            break;
        }
        if (!found) snprintf(why, whyn, "the router has no WAN connection service");
    } else {
        snprintf(why, whyn, "router description failed (HTTP %d)", st);
    }
    free(xml);
    return found;
}

static int soap(const igd_t *igd, const char *action, const char *args, char *out, size_t outn)
{
    size_t bn = 1200;
    char *body = (char *)malloc(bn);
    if (!body) return -1;
    snprintf(body, bn,
             "<?xml version=\"1.0\"?>\r\n"
             "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
             "<u:%s xmlns:u=\"%s\">%s</u:%s></s:Body></s:Envelope>\r\n",
             action, igd->service, args, action);
    char sa[128];
    snprintf(sa, sizeof(sa), "\"%s#%s\"", igd->service, action);
    int st = http_plain(igd->control, sa, body, out, outn);
    free(body);
    return st;
}

static bool upnp_map(const igd_t *igd, uint16_t port, uint32_t lan_ip, char *why, size_t whyn)
{
    char ip[16], args[512];
    wg_ip_str(lan_ip, ip, sizeof(ip));
    char *resp = (char *)malloc(2048);
    if (!resp) return false;
    bool ok = false;
    for (int lease : {UPNP_LEASE_S, 0}) {
        snprintf(args, sizeof(args),
                 "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>UDP</NewProtocol>"
                 "<NewInternalPort>%u</NewInternalPort><NewInternalClient>%s</NewInternalClient>"
                 "<NewEnabled>1</NewEnabled><NewPortMappingDescription>ESP32 WireGuard</NewPortMappingDescription>"
                 "<NewLeaseDuration>%d</NewLeaseDuration>",
                 port, port, ip, lease);
        int st = soap(igd, "AddPortMapping", args, resp, 2048);
        if (st == 200) {
            ok = true;
            break;
        }
        char code[8] = "";
        xml_value(resp, "errorCode", code, sizeof(code));
        if (!strcmp(code, "725")) continue; /* OnlyPermanentLeasesSupported: try lease 0 */
        if (!strcmp(code, "718"))
            snprintf(why, whyn, "port %u is already forwarded to another device", port);
        else if (!strcmp(code, "606") || !strcmp(code, "401"))
            snprintf(why, whyn, "the router refuses UPnP changes (allow them in its settings)");
        else
            snprintf(why, whyn, "router said no (HTTP %d%s%s)", st, code[0] ? ", error " : "", code);
        break;
    }
    free(resp);
    return ok;
}

static void upnp_unmap(const igd_t *igd, uint16_t port)
{
    char args[200];
    snprintf(args, sizeof(args),
             "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>UDP</NewProtocol>", port);
    soap(igd, "DeletePortMapping", args, nullptr, 0);
}

static uint32_t upnp_wan_ip(const igd_t *igd)
{
    char *resp = (char *)malloc(2048);
    if (!resp) return 0;
    uint32_t ip = 0;
    char v[20];
    if (soap(igd, "GetExternalIPAddress", "", resp, 2048) == 200 && xml_value(resp, "NewExternalIPAddress", v, sizeof(v)))
        wg_parse_ip(v, &ip);
    free(resp);
    return ip;
}

static bool is_private(uint32_t ip)
{
    uint8_t a = ip & 255, b = ip >> 8 & 255;
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 100 && b >= 64 && b <= 127) ||
           a == 0;
}

static uint32_t public_ip_lookup(void)
{
    https_conn_t *c = https_conn_new();
    if (!c) return 0;
    https_resp_t r;
    uint32_t ip = 0;
    if (https_request(c, "https://api.ipify.org", nullptr, nullptr, nullptr, 64, &r) && r.status == 200 && r.body)
        wg_parse_ip(r.body, &ip);
    free(r.body);
    https_conn_free(c);
    return ip;
}

static bool duck_update(const char *domain, const char *token)
{
    https_conn_t *c = https_conn_new();
    if (!c) return false;
    char url[200];
    snprintf(url, sizeof(url), "https://www.duckdns.org/update?domains=%s&token=%s&ip=", domain, token);
    https_resp_t r;
    bool ok = https_request(c, url, nullptr, nullptr, nullptr, 64, &r) && r.status == 200 && r.body &&
              !strncmp(r.body, "OK", 2);
    free(r.body);
    https_conn_free(c);
    return ok;
}

/* ---------------- worker ---------------- */

static void publish_stats(const stats_args_t &a)
{
    lock();
    int up = 0;
    uint64_t rx = 0, tx = 0;
    for (int i = 0; i < WG_MAX_PEERS; i++) {
        live_t &l = s_live[i];
        if (!a.have[i]) {
            memset(&l, 0, sizeof(l));
            l.hs_ago = l.rx_ago = -1;
            continue;
        }
        const struct wireguardif_peer_stats &p = a.st[i];
        l.valid = true;
        l.up = p.up;
        l.ip = p.ip;
        l.port = p.port;
        l.rx = p.rx_bytes;
        l.tx = p.tx_bytes;
        l.hs_ago = p.last_handshake ? (int32_t)((a.now - p.last_handshake) / 1000) : -1;
        l.rx_ago = p.last_rx ? (int32_t)((a.now - p.last_rx) / 1000) : -1;
        /* "connected" = a session that heard from the peer in the last 3 minutes */
        if (p.up && l.rx_ago >= 0 && l.rx_ago < 180) up++;
        rx += p.rx_bytes;
        tx += p.tx_bytes;
    }
    s_st.peers_up = up;
    s_st.rx = rx;
    s_st.tx = tx;
    if (s_st.mode == WG_MODE_CLIENT) s_st.cl_handshake = s_live[0].hs_ago >= 0 && s_live[0].hs_ago < 180;
    unlock();
}

static void worker(void *)
{
    wg_cfg_t *cfg = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
    igd_t *igd = (igd_t *)heap_caps_calloc(1, sizeof(igd_t), MALLOC_CAP_SPIRAM);
    stats_args_t *sa = (stats_args_t *)heap_caps_calloc(1, sizeof(stats_args_t), MALLOC_CAP_SPIRAM);
    lock();
    s_st.running = true;
    s_st.stopping = false;
    s_st.up = false;
    unlock();
    set_msg(false, "Starting...");

    bool up = false, have_igd = false, mapped = false;
    uint16_t mapped_port = 0;
    uint32_t mapped_ip = 0, last_lan = 0;
    int64_t next_retry = 0, next_upnp = 0, next_pub = 0, next_duck = 0, next_resolve = 0, wait_clock = 0;
    char why[96];

    while (cfg && igd && sa && !s_stop) {
        int64_t t = now_s();
        wifi_conn_info_t wi;
        bool wifi = wifi_mgr_conn_info(&wi);
        if (wifi) {
            lock();
            s_st.lan_ip = wi.ip.ip.addr;
            s_st.lan_prefix = (uint8_t)wg_mask_prefix(wi.ip.netmask.addr);
            s_st.lan_net = wi.ip.ip.addr & wi.ip.netmask.addr;
            s_st.lan_dns = wi.dns[0].addr;
            unlock();
        }

        if (s_reload) {
            s_reload = false;
            if (up) {
                down();
                up = false;
                lock();
                s_st.up = false;
                unlock();
            }
            next_retry = 0;
        }

        if (!up) {
            if (t < next_retry) goto wait;
            if (!wifi) {
                set_msg(false, "Waiting for Wi-Fi...");
                goto wait;
            }
            lock();
            *cfg = s_cfg;
            s_st.mode = cfg->mode;
            unlock();
            {
                bool server = cfg->mode == WG_MODE_SERVER;
                if (server && !cfg->have_key) {
                    set_msg(true, "No server key - start it from the screen or the web page");
                    next_retry = t + RETRY_S;
                    goto wait;
                }
                if (!server && !cfg->cl_valid) {
                    set_msg(true, "No client config imported");
                    next_retry = t + RETRY_S;
                    goto wait;
                }
                up_args_t ua = {};
                ua.cfg = cfg;
                ua.sta = (struct netif *)esp_netif_get_netif_impl(wifi_mgr_netif());
                if (!server) {
                    /* the server drops handshakes whose timestamp is older than the last one */
                    if (!time_sync_valid()) {
                        if (!wait_clock) wait_clock = t;
                        if (t - wait_clock < 90) {
                            set_msg(false, "Waiting for the clock (SNTP)...");
                            goto wait;
                        }
                    }
                    set_msg(false, "Looking up %s...", cfg->cl.endpoint);
                    if (!resolve(cfg->cl.endpoint, &ua.ep_ip)) {
                        set_msg(true, "Cannot resolve %s - retrying", cfg->cl.endpoint);
                        next_retry = t + RETRY_S;
                        goto wait;
                    }
                    next_resolve = t + RESOLVE_EVERY_S;
                }
                if (!ua.sta || tcpip_api_call(up_cb, &ua.call) != ERR_OK) {
                    set_msg(true, "Could not start: %s", ua.err[0] ? ua.err : "no Wi-Fi interface");
                    down();
                    next_retry = t + RETRY_S;
                    goto wait;
                }
                up = true;
                last_lan = wi.ip.ip.addr;
                lock();
                s_st.up = true;
                s_st.port = ua.port_out;
                s_st.cl_endpoint_ip = ua.ep_ip;
                if (server) {
                    s_st.tun_ip = wg_ip(cfg->subnet[0], cfg->subnet[1], cfg->subnet[2], 1);
                    s_st.tun_prefix = 24;
                    int n = 0;
                    for (const wg_peer_cfg_t &p : cfg->peers) n += p.used && p.enabled;
                    s_st.peers = n;
                } else {
                    s_st.tun_ip = cfg->cl.addr;
                    s_st.tun_prefix = cfg->cl.prefix;
                    s_st.peers = 1;
                }
                unlock();
                char ip[16];
                wg_ip_str(wi.ip.ip.addr, ip, sizeof(ip));
                if (server) set_msg(false, "Listening on %s:%u", ip, ua.port_out);
                else set_msg(false, "Connecting to %s:%u...", cfg->cl.endpoint, cfg->cl.port);
                if (server) {
                    if (!mapped || mapped_port != cfg->port) next_upnp = t;
                    if (!next_pub) next_pub = t;
                    next_duck = t + 2;
                }
                ESP_LOGI(TAG, "up (%s mode)", server ? "server" : "client");
            }
        } else {
            tcpip_api_call(stats_cb, &sa->call);
            publish_stats(*sa);
            lock();
            *cfg = s_cfg; /* UPnP / DNS settings change without a rebuild */
            unlock();
            if (!wifi) {
                set_msg(true, "Wi-Fi lost - the tunnel waits for it");
                goto wait;
            }
            if (cfg->mode == WG_MODE_SERVER) {
                if (wi.ip.ip.addr != last_lan) {
                    last_lan = wi.ip.ip.addr;
                    next_upnp = t; /* our LAN address changed: forward to the new one */
                }
                /* port forwarding */
                if (!cfg->upnp) {
                    if (mapped && have_igd) upnp_unmap(igd, mapped_port);
                    mapped = false;
                    lock();
                    s_st.upnp = WG_UPNP_OFF;
                    s_st.upnp_msg[0] = 0;
                    unlock();
                } else if (t >= next_upnp) {
                    lock();
                    s_st.upnp = WG_UPNP_SEARCHING;
                    strlcpy(s_st.upnp_msg, "Looking for the router...", sizeof(s_st.upnp_msg));
                    unlock();
                    why[0] = 0;
                    if (!have_igd) have_igd = igd_find(wi.ip.ip.addr, wi.ip.gw.addr, igd, why, sizeof(why));
                    if (have_igd && mapped && mapped_port != cfg->port) {
                        upnp_unmap(igd, mapped_port);
                        mapped = false;
                    }
                    bool ok = have_igd && upnp_map(igd, cfg->port, wi.ip.ip.addr, why, sizeof(why));
                    if (!ok && have_igd && !why[0]) {
                        have_igd = false; /* the router may have moved: search again next time */
                        snprintf(why, sizeof(why), "the router did not answer");
                    }
                    uint32_t wan = ok ? upnp_wan_ip(igd) : 0;
                    mapped = ok;
                    mapped_port = cfg->port;
                    mapped_ip = wi.ip.ip.addr;
                    next_upnp = t + (ok ? UPNP_RENEW_S : 5 * 60);
                    lock();
                    s_st.upnp = ok ? WG_UPNP_MAPPED : have_igd ? WG_UPNP_FAILED : WG_UPNP_NO_ROUTER;
                    if (ok) snprintf(s_st.upnp_msg, sizeof(s_st.upnp_msg), "UDP %u forwarded by the router", cfg->port);
                    else strlcpy(s_st.upnp_msg, why, sizeof(s_st.upnp_msg));
                    if (wan) s_st.wan_ip = wan;
                    s_st.cgnat = s_st.wan_ip && (is_private(s_st.wan_ip) ||
                                                 (s_st.public_ip && s_st.public_ip != s_st.wan_ip));
                    unlock();
                }
                /* public address and DuckDNS */
                if (t >= next_pub) {
                    uint32_t ip = public_ip_lookup();
                    next_pub = t + (ip ? PUBIP_EVERY_S : 5 * 60);
                    lock();
                    bool changed_ip = ip && ip != s_st.public_ip;
                    if (ip) s_st.public_ip = ip;
                    s_st.cgnat = s_st.wan_ip && (is_private(s_st.wan_ip) ||
                                                 (s_st.public_ip && s_st.public_ip != s_st.wan_ip));
                    unlock();
                    if (changed_ip) next_duck = t;
                }
                if (cfg->duck_domain[0] && cfg->duck_token[0] && t >= next_duck) {
                    bool ok = duck_update(cfg->duck_domain, cfg->duck_token);
                    next_duck = t + (ok ? DUCK_EVERY_S : 5 * 60);
                    lock();
                    s_st.ddns = ok ? 1 : -1;
                    unlock();
                }
                char ip[16];
                wg_ip_str(wi.ip.ip.addr, ip, sizeof(ip));
                int up_n;
                lock();
                up_n = s_st.peers_up;
                unlock();
                if (up_n) set_msg(false, "%d client%s connected", up_n, up_n == 1 ? "" : "s");
                else set_msg(false, "Listening on %s:%u", ip, cfg->port);
            } else {
                /* client: follow a dynamic endpoint name */
                uint32_t ep;
                if (t >= next_resolve && !wg_parse_ip(cfg->cl.endpoint, &ep)) {
                    next_resolve = t + RESOLVE_EVERY_S;
                    if (resolve(cfg->cl.endpoint, &ep) && ep != s_st.cl_endpoint_ip) {
                        ep_args_t ea = {};
                        ea.ip = ep;
                        ea.port = cfg->cl.port;
                        tcpip_api_call(ep_cb, &ea.call);
                        lock();
                        s_st.cl_endpoint_ip = ep;
                        unlock();
                    }
                }
                bool hs;
                lock();
                hs = s_st.cl_handshake;
                unlock();
                if (hs) set_msg(false, "Connected to %s", cfg->cl.endpoint);
                else set_msg(false, "Connecting to %s:%u (no handshake yet)...", cfg->cl.endpoint, cfg->cl.port);
            }
        }
    wait:
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }

    lock();
    s_st.stopping = true;
    unlock();
    if (mapped && have_igd) upnp_unmap(igd, mapped_port);
    (void)mapped_ip;
    if (up) down();
    lock();
    s_st.running = s_st.up = s_st.stopping = false;
    s_st.upnp = WG_UPNP_OFF;
    s_st.upnp_msg[0] = 0;
    s_st.peers_up = 0;
    s_st.cl_handshake = false;
    strlcpy(s_st.msg, cfg && igd && sa ? "Stopped" : "Out of memory", sizeof(s_st.msg));
    s_st.msg_bad = !(cfg && igd && sa);
    for (live_t &l : s_live) {
        memset(&l, 0, sizeof(l));
        l.hs_ago = l.rx_ago = -1;
    }
    unlock();
    free(cfg);
    free(igd);
    free(sa);
    ESP_LOGI(TAG, "stopped");
    s_task = nullptr;
    vTaskDeleteWithCaps(nullptr);
}

bool wg_start(char *err, size_t errn)
{
    if (err && errn) err[0] = 0;
    if (s_task) {
        if (s_stop) {
            snprintf(err, errn, "Still stopping, try again in a moment");
            return false;
        }
        return true;
    }
    lock();
    if (s_cfg.mode == WG_MODE_SERVER && !s_cfg.have_key) {
        wg_key_generate(s_cfg.priv, s_pub);
        s_cfg.have_key = true;
        refresh_pub();
        save();
    }
    bool ok = s_cfg.mode == WG_MODE_SERVER || s_cfg.cl_valid;
    unlock();
    if (!ok) {
        snprintf(err, errn, "Import a client config first");
        return false;
    }
    s_stop = false;
    s_reload = false;
    if (xTaskCreatePinnedToCoreWithCaps(worker, "wireguard", TASK_STACK, nullptr, 2, &s_task, 0, MALLOC_CAP_SPIRAM) !=
        pdPASS) {
        s_task = nullptr;
        snprintf(err, errn, "Out of memory (PSRAM)");
        return false;
    }
    return true;
}

void wg_stop(void)
{
    if (!s_task) return;
    s_stop = true;
    lock();
    s_st.stopping = true;
    unlock();
    xTaskNotifyGive(s_task);
}

bool wg_running(void)
{
    return s_task != nullptr;
}

void wg_status(wg_status_t *out)
{
    wifi_conn_info_t wi;
    bool wifi = wifi_mgr_conn_info(&wi);
    lock();
    if (wifi) {
        s_st.lan_ip = wi.ip.ip.addr;
        s_st.lan_prefix = (uint8_t)wg_mask_prefix(wi.ip.netmask.addr);
        s_st.lan_net = wi.ip.ip.addr & wi.ip.netmask.addr;
        s_st.lan_dns = wi.dns[0].addr;
    }
    *out = s_st;
    out->mode = s_cfg.mode;
    if (s_cfg.mode == WG_MODE_SERVER) {
        endpoint_locked(out->endpoint, sizeof(out->endpoint), &out->endpoint_guess);
        if (!s_st.running) {
            int n = 0;
            for (const wg_peer_cfg_t &p : s_cfg.peers) n += p.used && p.enabled;
            out->peers = n;
        }
    } else if (s_cfg.cl_valid) {
        snprintf(out->endpoint, sizeof(out->endpoint), "%s:%u", s_cfg.cl.endpoint, s_cfg.cl.port);
        out->endpoint_guess = false;
    } else {
        out->endpoint[0] = 0;
    }
    if (!s_st.running) out->port = s_cfg.mode == WG_MODE_SERVER ? s_cfg.port : 0;
    unlock();
}

int wg_peers(wg_peer_info_t *out, int max)
{
    int n = 0;
    lock();
    if (s_cfg.mode == WG_MODE_SERVER) {
        static const uint8_t zero[32] = {0};
        for (int i = 0; i < WG_MAX_PEERS && n < max; i++) {
            const wg_peer_cfg_t &p = s_cfg.peers[i];
            if (!p.used) continue;
            wg_peer_info_t &o = out[n++];
            memset(&o, 0, sizeof(o));
            o.slot = i;
            strlcpy(o.name, p.name, sizeof(o.name));
            o.ip = wg_ip(s_cfg.subnet[0], s_cfg.subnet[1], s_cfg.subnet[2], p.host);
            o.enabled = p.enabled;
            o.has_priv = memcmp(p.priv, zero, 32) != 0;
            wg_b64_encode(p.pub, o.pub);
            const live_t &l = s_live[i];
            o.up = l.valid && l.up && l.rx_ago >= 0 && l.rx_ago < 180;
            o.ep_ip = l.valid ? l.ip : 0;
            o.ep_port = l.valid ? l.port : 0;
            o.handshake_ago_s = l.valid ? l.hs_ago : -1;
            o.rx_ago_s = l.valid ? l.rx_ago : -1;
            o.rx = l.rx;
            o.tx = l.tx;
        }
    } else if (s_cfg.cl_valid && max > 0) {
        wg_peer_info_t &o = out[n++];
        memset(&o, 0, sizeof(o));
        strlcpy(o.name, "Server", sizeof(o.name));
        o.ip = s_st.cl_endpoint_ip;
        o.enabled = true;
        wg_b64_encode(s_cfg.cl.peer_pub, o.pub);
        const live_t &l = s_live[0];
        o.up = l.valid && l.up && l.rx_ago >= 0 && l.rx_ago < 180;
        o.ep_ip = l.valid ? l.ip : s_st.cl_endpoint_ip;
        o.ep_port = l.valid ? l.port : s_cfg.cl.port;
        o.handshake_ago_s = l.valid ? l.hs_ago : -1;
        o.rx_ago_s = l.valid ? l.rx_ago : -1;
        o.rx = l.rx;
        o.tx = l.tx;
    }
    unlock();
    return n;
}

/* ---------------- QR ---------------- */

int wg_qr(const char *text, uint8_t *qr)
{
    uint8_t *tmp = (uint8_t *)heap_caps_malloc(qrcodegen_BUFFER_LEN_MAX, MALLOC_CAP_SPIRAM);
    if (!tmp) return 0;
    bool ok = qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_LOW, qrcodegen_VERSION_MIN, 25, qrcodegen_Mask_AUTO,
                                   true);
    free(tmp);
    return ok ? qrcodegen_getSize(qr) : 0;
}

bool wg_qr_module(const uint8_t *qr, int x, int y)
{
    return qrcodegen_getModule(qr, x, y);
}
