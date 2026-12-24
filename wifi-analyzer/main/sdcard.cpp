#include "sdcard.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sd_protocol_defs.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sdcard";

/* T-HMI microSD slot (Xinyuan-LilyGO/T-HMI pins.h: SDIO_SCLK/CMD/DATA0). */
#define SD_PIN_CLK GPIO_NUM_12
#define SD_PIN_CMD GPIO_NUM_11
#define SD_PIN_D0 GPIO_NUM_13

/* New partition starts at 4 MiB, the data area is aligned to 4 MiB as well:
   SD cards erase/program in multi-MB allocation units, so this keeps clusters
   from straddling them (same idea as the SD Association formatter). */
#define PART_START_LBA 8192u
#define DATA_ALIGN_SECTORS 8192u

#define WORK_BUF_PSRAM (128 * 1024)
#define WORK_BUF_INTERNAL (16 * 1024)

typedef enum { OP_PROBE, OP_FORMAT } op_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static sd_status_t s_st;           /* guarded by s_mux */
static volatile bool s_busy;
static sdmmc_card_t *s_card;       /* owned by the worker task while s_busy */
static bool s_mounted;
static BYTE s_pdrv = FF_DRV_NOT_USED; /* FatFs drive while mounted */

/* raw diskio used only while formatting (counts written sectors for progress) */
static sdmmc_card_t *s_raw_card;
static std::atomic<uint32_t> s_written;
static std::atomic<uint32_t> s_expected;

/* ---------------- shared card I/O (lock + internal DMA buffer) ---------------- */

static SemaphoreHandle_t s_io_mux;
static void *s_io_buf;

