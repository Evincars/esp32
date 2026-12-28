/* Helpers around the WireGuard core: keys, and routes for the route hook. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct netif;

#define WG_ROUTE_MAX 4

/* New Curve25519 key pair (hardware RNG). */
void wg_key_generate(uint8_t priv[32], uint8_t pub[32]);
/* Public key of a private key; false for an all-zero/invalid key. */
bool wg_key_public(const uint8_t priv[32], uint8_t pub[32]);
/* Random 32-byte preshared key. */
void wg_key_psk(uint8_t psk[32]);

/* Destinations (network byte order, net & mask) to send through `netif`;
   n = 0 clears them. `skip` (the tunnel endpoint) is never routed in. Call in
   the tcpip thread. */
void wg_route_set(struct netif *netif, const uint32_t *net, const uint32_t *mask, int n, uint32_t skip);

#ifdef __cplusplus
}
#endif
