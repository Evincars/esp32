#pragma once

#include <cstddef>

/* Internal-flash filesystem: the "storage" partition (LittleFS), mounted at
   FLASHFS_MOUNT. Used by the Files browser and as an alternative capture target
   to the SD card. LittleFS has real directories, like the FAT on the card: a
   folder has to exist (mkdir) before a file can be created in it.
   Every access disables the flash cache, so a task whose stack is in PSRAM must
   not touch it directly (see cli.cpp for the hand-over to a helper task). */

#define FLASHFS_MOUNT "/flash"
#define FLASHFS_LABEL "storage"

/* Mounts (formatting when there is no LittleFS on it yet). Safe to call more than once. */
bool flashfs_mount(void);
bool flashfs_mounted(void);

/* Erases everything and leaves an empty, mounted filesystem. No file may be open. */
bool flashfs_format(void);

/* Total / used bytes; false if not mounted. */
bool flashfs_info(size_t *total, size_t *used);
