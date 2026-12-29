#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

/* Flight radar: aircraft around the board's location from the adsb.lol API
   (ODbL community ADS-B network), a map of that perimeter and an overflight
   prediction (closest point of approach of every aircraft to you).

   Location: estimated from the Wi-Fi access points around the board via
   beaconDB (an MLS-compatible open geolocation service, falls back to an
   IP-based estimate), or set by hand. It is stored in NVS and re-estimated
   when the board joins a different network.

   One worker task (stack in PSRAM, TLS buffers in PSRAM) does all network and
   map work. It only asks adsb.lol while someone looks: the device screen is
   open or the web dashboard polled within the last minute - the anonymous
   quota is 500 requests a day per IP. */

#define FL_MAX 200          /* aircraft kept (nearest first) */
#define FL_ALT_NONE INT32_MIN
#define FL_RADIUS_MAX_NM 250 /* adsb.lol limit */

typedef struct {
    uint32_t icao;      /* 24-bit address */
    char flight[9];     /* callsign, trimmed ("" if none) */
    char reg[11];       /* registration */
    char type[5];       /* ICAO type designator, e.g. A320 */
    char squawk[5];
    char cat[3];        /* emitter category, e.g. A3 */
    float lat, lon;
    int32_t alt_ft;     /* barometric altitude, FL_ALT_NONE if unknown */
    bool ground, has_track, emergency, mlat;
    float gs_kt;        /* ground speed, knots (0 if unknown) */
    float track;        /* degrees true */
    float trk_rate;     /* turn rate, degrees/s (+ = right), 0 if unknown */
    float vrate_fpm;    /* climb (+) / descent (-) */
    float age_s;        /* age of the position when it was fetched */
    float dist_km, brg; /* from you, at fetch time */
    /* closest point of approach, assuming straight and level flight */
    float cpa_km;       /* distance at CPA */
    float cpa_s;        /* seconds from fetch time to CPA; < 0 = moving away / not predictable */
    float cpa_brg;      /* where the CPA point lies, seen from you */
} flight_t;

typedef enum {
    FL_LOC_NONE,
    FL_LOC_WIFI,   /* beaconDB from nearby BSSIDs */
    FL_LOC_IP,     /* IP geolocation (beaconDB fallback or ipwho.is) */
    FL_LOC_MANUAL,
} fl_loc_src_t;

typedef struct {
    bool running;      /* worker task alive */
    bool online;       /* station connected with an IP */
    bool have_loc;
    double lat, lon;
    float acc_m;       /* location accuracy estimate, metres (0 = unknown) */
    uint8_t src;       /* fl_loc_src_t */
    char city[32];
    bool locating, fetching, rendering;
    int count;         /* aircraft in the list */
    int total;         /* aircraft in the last response */
    int radius_nm;     /* radius of the last query */
    double q_lat, q_lon; /* centre of the last query (your location unless a view was panned away) */
    int64_t updated_us;/* esp_timer time of the last good fetch, 0 = never */
    int quota_left;    /* adsb.lol requests left today, -1 = unknown */
    int quota_reset_s; /* seconds until the quota window resets, -1 = unknown */
    int next_fetch_s;  /* countdown to the next query (when someone is watching) */
    int interval_s;    /* effective poll period (raised automatically when quota runs low) */
    char msg[96];      /* status / last error, human readable */
    bool msg_bad;
} flights_status_t;

/* Why flights_start() refused. */
typedef enum { FL_START_OK, FL_START_NO_INTERNAL, FL_START_NO_PSRAM, FL_START_FAIL } fl_start_t;

fl_start_t flights_start(void);
void flights_stop(void);
bool flights_running(void);
void flights_status(flights_status_t *out);
const char *flights_loc_src_name(int src);

/* Copies the aircraft list (nearest first). *fetched_us gets the esp_timer time
   the data was received (to dead-reckon positions forward). Returns count. */
int flights_get(flight_t *out, int max, int64_t *fetched_us);

/* Watchers: the worker queries adsb.lol only while one of these is fresh.
   `radius_nm` around (lat, lon) is what that viewer needs to fill its view
   (NAN = around your location). With both watching, one query covers both. */
void flights_ui_active(bool on, int radius_nm, double lat = NAN, double lon = NAN);
void flights_web_touch(int radius_nm, double lat = NAN, double lon = NAN);
/* True when the last query covered `radius_nm` around (lat, lon). */
bool flights_covers(double lat, double lon, int radius_nm);

void flights_locate(void);                          /* re-estimate from Wi-Fi now */
void flights_set_manual(double lat, double lon);    /* fixed location */
void flights_refresh_now(void);                     /* next query as soon as possible */
void flights_kick(void);                            /* wake the worker (new info request) */
/* Writes a changed location to NVS. NVS writes need an internal-RAM stack, so
   call this from the LVGL task or an httpd handler, never from the worker. */
void flights_persist(void);

/* ---- device map frame (double-buffered RGB565 rendered by the worker) ---- */
typedef struct {
    uint32_t gen;      /* bumps on every new frame */
    int w, h, z, style;
    double ox, oy;     /* world-pixel coordinates of the top-left corner */
    int missing;       /* tiles that could not be loaded */
} fl_frame_t;

/* What the device screen wants drawn: centred on (clat, clon), or on your
   location when clat is NAN. */
void flights_map_request(int z, int style, int w, int h, uint16_t bg, double clat = NAN, double clon = NAN);
/* Latest finished frame; also tells the worker the screen switched to it, so the
   other buffer may be reused. Returns false while no frame exists. */
bool flights_map_frame(const uint16_t **buf, fl_frame_t *meta);

/* Where the aircraft is `t_s` seconds after its report (age_s + time since the
   fetch): along the track, bending with the reported turn rate for up to 45 s,
   at most 2 minutes ahead. *trk gets the track at that moment (may be nullptr).
   For drawing only; the CPA prediction stays straight-line. */
void fl_position_at(const flight_t &f, float t_s, double *lat, double *lon, float *trk);

/* Airline name from an ICAO-style callsign ("RYR4TK" -> "Ryanair"), or "". */
const char *fl_airline(const char *callsign);
/* True when the aircraft matches the comma-separated watch list: each entry is
   a prefix of the callsign or registration (case and dashes ignored), or a hex
   address written as "#4b1814" / "4B1814". */
bool fl_watch_match(const flight_t &f, const char *list);

/* Favourite locations (g_settings.fl_fav, shared by the display and the web
   page). A name already saved is updated. fl_fav_add returns false when all
   slots are taken. Both write NVS: call them from the LVGL or httpd task. */
bool fl_fav_add(const char *name, double lat, double lon);
void fl_fav_del(int i);

/* Great-circle helpers shared with the UI. */
float fl_distance_km(double lat1, double lon1, double lat2, double lon2);
float fl_bearing_deg(double lat1, double lon1, double lat2, double lon2);
