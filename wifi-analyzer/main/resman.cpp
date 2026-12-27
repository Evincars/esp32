#include "resman.h"

#include "esp_heap_caps.h"

#include "flights.h"
#include "ftp_server.h"
#include "repeater.h"
#include "rogue_ap.h"
#include "sniffer.h"
#include "spectrum.h"
#include "ssh_server.h"
#include "web_server.h"
#include "wifi_csi.h"

typedef struct {
    res_item_t item;
    bool (*running)(void);
    void (*stop)(void);
} entry_t;

static bool csi_running(void) { return wifi_csi_running(); }

static const entry_t TABLE[RES_COUNT] = {
    {{RES_SNIFFER, "Sniffer", "sniffer"}, sniffer_running, sniffer_stop},
    {{RES_FTP, "FTP server", "ftp"}, ftp_server_running, ftp_server_stop},
    {{RES_SSH, "SSH server", "ssh"}, ssh_server_running, ssh_server_stop},
    {{RES_WEB, "Web server", "web"}, web_server_running, web_server_stop},
    {{RES_ROGUE, "Rogue AP", "rogue"}, rogue_ap_running, rogue_ap_stop},
    {{RES_REPEATER, "Repeater", "repeater"}, repeater_running, repeater_stop},
    {{RES_SPECTRUM, "Spectrum", "spectrum"}, spectrum_running, spectrum_stop},
    {{RES_CSI, "CSI radar", "csi"}, csi_running, wifi_csi_stop},
    {{RES_FLIGHTS, "Flight radar", "flights"}, flights_running, flights_stop},
};

const res_item_t *resman_item(res_id_t id)
{
    if (id < 0 || id >= RES_COUNT) return nullptr;
    return &TABLE[id].item;
}

bool resman_is_running(res_id_t id)
{
    if (id < 0 || id >= RES_COUNT) return false;
    return TABLE[id].running();
}

void resman_stop(res_id_t id)
{
    if (id < 0 || id >= RES_COUNT) return;
    if (TABLE[id].running()) TABLE[id].stop();
}

int resman_running(res_item_t *out, int max, res_id_t except)
{
    int n = 0;
    for (int i = 0; i < RES_COUNT && n < max; i++) {
        if ((res_id_t)i == except) continue;
        if (TABLE[i].running()) out[n++] = TABLE[i].item;
    }
    return n;
}

size_t resman_free_internal(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

size_t resman_largest_internal(void)
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

bool resman_low(size_t need)
{
    /* need a contiguous block for the stack plus headroom for the rest */
    return resman_largest_internal() < need || resman_free_internal() < need + 8192;
}
