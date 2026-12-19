#pragma once

#include <cstdint>

/* microSD card in the LilyGO T-HMI slot: SDMMC host, 1-bit bus
   (CLK = GPIO12, CMD = GPIO11, D0 = GPIO13), mounted at SDCARD_MOUNT when it
   holds a FAT filesystem. Every card operation runs in a short-lived worker
   task, so the UI only starts it and polls sdcard_status(). */

#define SDCARD_MOUNT "/sdcard"

typedef enum {
    SD_ST_UNKNOWN,    /* not probed yet */
    SD_ST_PROBING,    /* initializing the card / mounting */
    SD_ST_NO_CARD,    /* nothing answered on the bus */
    SD_ST_READY,      /* card found (mounted if `mounted`) */
    SD_ST_FORMATTING, /* format in progress, see `progress` */
    SD_ST_ERROR,      /* last operation failed, see `msg` */
} sd_state_t;

typedef struct {
    sd_state_t state;
    bool mounted;
    char name[8];       /* product name from the CID */
    int mfg_id;         /* manufacturer id from the CID (0x1B = Samsung) */
    char type[8];       /* "SDSC", "SDHC/XC" or "MMC" */
    uint64_t capacity;  /* raw card size in bytes */
    int freq_khz;       /* bus clock actually in use */
    char fs[20];        /* "FAT32", "exFAT", "NTFS", "none"... */
    uint32_t cluster;   /* cluster size in bytes (mounted only) */
    uint64_t total;     /* filesystem size in bytes (mounted only) */
    uint64_t free;      /* free bytes (mounted only) */
    int progress;       /* 0..100 while formatting */
    char msg[64];       /* result of the last operation */
} sd_status_t;

void sdcard_status(sd_status_t *out);
bool sdcard_busy(void);
/* Human-readable manufacturer for a CID manufacturer id, or nullptr. */
const char *sdcard_vendor(int mfg_id);

/* (Re)initializes the card and mounts it if it holds FAT. Returns false if busy. */
bool sdcard_probe_async(void);
/* Erases the partition table and quick-formats the whole card as one FAT32
   partition (MBR, 4 MiB aligned, 2 FATs, Windows-style cluster size), then
   mounts it. Returns false if busy. */
bool sdcard_format_fat32_async(void);
