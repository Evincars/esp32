#pragma once

/* File-system helpers shared by the web file browser and the SSH console. They
   work on both drives (/flash = LittleFS, /sdcard = FAT). Call them only from a
   task whose stack is in internal RAM: /flash disables the flash cache. */

/* Deletes a file, or a folder with everything in it. Returns 0, or -1 with errno
   set at the first entry that could not be removed. */
int fs_remove_tree(const char *path);
