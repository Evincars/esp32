/* Injected into lwIP (ESP_IDF_LWIP_HOOK_FILENAME, see the project CMakeLists):
   routes the client tunnel's AllowedIPs to the WireGuard interface. lwIP only
   routes by interface subnet and a default route; this hook is asked after the
   subnets and before the default (src == NULL), and falls back to IDF's own
   source-address hook for everything else. */
#pragma once

#include "lwip/ip4_addr.h"

#ifdef __cplusplus
extern "C" {
#endif
struct netif;
struct netif *wg_ip4_route_src_hook(const ip4_addr_t *src, const ip4_addr_t *dest);
#ifdef __cplusplus
}
#endif

#undef LWIP_HOOK_IP4_ROUTE_SRC
#define LWIP_HOOK_IP4_ROUTE_SRC wg_ip4_route_src_hook
