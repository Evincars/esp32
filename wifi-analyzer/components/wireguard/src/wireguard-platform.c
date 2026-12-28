/* Platform glue for the WireGuard core (ESP-IDF 6, no mbedtls):
   the hardware RNG is a CSPRNG while the radio is on, which it always is here. */
#include "wireguard-platform.h"

#include <stdlib.h>
#include <sys/time.h>
#include <lwip/sys.h>
#include <esp_random.h>

#include "crypto.h"

esp_err_t wireguard_platform_init() {
	return ESP_OK;
}

void wireguard_random_bytes(void *bytes, size_t size) {
	esp_fill_random(bytes, size);
}

uint32_t wireguard_sys_now() {
	return sys_now();
}

void wireguard_tai64n_now(uint8_t *output) {
	// See https://cr.yp.to/libtai/tai64.html
	// 64 bit seconds from 1970 = 8 bytes, 32 bit nano seconds from current second
	struct timeval tv;
	gettimeofday(&tv, NULL);
	uint64_t seconds = 0x400000000000000aULL + tv.tv_sec;
	uint32_t nanos = tv.tv_usec * 1000;
	U64TO8_BIG(output + 0, seconds);
	U32TO8_BIG(output + 8, nanos);
}

bool wireguard_is_under_load() {
	return false;
}
