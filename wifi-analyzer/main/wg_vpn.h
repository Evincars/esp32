#pragma once

#include <cstddef>
#include <cstdint>

#include "wg_conf.h"

/* WireGuard VPN on the board.

   Server mode: the board listens on a UDP port in your LAN; phones and laptops
   connect to it from anywhere and reach the whole LAN through it (NAT from the
   tunnel into the Wi-Fi network, like the repeater does for its clients). Each
   client gets a 10.x.y.N address, a key pair made here and a config / QR code.
   The router's port is opened by UPnP when it allows that; the public address
   comes from DuckDNS, a host name you set, or the detected public IP.

   Client mode: the board dials out to a WireGuard server you already have
   (a VPS or your router) from an imported wg-quick config - the way in when
   your internet line is behind carrier-grade NAT. It routes the server's
   AllowedIPs into the tunnel and can share its LAN with the other side.

   The tunnel itself runs in the lwIP thread; a small task does the slow parts
   (name lookups, UPnP, public IP, DuckDNS). Settings live in NVS ("wg"). */

#define WG_MAX_PEERS 8

typedef enum { WG_MODE_SERVER = 0, WG_MODE_CLIENT = 1 } wg_mode_t;
typedef enum { WG_DNS_ROUTER = 0, WG_DNS_NONE = 1, WG_DNS_CLOUDFLARE = 2, WG_DNS_QUAD9 = 3 } wg_dns_t;

typedef struct {
    bool used;
    bool enabled;
    char name[20];
    uint8_t host; /* last octet in the tunnel subnet */
    uint8_t pub[32];
    uint8_t priv[32]; /* made here so the config can be shown again; zero if imported */
    uint8_t psk[32];
    int64_t created; /* unix time */
} wg_peer_cfg_t;

typedef struct {
    uint8_t mode;
    bool autostart;
    /* server */
    uint8_t priv[32];
    bool have_key;
    uint16_t port;
    uint8_t subnet[3]; /* tunnel is subnet.0/24, the board is .1 */
    bool upnp;
    bool lan_access;   /* NAT from the tunnel into the LAN */
    bool full_tunnel;  /* client configs send all traffic (0.0.0.0/0) */
    uint8_t dns;       /* wg_dns_t */
    char host[64];     /* public name for the configs, "" = automatic */
    char duck_domain[48];
    char duck_token[48];
    wg_peer_cfg_t peers[WG_MAX_PEERS];
    /* client */
    bool cl_valid;
    wg_client_conf_t cl;
    bool cl_share_lan; /* NAT from the tunnel into this LAN */
} wg_cfg_t;

typedef enum { WG_UPNP_OFF, WG_UPNP_SEARCHING, WG_UPNP_MAPPED, WG_UPNP_NO_ROUTER, WG_UPNP_FAILED } wg_upnp_t;

typedef struct {
    bool running;   /* task alive (started) */
    bool up;        /* interface up */
    bool stopping;
    uint8_t mode;
    char msg[96];
    bool msg_bad;
    uint16_t port;      /* listening (server) / local (client) UDP port */
    uint32_t tun_ip;
    uint8_t tun_prefix;
    uint32_t lan_ip, lan_net;
    uint8_t lan_prefix;
    uint32_t lan_dns;
    char pub[45];       /* the board's public key */
    /* server reachability */
    uint32_t public_ip;   /* as seen from the internet, 0 = unknown */
    uint32_t wan_ip;      /* the router's WAN address (UPnP), 0 = unknown */
    uint8_t upnp;         /* wg_upnp_t */
    char upnp_msg[64];
    bool cgnat;           /* the router's WAN address is not a public one */
    int8_t ddns;          /* 0 off, 1 updated, -1 failed */
    char endpoint[80];    /* what the client configs dial: host:port */
    bool endpoint_guess;  /* no public name/IP known yet */
    /* client */
    uint32_t cl_endpoint_ip;
    bool cl_handshake;
    /* totals */
    int peers;            /* configured (server) */
    int peers_up;         /* with a session now */
    uint64_t rx, tx;
} wg_status_t;

typedef struct {
    int slot;
    char name[20];
    uint32_t ip;
    bool enabled;
    bool has_priv;
    bool up;
    uint32_t ep_ip;
    uint16_t ep_port;
    int32_t handshake_ago_s; /* -1 never */
    int32_t rx_ago_s;        /* -1 never */
    uint64_t rx, tx;
    char pub[45];
} wg_peer_info_t;

void wg_init(void);

/* A copy of the settings (keys included). */
void wg_cfg_get(wg_cfg_t *out);

/* Start/stop the tunnel. Start makes the server key on first use and returns
   at once; the task waits for Wi-Fi (and the clock, in client mode). These and
   all setters write NVS: call them from the UI or httpd task only. */
bool wg_start(char *err, size_t errn);
void wg_stop(void);
bool wg_running(void);
void wg_status(wg_status_t *out);
/* Server peers (client mode: the one server, slot 0). */
int wg_peers(wg_peer_info_t *out, int max);

/* Server clients. Add returns the slot or -1. */
int wg_peer_add(const char *name, char *err, size_t errn);
bool wg_peer_del(int slot);
bool wg_peer_enable(int slot, bool on);
bool wg_peer_rename(int slot, const char *name);
/* Client config text for a slot (needs the stored private key). */
bool wg_peer_conf(int slot, char *out, size_t n);

/* Settings; a running tunnel is rebuilt where needed. */
bool wg_set_mode(int mode);
void wg_set_autostart(bool on);
bool wg_set_port(int port);
bool wg_set_subnet(int a, int b, int c);
void wg_set_upnp(bool on);
void wg_set_lan_access(bool on);
void wg_set_full_tunnel(bool on);
void wg_set_dns(int dns);
void wg_set_host(const char *host);
void wg_set_duckdns(const char *domain, const char *token);
/* New server key: every client config has to be handed out again. */
void wg_regen_key(void);

/* Client mode: imports a wg-quick config. Without a PrivateKey one is made and
   the board's public key has to be added on the server (see wg_status().pub). */
bool wg_client_import(const char *text, char *err, size_t errn);
void wg_client_share_lan(bool on);
void wg_client_forget(void);

/* QR code of `text` into `qr` (qrcodegen buffer, qrcodegen_BUFFER_LEN_MAX bytes);
   returns the side in modules, 0 on failure. */
int wg_qr(const char *text, uint8_t *qr);
bool wg_qr_module(const uint8_t *qr, int x, int y);
