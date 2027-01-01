#pragma once

#include <cstdint>

/* a saved radar location */
typedef struct {
    char name[20];
    float lat, lon;
} fl_fav_t;
#define FL_FAV_MAX 8

typedef struct {
    uint8_t brightness;      /* 5..100 % */
    bool autoconnect;        /* reconnect to the last network at boot */
    uint8_t scan_interval_s; /* auto-refresh period on the scanner/channel screens */
    uint8_t palette;         /* index into UI_PALETTES */
    uint8_t timezone;        /* index into the time_sync zone table */
    bool web_autostart;      /* start the HTTP dashboard at boot */
    bool rst_shortcuts;      /* RST cycles the boot view, a double press puts the board to sleep */
    char rep_ssid[33];       /* repeater SoftAP name */
    char rep_pass[65];       /* repeater SoftAP password ("" = open) */
    /* Dashboard categories collapsed state: bit N = category N is collapsed.
       Loaded/saved as part of the same NVS blob; NVS reads are size-tolerant so
       older firmware images keep working with this field zeroed. */
    uint32_t menu_cat_collapsed;
    /* FTP / file-browser credentials, used by the FTP server and by the HTTP
       dashboard's SD-card file tab. Shared on purpose so Filezilla and the
       browser accept the same user/pass. */
    char ftp_user[33];
    char ftp_pass[65];
    bool ftp_autostart;      /* start the FTP server at boot */
    uint16_t ftp_port;       /* default 21 */
    uint8_t capture_target;  /* where the sniffer saves .pcap files: 0 = SD card, 1 = internal flash */
    /* Rogue-AP captive portal source: a directory holding the fake site
       (index.html + assets), e.g. "/flash/portal" or "/sdcard/portal". Empty =
       serve the built-in login page. Appended to the NVS blob (size-tolerant). */
    char rogue_portal_dir[160];
    /* Flight radar (appended, size-tolerant like the rest). The location is
       written by flights_persist() from the UI/httpd task. */
    double fl_lat, fl_lon;
    float fl_acc_m;
    uint8_t fl_loc_src;     /* fl_loc_src_t, 0 = not located yet */
    uint8_t fl_zoom;        /* device map zoom level */
    uint8_t fl_style;       /* map_style_t */
    uint8_t fl_interval_s;  /* adsb.lol poll period while someone watches */
    bool fl_labels;         /* callsign labels on the device map */
    char fl_city[32];
    char fl_loc_ssid[33];   /* network the automatic location was estimated on */
    char fl_key[65];        /* optional adsb.lol API key, sent as x-api-key */
    /* (appended later) */
    uint8_t fl_zone_km;     /* watch zone radius: overflight list, zone ring, alerts */
    bool fl_hide_gnd;       /* hide aircraft on the ground */
    bool fl_alerts;         /* toasts for emergencies, watched aircraft, zone entries */
    char fl_watch[64];      /* watch list: callsign / registration / hex prefixes, comma separated */
    /* (appended later) */
    fl_fav_t fl_fav[FL_FAV_MAX]; /* favourite locations, name "" = free slot */
    bool sat_on;            /* satellites on the radar map + pass predictions */
    bool sat_starlink;      /* also recently launched Starlink trains */
    bool sat_alerts;        /* toast before a visible pass */
    uint8_t sat_min_el;     /* alert only for passes at least this high, degrees */
    uint8_t sat_lead_min;   /* alert this many minutes before the pass */
    char sat_ids[48];       /* extra NORAD catalogue numbers, comma separated */
    /* (appended later) */
    uint32_t sat_pick;      /* bit N = SAT_CATALOG[N] (sats.cpp) is tracked */
    /* (appended later) */
    uint8_t fl_units;       /* units.h: 0 metric (default), 1 aviation, 2 imperial */
    /* (appended later) */
    uint8_t wallpaper;      /* dashboard background, index into UI_WALLPAPER_NAMES (0 = none) */
    /* (appended later) Full path of an image wallpaper, e.g. "/sdcard/wallpapers/neon.png".
       When set and the file decodes, it overrides the procedural `wallpaper`. */
    char wallpaper_img[64];
} app_settings_t;

/* capture_target values */
#define CAPTURE_TO_SD 0
#define CAPTURE_TO_FLASH 1

/* Global, loaded once at boot. Call app_settings_save() after changing it. */
extern app_settings_t g_settings;

void app_settings_load(void);
void app_settings_save(void);
