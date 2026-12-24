#pragma once

#include <cstddef>

/* Internal-flash filesystem: the 2 MB "storage" SPIFFS partition, mounted at
   FLASHFS_MOUNT. Used by the Files browser and as an alternative capture target
   to the SD card. SPIFFS has a flat namespace but the VFS presents paths, so a
   file called "captures/x.pcap" shows up as a nested entry in the browser. */

#define FLASHFS_MOUNT "/flash"

/* Mounts (formatting on first use). Safe to call more than once. */
bool flashfs_mount(void);
bool flashfs_mounted(void);

/* Total / used bytes; false if not mounted. */
bool flashfs_info(size_t *total, size_t *used);
