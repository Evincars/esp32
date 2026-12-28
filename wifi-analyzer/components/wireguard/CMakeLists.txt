# WireGuard core for lwIP, from esp_wireguard / wireguard-lwip (BSD-3-Clause,
# see LICENSE; x25519 is MIT, see src/crypto/refc/x25519-license.txt), trimmed
# to the parts used here and adapted for ESP-IDF 6 (see the "(added)",
# "(changed)" and "(fixed)" notes in the sources).
idf_component_register(
    SRCS "src/crypto.c"
         "src/wireguard.c"
         "src/wireguardif.c"
         "src/wireguard-platform.c"
         "src/wg_extra.c"
         "src/crypto/refc/blake2s.c"
         "src/crypto/refc/chacha20.c"
         "src/crypto/refc/chacha20poly1305.c"
         "src/crypto/refc/poly1305-donna.c"
         "src/crypto/refc/x25519.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES lwip esp_hw_support
    PRIV_REQUIRES log heap)

# third-party C: keep its warnings visible but non-fatal; -O2 for the crypto
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error -O2 -fstack-usage)
