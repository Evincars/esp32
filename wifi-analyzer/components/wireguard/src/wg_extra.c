#include "wg_extra.h"

#include <string.h>

#include "esp_random.h"
#include "lwip/netif.h"
#include "lwip_default_hooks.h"

#include "crypto.h"

static struct netif *s_rt_netif;
static uint32_t s_rt_net[WG_ROUTE_MAX], s_rt_mask[WG_ROUTE_MAX];
static uint32_t s_rt_skip;
static int s_rt_n;

void wg_key_generate(uint8_t priv[32], uint8_t pub[32])
{
    do {
        esp_fill_random(priv, 32);
        priv[0] &= 248;
        priv[31] = (priv[31] & 127) | 64;
    } while (!wg_key_public(priv, pub));
}

bool wg_key_public(const uint8_t priv[32], uint8_t pub[32])
{
    static const uint8_t basepoint[32] = {9};
    static const uint8_t zero[32] = {0};
    if (!memcmp(priv, zero, 32)) return false;
    return x25519(pub, priv, basepoint, 1) == 0;
}

void wg_key_psk(uint8_t psk[32])
{
    esp_fill_random(psk, 32);
}

void wg_route_set(struct netif *netif, const uint32_t *net, const uint32_t *mask, int n, uint32_t skip)
{
    if (n > WG_ROUTE_MAX) n = WG_ROUTE_MAX;
    s_rt_n = 0;
    for (int i = 0; i < n; i++) {
        s_rt_mask[i] = mask[i];
        s_rt_net[i] = net[i] & mask[i];
    }
    s_rt_skip = skip;
    s_rt_netif = n ? netif : NULL;
    s_rt_n = n;
}

struct netif *wg_ip4_route_src_hook(const ip4_addr_t *src, const ip4_addr_t *dest)
{
    if (src == NULL && s_rt_n && s_rt_netif && netif_is_up(s_rt_netif)) {
        uint32_t d = ip4_addr_get_u32(dest);
        /* never multicast/broadcast, never the tunnel's own endpoint */
        if (d != s_rt_skip && d != IPADDR_BROADCAST && !ip4_addr_ismulticast(dest)) {
            for (int i = 0; i < s_rt_n; i++)
                if ((d & s_rt_mask[i]) == s_rt_net[i]) return s_rt_netif;
        }
    }
    return ip4_route_src_hook(src, dest);
}
