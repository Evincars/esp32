#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_partition.h"

/* The whole internal flash chip as a list of regions, in address order: the
   second-stage bootloader and the partition table (which are not partitions, so
   esp_partition_find() never returns them) followed by every partition. Shared
   by the web Files tab and the on-device Files screen. */

#define FLASHMAP_MAX 24
#define FLASHMAP_BOOT "bootloader"
#define FLASHMAP_TABLE "part. table"

typedef struct {
    char label[17];
    const char *type;         /* "app", "data" or "boot" */
    const char *sub;          /* "factory", "nvs", "littlefs", "2nd stage", ... */
    uint32_t addr, size;
    int64_t used;             /* bytes really occupied, -1 when it cannot be told */
    const esp_partition_t *p; /* nullptr for the bootloader and the table */
} flash_region_t;

/* Returns the number of regions. `chip` receives the flash size in bytes.
   with_used = also work out the occupied bytes (reads the flash). */
int flashmap_list(flash_region_t *out, int max, uint32_t *chip, bool with_used);

bool flashmap_find(const char *label, flash_region_t *out);

const char *flashmap_subtype(const esp_partition_t *p);
