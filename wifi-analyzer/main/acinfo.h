#pragma once

#include <cstddef>
#include <cstdint>

#include "net_https.h"

/* "What is that?" for the flight radar: plain-language explanations of the
   aircraft and satellites on the map, for people who are not aviation fans.

   Built in (no network): the ICAO type designator ("A21N" -> Airbus A321neo,
   a narrow-body airliner, what that means), the ADS-B size category, the
   country from the registration prefix, squawk codes, satellite descriptions.

   Looked up on demand (in the flight radar worker, one request at a time):
   - adsbdb.com (free, no key): exact model, owner, airline and the route
     (from / to airport) of one aircraft, plus a small photo from
     airport-data.com;
   - Wikipedia (REST summary): a picture and the intro of a satellite's (or,
     without an aircraft photo, the type's) article.
   Pictures are decoded on the board (JPEG with the ROM TJpgDec, PNG with
   LVGL's lodepng) to RGB565 in PSRAM. */

/* ---------------- built-in knowledge ---------------- */

typedef enum {
    ACC_UNKNOWN,
    ACC_NARROW,    /* single-aisle airliner */
    ACC_WIDE,      /* twin-aisle long-haul */
    ACC_REGIONAL,  /* regional jet */
    ACC_TURBOPROP, /* turboprop airliner */
    ACC_BIZJET,
    ACC_UTILITY,   /* small turboprop: air taxi, skydiving, medevac */
    ACC_LIGHT,     /* piston trainer / private plane */
    ACC_HELI,
    ACC_MIL_JET,
    ACC_MIL_TRANSPORT,
    ACC_CARGO,
    ACC_SPORT,     /* glider, ultralight, balloon */
    ACC_N
} ac_class_t;

typedef struct {
    const char *code;  /* ICAO type designator */
    const char *name;  /* "Airbus A321neo" */
    uint8_t cls;       /* ac_class_t */
    const char *fact;  /* one extra line for a curious beginner, or nullptr */
} ac_type_t;

/* nullptr when the designator is not in the built-in list */
const ac_type_t *actype_find(const char *code);
const char *actype_class_name(int cls);   /* "Narrow-body airliner" */
const char *actype_class_text(int cls);   /* two or three sentences */
/* Wikipedia article title for a type name ("Airbus H120 / EC120" -> "Airbus_H120"). */
void actype_wiki_title(const ac_type_t *t, char *out, size_t n);
/* ADS-B emitter category ("A3") in words, "" if unknown. */
const char *ac_category_text(const char *cat);
/* Country of registration from the registration mark ("OK-TVS" -> "Czech Republic"), "" if unknown. */
const char *ac_reg_country(const char *reg);
/* Meaning of a transponder (squawk) code; never nullptr. */
const char *ac_squawk_text(const char *squawk);

typedef struct {
    uint32_t norad;
    const char *wiki;  /* Wikipedia title */
    const char *text;  /* plain-language description */
} sat_info_t;
/* nullptr for objects without a description (starlink = Starlink text) */
const sat_info_t *satinfo_find(uint32_t norad, bool starlink);
const char *satinfo_generic(void);

/* ---------------- looked up on demand ---------------- */

typedef enum { ACI_IDLE, ACI_LOADING, ACI_DONE, ACI_FAIL } aci_state_t;
typedef enum { ACI_AIRCRAFT = 1, ACI_SAT = 2 } aci_kind_t;

typedef struct {
    uint32_t gen;        /* changes whenever anything below changes */
    uint8_t kind;        /* aci_kind_t, 0 = no request */
    uint32_t key;        /* ICAO address or NORAD number */
    uint8_t state;       /* aci_state_t */
    /* aircraft (adsbdb) */
    char model[40];      /* "A320 214SL" */
    char maker[32];      /* "Airbus" */
    char owner[48];      /* registered owner */
    char owner_country[32];
    char airline[40];
    char from[72], to[72]; /* "Lyon (LYS), France - Lyon Saint-Exupery Airport" */
    /* Wikipedia */
    char wiki_title[64];
    char text[640];      /* article intro, ASCII */
    /* picture */
    bool has_photo;      /* decoded, waiting in acinfo_take_photo() */
    char photo_credit[48];
    char msg[64];        /* what went wrong, for ACI_FAIL / partial results */
} acinfo_t;

/* New request (replaces the previous one). `callsign` may be "" / nullptr.
   `bg` = background colour (0xRRGGBB) for transparent pictures. */
void acinfo_request_aircraft(uint32_t icao, const char *callsign, const char *type, uint32_t bg);
void acinfo_request_sat(uint32_t norad, bool starlink, uint32_t bg);
void acinfo_cancel(void);
void acinfo_get(acinfo_t *out);
/* Hands the decoded picture of request `key` over to the caller (RGB565, PSRAM,
   free() it). nullptr when there is none (yet). */
uint16_t *acinfo_take_photo(uint32_t key, int *w, int *h);

/* Flight radar worker only. Returns true when it used `conn`. */
bool acinfo_service(https_conn_t *conn);