/* Lazy, thread-safe one-time init of the I/O mutex and DMA buffer. */
static void sd_io_init(void)
{
    static std::atomic<bool> done{false};
    static portMUX_TYPE init_mux = portMUX_INITIALIZER_UNLOCKED;
    if (done.load()) return;
    portENTER_CRITICAL(&init_mux);
    if (!done.load()) {
        if (!s_io_mux) s_io_mux = xSemaphoreCreateMutex();
        done.store(true);
    }
    portEXIT_CRITICAL(&init_mux);
    /* allocate the buffer outside the critical section (heap_caps can block) */
    if (!s_io_buf) {
        void *b = heap_caps_aligned_alloc(64, SDCARD_IO_BUF, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        /* publish atomically-ish: only one allocation wins, free the loser */
        portENTER_CRITICAL(&init_mux);
        if (!s_io_buf) { s_io_buf = b; b = nullptr; }
        portEXIT_CRITICAL(&init_mux);
        if (b) free(b);
    }
}

bool sdcard_io_lock(uint32_t timeout_ms)
{
    sd_io_init();
    if (!s_io_mux) return false;
    TickType_t ticks = timeout_ms == portMAX_DELAY ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(s_io_mux, ticks) == pdTRUE;
}

void sdcard_io_unlock(void)
{
    if (s_io_mux) xSemaphoreGive(s_io_mux);
}

void *sdcard_io_buf(size_t *size_out)
{
    if (size_out) *size_out = SDCARD_IO_BUF;
    return s_io_buf;
}

/* ---------------- status helpers ---------------- */

static void set_state(sd_state_t st, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_state(sd_state_t st, const char *fmt, ...)
{
    char msg[sizeof(s_st.msg)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    portENTER_CRITICAL(&s_mux);
    s_st.state = st;
    memcpy(s_st.msg, msg, sizeof(msg));
    portEXIT_CRITICAL(&s_mux);
}

void sdcard_status(sd_status_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_st;
    portEXIT_CRITICAL(&s_mux);
    if (out->state == SD_ST_FORMATTING && s_expected) {
        uint32_t p = (uint32_t)((uint64_t)s_written.load() * 100 / s_expected.load());
        out->progress = p > 99 ? 99 : (int)p;
    }
}

bool sdcard_busy(void)
{
    return s_busy;
}

const char *sdcard_vendor(int id)
{
    switch (id) {
    case 0x01: return "Panasonic";
    case 0x02: return "Toshiba";
    case 0x03: return "SanDisk";
    case 0x1B: return "Samsung";
    case 0x1D: return "ADATA";
    case 0x27: return "Phison";
    case 0x28: return "Lexar";
    case 0x31: return "Silicon Power";
    case 0x41: return "Kingston";
    case 0x74: return "Transcend";
    case 0x76: return "Patriot";
    case 0x82: return "Sony";
    case 0x9C: return "Angelbird";
    case 0x9F: return "Kingston";
    default: return nullptr;
    }
}

/* ---------------- card lifecycle ---------------- */

static void unmount_card(void)
{
    if (!s_mounted) return;
    char drv[3] = {(char)('0' + s_pdrv), ':', 0};
    f_mount(nullptr, drv, 0);
    esp_vfs_fat_unregister_path(SDCARD_MOUNT);
    ff_diskio_unregister(s_pdrv);
    s_pdrv = FF_DRV_NOT_USED;
    s_mounted = false;
}

/* Unmounts and shuts the host down, so the next operation starts clean. */
static void release_card(void)
{
    if (!s_card) return;
    unmount_card();
    sdmmc_host_deinit_slot(s_card->host.slot);
    free(s_card);
    s_card = nullptr;
}

static esp_err_t init_card(int freq_khz)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_1;
    host.max_freq_khz = freq_khz;
    host.flags &= ~SDMMC_HOST_FLAG_DDR;

    sdmmc_slot_config_t slot = {};
    slot.clk = SD_PIN_CLK;
    slot.cmd = SD_PIN_CMD;
    slot.d0 = SD_PIN_D0;
    slot.d1 = slot.d2 = slot.d3 = GPIO_NUM_NC;
    slot.d4 = slot.d5 = slot.d6 = slot.d7 = GPIO_NUM_NC;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.width = 1;
    slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    auto *card = (sdmmc_card_t *)heap_caps_calloc(1, sizeof(sdmmc_card_t), MALLOC_CAP_INTERNAL);
    if (!card) return ESP_ERR_NO_MEM;
    esp_err_t err = sdmmc_host_init();
    if (err == ESP_OK) {
        err = sdmmc_host_init_slot(host.slot, &slot);
        if (err == ESP_OK) {
            err = sdmmc_card_init(&host, card);
            if (err != ESP_OK) sdmmc_host_deinit_slot(host.slot);
        }
    }
    if (err != ESP_OK) {
        free(card);
        return err;
    }
    s_card = card;
    ESP_LOGI(TAG, "card %s, %llu MB, %d kHz", card->cid.name,
             (unsigned long long)card->csd.capacity * card->csd.sector_size / (1024 * 1024), card->real_freq_khz);
    return ESP_OK;
}

/* Tries high speed first, then the 20 MHz default (long or noisy traces). */
static esp_err_t init_card_any(void)
{
    esp_err_t err = init_card(SDMMC_FREQ_HIGHSPEED);
    if (err != ESP_OK && err != ESP_ERR_NO_MEM) err = init_card(SDMMC_FREQ_DEFAULT);
    return err;
}

static void fill_card_info(void)
{
    sdmmc_card_t *c = s_card;
    portENTER_CRITICAL(&s_mux);
    memcpy(s_st.name, c->cid.name, sizeof(s_st.name));
    s_st.name[sizeof(s_st.name) - 1] = 0;
    s_st.mfg_id = c->cid.mfg_id;
    uint64_t cap = (uint64_t)c->csd.capacity * c->csd.sector_size;
    const char *type = c->is_mmc                       ? "MMC"
                       : !(c->ocr & SD_OCR_SDHC_CAP)    ? "SDSC"
                       : cap > 32ull * 1024 * 1024 * 1024 ? "SDXC"
                                                         : "SDHC";
    strncpy(s_st.type, type, sizeof(s_st.type) - 1);
    s_st.capacity = cap;
    s_st.freq_khz = c->real_freq_khz;
    portEXIT_CRITICAL(&s_mux);
}

static void clear_fs_info(const char *fs)
{
    portENTER_CRITICAL(&s_mux);
    s_st.mounted = false;
    strncpy(s_st.fs, fs, sizeof(s_st.fs) - 1);
    s_st.fs[sizeof(s_st.fs) - 1] = 0;
    s_st.cluster = 0;
    s_st.total = s_st.free = 0;
    portEXIT_CRITICAL(&s_mux);
}

/* Mounts the card at SDCARD_MOUNT (never formats) and records FAT type and free space. */
static esp_err_t mount_card(void)
{
    BYTE pdrv = FF_DRV_NOT_USED;
    if (ff_diskio_get_drive(&pdrv) != ESP_OK || pdrv == FF_DRV_NOT_USED) return ESP_ERR_NO_MEM;
    ff_diskio_register_sdmmc(pdrv, s_card);
    char drv[3] = {(char)('0' + pdrv), ':', 0};
    esp_vfs_fat_conf_t conf = {};
    conf.base_path = SDCARD_MOUNT;
    conf.fat_drive = drv;
    conf.max_files = 4;
    FATFS *fs = nullptr;
    esp_err_t err = esp_vfs_fat_register(&conf, &fs);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ff_diskio_unregister(pdrv);
        return err;
    }
    FRESULT res = f_mount(fs, drv, 1);
    if (res != FR_OK) {
        ESP_LOGI(TAG, "f_mount: %d", (int)res);
        f_mount(nullptr, drv, 0);
        esp_vfs_fat_unregister_path(SDCARD_MOUNT);
        ff_diskio_unregister(pdrv);
        return ESP_FAIL;
    }
    s_pdrv = pdrv;
    s_mounted = true;

    DWORD free_clst = 0;
    const char *type = "FAT";
    uint32_t cluster = 0;
    uint64_t total = 0, free_b = 0;
    if (f_getfree(drv, &free_clst, &fs) == FR_OK && fs) {
#if FF_MAX_SS != FF_MIN_SS
        uint32_t ss = fs->ssize;
#else
        uint32_t ss = FF_MAX_SS;
#endif
        cluster = (uint32_t)fs->csize * ss;
        total = (uint64_t)(fs->n_fatent - 2) * cluster;
        free_b = (uint64_t)free_clst * cluster;
        type = fs->fs_type == FS_FAT32 ? "FAT32" : fs->fs_type == FS_FAT16 ? "FAT16" : "FAT12";
    }
    portENTER_CRITICAL(&s_mux);
    s_st.mounted = true;
    strncpy(s_st.fs, type, sizeof(s_st.fs) - 1);
    s_st.cluster = cluster;
    s_st.total = total;
    s_st.free = free_b;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

/* Names what is on a card FatFs can't mount (exFAT out of the box on big cards). */
static void detect_foreign_fs(char *out, size_t n)
{
    snprintf(out, n, "unknown");
    auto *b = (uint8_t *)heap_caps_aligned_alloc(64, 512, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!b) return;
    if (sdmmc_read_sectors(s_card, b, 0, 1) != ESP_OK) {
        snprintf(out, n, "read error");
    } else if (b[510] != 0x55 || b[511] != 0xAA) {
        snprintf(out, n, "none");
    } else if (!memcmp(b + 3, "EXFAT   ", 8)) {
        snprintf(out, n, "exFAT");
    } else if (!memcmp(b + 3, "NTFS    ", 4)) {
        snprintf(out, n, "NTFS");
    } else {
        uint8_t type = b[0x1C2];
        uint32_t lba = b[0x1C6] | b[0x1C7] << 8 | b[0x1C8] << 16 | (uint32_t)b[0x1C9] << 24;
        if (type == 0xEE) {
            snprintf(out, n, "GPT");
        } else if (type == 0) {
            snprintf(out, n, "no partition");
        } else if (sdmmc_read_sectors(s_card, b, lba, 1) == ESP_OK && !memcmp(b + 3, "EXFAT   ", 8)) {
            snprintf(out, n, "exFAT");
        } else if (!memcmp(b + 3, "NTFS    ", 8)) {
            snprintf(out, n, "NTFS");
        } else {
            snprintf(out, n, "type 0x%02X", type);
        }
    }
    free(b);
}

/* ---------------- raw diskio for f_mkfs ---------------- */

static DSTATUS raw_init(BYTE)
{
    return 0;
}
static DSTATUS raw_status(BYTE)
{
    return 0;
}
static DRESULT raw_read(BYTE, BYTE *buf, uint32_t sector, UINT count)
{
    return sdmmc_read_sectors(s_raw_card, buf, sector, count) == ESP_OK ? RES_OK : RES_ERROR;
}
static DRESULT raw_write(BYTE, const BYTE *buf, uint32_t sector, UINT count)
{
    esp_err_t err = sdmmc_write_sectors(s_raw_card, buf, sector, count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write @%lu x%u failed: %s", (unsigned long)sector, count, esp_err_to_name(err));
        return RES_ERROR;
    }
    s_written += count;
    return RES_OK;
}
static DRESULT raw_ioctl(BYTE, BYTE cmd, void *buf)
{
    switch (cmd) {
    case CTRL_SYNC: return RES_OK;
    case GET_SECTOR_COUNT: *(LBA_t *)buf = (LBA_t)s_raw_card->csd.capacity; return RES_OK;
    case GET_SECTOR_SIZE: *(WORD *)buf = (WORD)s_raw_card->csd.sector_size; return RES_OK;
#if FF_USE_TRIM
    case CTRL_TRIM: return RES_OK; /* quick format: leave the data area alone */
#endif
    default: return RES_ERROR;
    }
}
static const ff_diskio_impl_t RAW_IMPL = {raw_init, raw_status, raw_read, raw_write, raw_ioctl};

/* ---------------- format ---------------- */

/* Windows' FAT32 defaults: 4 KB up to 8 GB, 8 KB to 16 GB, 16 KB to 32 GB, 32 KB above. */
static uint32_t pick_cluster(uint64_t bytes)
{
    const uint64_t GB = 1024ull * 1024 * 1024;
    if (bytes <= 8 * GB) return 4096;
    if (bytes <= 16 * GB) return 8192;
    if (bytes <= 32 * GB) return 16384;
    return 32768;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

/* One primary FAT32 (LBA) partition from PART_START_LBA to the end of the card. */
static void build_mbr(uint8_t *b, uint32_t start, uint32_t count)
{
    memset(b, 0, 512);
    put32(b + 0x1B8, esp_random()); /* disk signature */
    uint8_t *pte = b + 0x1BE;
    pte[0] = 0x00; /* not bootable */
    /* CHS of the start sector (255 heads, 63 sectors/track); the end is past
       CHS range on any modern card, so it gets the "use LBA" marker. */
    uint32_t c = start / (255 * 63), h = (start / 63) % 255, s = start % 63 + 1;
    if (c > 1023) {
        c = 1023;
        h = 254;
        s = 63;
    }
    pte[1] = h;
    pte[2] = (uint8_t)(s | ((c >> 2) & 0xC0));
    pte[3] = (uint8_t)c;
    pte[4] = 0x0C; /* FAT32 with LBA */
    pte[5] = 0xFE;
    pte[6] = 0xFF;
    pte[7] = 0xFF;
    put32(pte + 8, start);
    put32(pte + 12, count);
    b[510] = 0x55;
    b[511] = 0xAA;
}

/* Returns ESP_OK, or an error; *disk_err tells if a slower bus might help. */
static esp_err_t format_once(char *err_msg, size_t n, bool *disk_err)
{
    *disk_err = false;
    if (s_card->csd.sector_size != 512) {
        snprintf(err_msg, n, "Unsupported sector size %d", s_card->csd.sector_size);
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint64_t sectors = (uint32_t)s_card->csd.capacity;
    if (sectors < PART_START_LBA + 140000) { /* FAT32 needs > 65525 clusters */
        snprintf(err_msg, n, "Card too small for FAT32");
        return ESP_ERR_INVALID_SIZE;
    }
    uint64_t part = sectors - PART_START_LBA;
    if (part > 0xFFFFFFFFull) part = 0xFFFFFFFFull; /* MBR limit (2 TiB) */
    uint32_t au = pick_cluster(part * 512);

    /* expected sector writes: both FATs + root cluster + VBR/FSINFO copies */
    uint32_t pau = au / 512;
    uint32_t n_clst = (uint32_t)(part / pau);
    uint32_t sz_fat = (uint32_t)(((uint64_t)n_clst * 4 + 8 + 511) / 512);
    s_written = 0;
    s_expected = 2 * sz_fat + pau + 8;

    /* Work buffer: bigger = fewer, longer multi-block writes. The SDMMC DMA
       reads PSRAM directly when the buffer is cache-line aligned. */
    size_t len = WORK_BUF_PSRAM;
    void *buf = heap_caps_aligned_alloc(64, len, MALLOC_CAP_SPIRAM);
    if (!buf) {
        len = WORK_BUF_INTERNAL;
        buf = heap_caps_aligned_alloc(64, len, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }
    if (!buf) {
        snprintf(err_msg, n, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGW(TAG, "formatting FAT32: %llu sectors from LBA %u, cluster %lu B", (unsigned long long)part,
             PART_START_LBA, (unsigned long)au);

    build_mbr((uint8_t *)buf, PART_START_LBA, (uint32_t)part);
    esp_err_t err = sdmmc_write_sectors(s_card, buf, 0, 1);
    if (err != ESP_OK) {
        free(buf);
        snprintf(err_msg, n, "MBR write failed: %s", esp_err_to_name(err));
        *disk_err = true;
        return err;
    }

    BYTE pdrv = FF_DRV_NOT_USED;
    if (ff_diskio_get_drive(&pdrv) != ESP_OK || pdrv == FF_DRV_NOT_USED) {
        free(buf);
        snprintf(err_msg, n, "No free FatFs drive");
        return ESP_ERR_NO_MEM;
    }
    s_raw_card = s_card;
    ff_diskio_register(pdrv, &RAW_IMPL);
    /* format partition 1 of the table just written (instead of letting f_mkfs
       place its own partition at sector 63) */
    VolToPart[pdrv].pd = pdrv;
    VolToPart[pdrv].pt = 1;
    char drv[3] = {(char)('0' + pdrv), ':', 0};
    MKFS_PARM opt = {};
    opt.fmt = FM_FAT32;
    opt.n_fat = 2;
    opt.align = DATA_ALIGN_SECTORS;
    opt.n_root = 0;
    opt.au_size = au;
    FRESULT res = f_mkfs(drv, &opt, buf, len);
    VolToPart[pdrv].pt = 0;
    ff_diskio_unregister(pdrv);
    s_raw_card = nullptr;
    free(buf);

    if (res != FR_OK) {
        snprintf(err_msg, n, "f_mkfs failed (FRESULT %d)", (int)res);
        *disk_err = res == FR_DISK_ERR;
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "format done, %lu sectors written", (unsigned long)s_written.load());
    return ESP_OK;
}

static void op_format(void)
{
    char msg[sizeof(s_st.msg)] = "";
    set_state(SD_ST_FORMATTING, "Initializing card...");
    s_expected = 0;
    release_card();

    /* high speed first; a write error retries the whole format at 20 MHz */
    static const int FREQS[] = {SDMMC_FREQ_HIGHSPEED, SDMMC_FREQ_DEFAULT};
    esp_err_t err = ESP_FAIL;
    for (int f : FREQS) {
        release_card();
        if (init_card(f) != ESP_OK) {
            snprintf(msg, sizeof(msg), "No card detected");
            continue;
        }
        fill_card_info();
        clear_fs_info("-");
        set_state(SD_ST_FORMATTING, "Writing FAT32...");
        bool disk_err = false;
        err = format_once(msg, sizeof(msg), &disk_err);
        if (err == ESP_OK || !disk_err) break;
        ESP_LOGW(TAG, "format failed at %d kHz, retrying slower", f);
    }

    if (err != ESP_OK) {
        if (!s_card) set_state(SD_ST_NO_CARD, "%s", msg);
        else set_state(SD_ST_ERROR, "%s", msg);
        return;
    }
    if (mount_card() != ESP_OK) {
        clear_fs_info("FAT32");
        set_state(SD_ST_ERROR, "Formatted, but mount failed");
        return;
    }
    set_state(SD_ST_READY, "Formatted FAT32, mounted at " SDCARD_MOUNT);
}

static void op_probe(void)
{
    set_state(SD_ST_PROBING, "Checking card...");
    release_card();
    if (init_card_any() != ESP_OK) {
        portENTER_CRITICAL(&s_mux);
        memset(&s_st, 0, sizeof(s_st));
        portEXIT_CRITICAL(&s_mux);
        clear_fs_info("-");
        set_state(SD_ST_NO_CARD, "No card detected");
        return;
    }
    fill_card_info();
    if (mount_card() == ESP_OK) {
        set_state(SD_ST_READY, "Mounted at " SDCARD_MOUNT);
        return;
    }
    char fs[sizeof(s_st.fs)];
    detect_foreign_fs(fs, sizeof(fs));
    clear_fs_info(fs);
    set_state(SD_ST_READY, "Can't mount %s - format as FAT32 to use it", fs);
}

/* ---------------- worker ---------------- */

static void worker(void *arg)
{
    op_t op = (op_t)(intptr_t)arg;
    if (op == OP_FORMAT) op_format();
    else op_probe();
    s_busy = false;
    vTaskDelete(nullptr);
}

static bool start(op_t op)
{
    portENTER_CRITICAL(&s_mux);
    bool was_busy = s_busy;
    s_busy = true;
    portEXIT_CRITICAL(&s_mux);
    if (was_busy) return false;
    if (xTaskCreate(worker, "sdcard", 6144, (void *)(intptr_t)op, 3, nullptr) != pdPASS) {
        s_busy = false;
        return false;
    }
    return true;
}

bool sdcard_probe_async(void)
{
    return start(OP_PROBE);
}

bool sdcard_format_fat32_async(void)
{
    return start(OP_FORMAT);
}
