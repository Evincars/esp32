#pragma once

#include <cstddef>
#include <cstdint>

#include "net_https.h"

/* Satellites on the radar map: the ISS and other bright objects from a NORAD
   id list, plus recently launched Starlink "trains", with visible-pass
   predictions for the evening sky.

   Orbits: mean elements from CelesTrak (no key, no rate limit beyond "not more
   often than every couple of hours"; downloaded every 12 h and cached on the SD
   card), propagated on the board with SGP4 (sgp4.h). Everything runs in the
   flight radar worker (sats_service); the UI and the web server only copy the
   results. Times are Unix seconds (UTC). */

#define SAT_MAX 96          /* objects tracked (id list + Starlink) */
#define SAT_TRACK_MAX 4     /* ground tracks: the first objects of the id list */
#define SAT_TRACK_N 181     /* track points: 15 min back to 75 min ahead, every 30 s */
#define SAT_TRACK_STEP 30
#define SAT_TRACK_BACK 900
#define SAT_PASS_MAX 40

typedef enum { SAT_K_LISTED, SAT_K_STARLINK } sat_kind_t;

typedef struct {
    char name[24];
    uint32_t norad;
    uint8_t kind;         /* sat_kind_t */
    char launch[10];      /* international designator of the launch, "2026-292" */
    float lat, lon, alt_km; /* sub-satellite point at `at_unix` */
    float dlat, dlon;     /* degrees per second, to move it between updates */
    float az, el;         /* seen from you */
    bool sunlit;
} sat_pos_t;

typedef struct {
    uint32_t norad;
    int64_t t0;           /* unix time of point 0 */
    int n;
    float pt[SAT_TRACK_N][2]; /* lat, lon */
} sat_track_t;

typedef struct {
    char name[24];        /* "ISS (ZARYA)", or "Starlink 2026-292" for a train */
    uint32_t norad;
    uint8_t kind;
    uint8_t train;        /* satellites in the train (Starlink), 0 otherwise */
    int64_t aos, tca, los;/* rise, highest point, set (elevation 0) */
    float max_el, az_aos, az_tca, az_los;
    bool visible;         /* sunlit while your sky is dark (Sun below -6 deg), above 10 deg */
    int64_t vis_start, vis_end;
    float vis_max_el, vis_az0, vis_az1;
} sat_pass_t;

typedef struct {
    bool enabled;         /* g_settings.sat_on */
    bool time_ok;         /* the clock is set (SNTP) */
    bool downloading, computing;
    int count, listed, starlink, trains;
    int64_t fetched_unix; /* when the elements were downloaded, 0 = none */
    int64_t passes_unix;  /* when the pass list was computed, 0 = not yet */
    int npasses;
    char msg[88];
    bool msg_bad;
} sats_status_t;

/* Worker only (the flight radar task): downloads, propagates, predicts.
   Returns true when it used `conn`. */
bool sats_service(https_conn_t *conn, bool online, bool have_loc, double lat, double lon);
/* Settings changed (id list, Starlink on/off): download again. */
void sats_reload(void);

void sats_status(sats_status_t *out);
/* Current positions; *at_unix_ms gets the time they belong to (ms). */
int sats_positions(sat_pos_t *out, int max, int64_t *at_unix_ms);
/* Ground tracks of the listed objects. Returns how many; *gen changes with them. */
int sats_tracks(sat_track_t *out, int max, uint32_t *gen);
/* Upcoming passes (above 10 deg), soonest first, already-set ones dropped. */
int sats_passes(sat_pass_t *out, int max);

/* Built-in list of notable satellites (g_settings.sat_pick bit N = entry N). */
typedef struct {
    uint32_t norad;
    const char *name;
    const char *what;
} sat_cat_t;
#define SAT_CATALOG_N 10
extern const sat_cat_t SAT_CATALOG[SAT_CATALOG_N];
/* One-line description of a catalogue object ("" when unknown). */
const char *sats_describe(uint32_t norad);

/* Short compass name for an azimuth. */
const char *sats_compass(float az);
