#include "flashmap.h"

#include <algorithm>
#include <cstring>

#include "esp_app_format.h"
#include "esp_flash.h"
#include "flashfs.h"
#include "nvs.h"
#include "sdkconfig.h"

#define TABLE_SIZE 0x1000 /* one flash sector */

const char *flashmap_subtype(const esp_partition_t *p)
{
    if (p->type == ESP_PARTITION_TYPE_APP) {
        if (p->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY) return "factory";
        if (p->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN && p->subtype <= ESP_PARTITION_SUBTYPE_APP_OTA_MAX)
            return "ota";
        if (p->subtype == ESP_PARTITION_SUBTYPE_APP_TEST) return "test";
        return "app";
    }
    switch (p->subtype) {
    case ESP_PARTITION_SUBTYPE_DATA_OTA: return "otadata";
    case ESP_PARTITION_SUBTYPE_DATA_PHY: return "phy";
    case ESP_PARTITION_SUBTYPE_DATA_NVS: return "nvs";
    case ESP_PARTITION_SUBTYPE_DATA_NVS_KEYS: return "nvskeys";
    case ESP_PARTITION_SUBTYPE_DATA_COREDUMP: return "coredump";
    case ESP_PARTITION_SUBTYPE_DATA_SPIFFS: return "spiffs";
    case ESP_PARTITION_SUBTYPE_DATA_LITTLEFS: return "littlefs";
    case ESP_PARTITION_SUBTYPE_DATA_FAT: return "fat";
    default: return "data";
    }
}

/* Length of the firmware image at `addr`: header, segments, checksum padding and
   the appended SHA-256. -1 when there is no valid image. */
static int64_t image_len(uint32_t addr, uint32_t limit)
{
    esp_image_header_t h;
    if (esp_flash_read(nullptr, &h, addr, sizeof(h)) != ESP_OK || h.magic != ESP_IMAGE_HEADER_MAGIC ||
        h.segment_count > ESP_IMAGE_MAX_SEGMENTS)
        return -1;
    uint32_t off = sizeof(h);
    for (int i = 0; i < h.segment_count; i++) {
        esp_image_segment_header_t s;
        if (off + sizeof(s) > limit || esp_flash_read(nullptr, &s, addr + off, sizeof(s)) != ESP_OK) return -1;
        if (s.data_len > limit - off - sizeof(s)) return -1;
        off += sizeof(s) + s.data_len;
    }
    off = (off + 16) & ~15u; /* one checksum byte, padded to 16 */
    if (h.hash_appended) off += 32;
    return off <= limit ? off : -1;
}

/* Small raw regions: everything up to the last programmed (non-0xFF) byte. */
static int64_t raw_used(uint32_t addr, uint32_t size)
{
    if (size > 0x10000) return -1;
    uint8_t b[128];
    int64_t used = 0;
    for (uint32_t o = 0; o < size; o += sizeof(b)) {
        uint32_t n = std::min<uint32_t>(sizeof(b), size - o);
        if (esp_flash_read(nullptr, b, addr + o, n) != ESP_OK) return -1;
        for (uint32_t i = 0; i < n; i++)
            if (b[i] != 0xFF) used = o + i + 1;
    }
    return used;
}

static int64_t region_used(const flash_region_t &r)
{
    if (!r.p) return !strcmp(r.label, FLASHMAP_BOOT) ? image_len(r.addr, r.size) : raw_used(r.addr, r.size);
    if (r.p->encrypted) return -1;
    if (r.p->type == ESP_PARTITION_TYPE_APP) {
        int64_t n = image_len(r.addr, r.size);
        return n < 0 ? 0 : n; /* no image = an empty slot */
    }
    switch (r.p->subtype) {
    case ESP_PARTITION_SUBTYPE_DATA_NVS: {
        nvs_stats_t st;
        if (nvs_get_stats(r.p->label, &st) != ESP_OK || !st.total_entries) return -1;
        return (int64_t)r.size * st.used_entries / st.total_entries;
    }
    case ESP_PARTITION_SUBTYPE_DATA_SPIFFS:
    case ESP_PARTITION_SUBTYPE_DATA_LITTLEFS:
    case ESP_PARTITION_SUBTYPE_DATA_FAT: {
        size_t total = 0, used = 0;
        return !strcmp(r.p->label, FLASHFS_LABEL) && flashfs_info(&total, &used) ? (int64_t)used : -1;
    }
    default: return raw_used(r.addr, r.size);
    }
}

int flashmap_list(flash_region_t *out, int max, uint32_t *chip, bool with_used)
{
    int n = 0;
    auto add = [&](const char *label, const char *type, const char *sub, uint32_t addr, uint32_t size,
                   const esp_partition_t *p) {
        if (n >= max) return;
        flash_region_t &r = out[n++];
        strlcpy(r.label, label, sizeof(r.label));
        r.type = type;
        r.sub = sub;
        r.addr = addr;
        r.size = size;
        r.used = -1;
        r.p = p;
    };
    add(FLASHMAP_BOOT, "boot", "2nd stage", CONFIG_BOOTLOADER_OFFSET_IN_FLASH,
        CONFIG_PARTITION_TABLE_OFFSET - CONFIG_BOOTLOADER_OFFSET_IN_FLASH, nullptr);
    add(FLASHMAP_TABLE, "boot", "table", CONFIG_PARTITION_TABLE_OFFSET, TABLE_SIZE, nullptr);
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    while (it) { /* esp_partition_next() releases the iterator at the end */
        const esp_partition_t *p = esp_partition_get(it);
        add(p->label, p->type == ESP_PARTITION_TYPE_APP ? "app" : "data", flashmap_subtype(p), p->address, p->size, p);
        it = esp_partition_next(it);
    }
    std::sort(out, out + n, [](const flash_region_t &a, const flash_region_t &b) { return a.addr < b.addr; });
    if (chip) {
        uint32_t c = 0;
        esp_flash_get_size(nullptr, &c);
        if (n) c = std::max(c, out[n - 1].addr + out[n - 1].size);
        *chip = c;
    }
    if (with_used)
        for (int i = 0; i < n; i++) out[i].used = region_used(out[i]);
    return n;
}

bool flashmap_find(const char *label, flash_region_t *out)
{
    flash_region_t r[FLASHMAP_MAX];
    int n = flashmap_list(r, FLASHMAP_MAX, nullptr, false);
    for (int i = 0; i < n; i++)
        if (!strcmp(r[i].label, label)) {
            *out = r[i];
            return true;
        }
    return false;
}
