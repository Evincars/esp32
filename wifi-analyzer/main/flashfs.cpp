#include "flashfs.h"

#include "esp_log.h"
#include "esp_spiffs.h"

static const char *TAG = "flashfs";
static bool s_mounted;

bool flashfs_mount(void)
{
    if (s_mounted) return true;
    esp_vfs_spiffs_conf_t conf = {};
    conf.base_path = FLASHFS_MOUNT;
    conf.partition_label = "storage";
    conf.max_files = 4;
    conf.format_if_mount_failed = true;
    esp_err_t e = esp_vfs_spiffs_register(&conf);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "mount failed: %s", esp_err_to_name(e));
        return false;
    }
    s_mounted = true;
    size_t total = 0, used = 0;
    esp_spiffs_info("storage", &total, &used);
    ESP_LOGI(TAG, "mounted %s: %u/%u KB used", FLASHFS_MOUNT, (unsigned)(used / 1024), (unsigned)(total / 1024));
    return true;
}

bool flashfs_mounted(void)
{
    return s_mounted;
}

bool flashfs_info(size_t *total, size_t *used)
{
    if (!s_mounted) return false;
    size_t t = 0, u = 0;
    if (esp_spiffs_info("storage", &t, &u) != ESP_OK) return false;
    if (total) *total = t;
    if (used) *used = u;
    return true;
}
