#include "app_settings.h"

#include <cstddef>
#include <cstring>

#include "nvs.h"

#define NVS_NS "settings"
#define NVS_KEY "app"

app_settings_t g_settings = {
    .brightness = 80,
    .autoconnect = true,
    .scan_interval_s = 5,
    .palette = 0,
    .timezone = 2, /* Central Europe */
    .web_autostart = false,
    .rst_shortcuts = true,
    .rep_ssid = "repeater-esp32-s3",
    .rep_pass = "hesloheslo",
    .menu_cat_collapsed = 0,
    .ftp_user = "esp32",
    .ftp_pass = "esp32",
    .ftp_autostart = false,
    .ftp_port = 21,
    .capture_target = CAPTURE_TO_SD,
    .rogue_portal_dir = "",
    .fl_lat = 0,
    .fl_lon = 0,
    .fl_acc_m = 0,
    .fl_loc_src = 0,
    .fl_zoom = 8,
    .fl_style = 0,
    .fl_interval_s = 15,
    .fl_labels = false,    /* device map: tap an aircraft for its info; web has labels on by default */
    .fl_city = "",
    .fl_loc_ssid = "",
    .fl_key = "",
    .fl_zone_km = 20,
    .fl_hide_gnd = false,
    .fl_alerts = true,
    .fl_watch = "",
    .fl_fav = {},
    .sat_on = true,
    .sat_starlink = true,
    .sat_alerts = true,
    .sat_min_el = 30,
    .sat_lead_min = 5,
    .sat_ids = "",          /* extras beyond the built-in list */
    .sat_pick = 0x1f,       /* ISS, Tiangong, Hubble, BlueWalker 3, Envisat */
    .fl_units = 0,          /* metric */
    .wallpaper = 0,         /* no dashboard wallpaper */
    .wallpaper_img = "",    /* no image wallpaper */
};

void app_settings_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    /* fields are only ever appended, so an older, shorter blob keeps the new defaults */
    app_settings_t s = g_settings;
    size_t len = sizeof(s);
    if (nvs_get_blob(h, NVS_KEY, &s, &len) == ESP_OK && len <= sizeof(s)) {
        /* first boot after the watch zone came in: the radar zoom of older
           builds was easy to leave far out while the map did not draw yet, so
           start once from the default view again (20 km rings) */
        if (len > offsetof(app_settings_t, fl_zoom) && len <= offsetof(app_settings_t, fl_zone_km))
            s.fl_zoom = g_settings.fl_zoom;
        /* the satellite list became checkboxes: the old default id list is now
           the built-in picks, so it is not kept as "extra" numbers */
        /* (an older blob may reach into sat_pick with its zero tail padding) */
        if (len > offsetof(app_settings_t, sat_ids) && !strcmp(s.sat_ids, "25544,48274,20580") &&
            (len < offsetof(app_settings_t, sat_pick) + sizeof(s.sat_pick) || !s.sat_pick)) {
            s.sat_ids[0] = 0;
            s.sat_pick = g_settings.sat_pick;
        }
        g_settings = s;
    }
    nvs_close(h);
}

void app_settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_KEY, &g_settings, sizeof(g_settings));
    nvs_commit(h);
    nvs_close(h);
}
