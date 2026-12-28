/* Small helpers of the flight radar that need no state: airline names,
   the watch list match and the drawn (dead-reckoned) position. */

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "app_settings.h"
#include "flights.h"

/* ---------------- airlines ---------------- */
/* ICAO three-letter designators of the carriers most often seen over central
   Europe (plus the big long-haul and cargo ones). Sorted for bsearch. */
typedef struct {
    char code[4];
    const char *name;
} airline_t;

static const airline_t AIRLINES[] = {
    {"AAL", "American"},
    {"ABR", "ASL Airlines Ireland"},
    {"ACA", "Air Canada"},
    {"AEE", "Aegean"},
    {"AFL", "Aeroflot"},
    {"AFR", "Air France"},
    {"AHY", "Azerbaijan Airlines"},
    {"AIC", "Air India"},
    {"AMX", "Aeromexico"},
    {"ANA", "All Nippon"},
    {"ANZ", "Air New Zealand"},
    {"ASA", "Alaska"},
    {"ASL", "Air Serbia"},
    {"AUA", "Austrian"},
    {"BAW", "British Airways"},
    {"BCS", "DHL (EAT)"},
    {"BCY", "CityJet"},
    {"BEL", "Brussels Airlines"},
    {"BOX", "AeroLogic"},
    {"BTI", "airBaltic"},
    {"CAI", "Corendon"},
    {"CAO", "Air China Cargo"},
    {"CCA", "Air China"},
    {"CES", "China Eastern"},
    {"CFG", "Condor"},
    {"CKS", "Kalitta Air"},
    {"CLH", "Lufthansa CityLine"},
    {"CLX", "Cargolux"},
    {"CPA", "Cathay Pacific"},
    {"CSA", "Czech Airlines"},
    {"CSN", "China Southern"},
    {"CTN", "Croatia Airlines"},
    {"DAL", "Delta"},
    {"DHK", "DHL Air"},
    {"DLA", "Air Dolomiti"},
    {"DLH", "Lufthansa"},
    {"EDW", "Edelweiss"},
    {"EIN", "Aer Lingus"},
    {"EJU", "easyJet Europe"},
    {"ELY", "El Al"},
    {"ENT", "Enter Air"},
    {"ETD", "Etihad"},
    {"ETH", "Ethiopian"},
    {"EVA", "EVA Air"},
    {"EWG", "Eurowings"},
    {"EXS", "Jet2"},
    {"EZS", "easyJet Switzerland"},
    {"EZY", "easyJet"},
    {"FDX", "FedEx"},
    {"FIN", "Finnair"},
    {"GEC", "Lufthansa Cargo"},
    {"GFA", "Gulf Air"},
    {"GTI", "Atlas Air"},
    {"GWI", "Eurowings"},
    {"IBE", "Iberia"},
    {"ICE", "Icelandair"},
    {"ICV", "Cargolux Italia"},
    {"ITY", "ITA Airways"},
    {"JAF", "TUI fly Belgium"},
    {"JAL", "Japan Airlines"},
    {"JBU", "JetBlue"},
    {"KAL", "Korean Air"},
    {"KLC", "KLM Cityhopper"},
    {"KLM", "KLM"},
    {"KQA", "Kenya Airways"},
    {"KZR", "Air Astana"},
    {"LGL", "Luxair"},
    {"LOG", "Loganair"},
    {"LOT", "LOT"},
    {"LZB", "Bulgaria Air"},
    {"MAS", "Malaysia Airlines"},
    {"MEA", "Middle East Airlines"},
    {"MLD", "Air Moldova"},
    {"MPH", "Martinair"},
    {"MSR", "EgyptAir"},
    {"NAX", "Norwegian"},
    {"NCA", "Nippon Cargo"},
    {"NJE", "NetJets Europe"},
    {"NOS", "Neos"},
    {"NSZ", "Norwegian"},
    {"OCN", "Discover"},
    {"OMA", "Oman Air"},
    {"PGT", "Pegasus"},
    {"PIA", "Pakistan Intl"},
    {"QFA", "Qantas"},
    {"QTR", "Qatar Airways"},
    {"RAM", "Royal Air Maroc"},
    {"RJA", "Royal Jordanian"},
    {"ROT", "Tarom"},
    {"RUK", "Ryanair UK"},
    {"RYR", "Ryanair"},
    {"SAS", "SAS"},
    {"SIA", "Singapore Airlines"},
    {"SRR", "Star Air"},
    {"SVA", "Saudia"},
    {"SWA", "Southwest"},
    {"SWR", "Swiss"},
    {"SXS", "SunExpress"},
    {"TAP", "TAP Air Portugal"},
    {"TAY", "ASL Belgium"},
    {"TFL", "TUI fly Netherlands"},
    {"THA", "Thai"},
    {"THY", "Turkish Airlines"},
    {"TOM", "TUI Airways"},
    {"TRA", "Transavia"},
    {"TUI", "TUIfly"},
    {"TVF", "Transavia France"},
    {"TVP", "Smartwings Poland"},
    {"TVS", "Smartwings"},
    {"UAE", "Emirates"},
    {"UAL", "United"},
    {"UPS", "UPS"},
    {"UZB", "Uzbekistan Airways"},
    {"VIR", "Virgin Atlantic"},
    {"VJT", "VistaJet"},
    {"VLG", "Vueling"},
    {"WIF", "Wideroe"},
    {"WMT", "Wizz Air Malta"},
    {"WUK", "Wizz Air UK"},
    {"WZZ", "Wizz Air"}
};

static int cmp_airline(const void *k, const void *e)
{
    return strncmp((const char *)k, ((const airline_t *)e)->code, 3);
}

const char *fl_airline(const char *cs)
{
    /* an airline callsign is three letters and then a digit (RYR4TK, DLH2AB);
       anything else is a registration or a private callsign */
    if (!cs || !isupper((unsigned char)cs[0]) || !isupper((unsigned char)cs[1]) || !isupper((unsigned char)cs[2]) ||
        !isdigit((unsigned char)cs[3]))
        return "";
    auto *a = (const airline_t *)bsearch(cs, AIRLINES, sizeof(AIRLINES) / sizeof(AIRLINES[0]), sizeof(airline_t),
                                         cmp_airline);
    return a ? a->name : "";
}

/* ---------------- watch list ---------------- */

/* upper-cased, without dashes and spaces ("OK-TVS" -> "OKTVS") */
static void squash(const char *in, char *out, size_t n)
{
    size_t k = 0;
    for (; *in && k + 1 < n; in++) {
        if (*in == '-' || *in == ' ') continue;
        out[k++] = (char)toupper((unsigned char)*in);
    }
    out[k] = 0;
}

bool fl_watch_match(const flight_t &f, const char *list)
{
    if (!list || !list[0]) return false;
    char cs[12], reg[12], hex[8];
    squash(f.flight, cs, sizeof(cs));
    squash(f.reg, reg, sizeof(reg));
    snprintf(hex, sizeof(hex), "%06lX", (unsigned long)f.icao);
    const char *p = list;
    while (*p) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char item[24];
        char raw[24];
        size_t rl = len < sizeof(raw) - 1 ? len : sizeof(raw) - 1;
        memcpy(raw, p, rl);
        raw[rl] = 0;
        squash(raw, item, sizeof(item));
        if (item[0] == '#') {
            if (!strcmp(item + 1, hex)) return true;
        } else if (item[0]) {
            size_t il = strlen(item);
            if ((cs[0] && !strncmp(cs, item, il)) || (reg[0] && !strncmp(reg, item, il))) return true;
            if (il == 6 && !strcmp(item, hex)) return true;
        }
        if (!e) break;
        p = e + 1;
    }
    return false;
}

/* ---------------- drawn position ---------------- */

void fl_position_at(const flight_t &f, float t_s, double *lat, double *lon, float *trk)
{
    *lat = f.lat;
    *lon = f.lon;
    if (trk) *trk = f.track;
    if (f.ground || !f.has_track || f.gs_kt < 30) return;
    double t = t_s < 0 ? 0 : t_s > 120 ? 120 : t_s;
    double v = f.gs_kt * 0.514444; /* m/s */
    double th0 = f.track * M_PI / 180.0;
    double east, north, th1 = th0;
    /* a reported turn (|rate| >= 0.1 deg/s) bends the path for up to 45 s, then
       it goes on straight: turns rarely last longer, and a wrong guess should
       not curl an aircraft round in circles */
    double w = fabs(f.trk_rate) >= 0.1f ? f.trk_rate * M_PI / 180.0 : 0;
    double tt = t < 45 ? t : 45;
    if (w != 0) {
        th1 = th0 + w * tt;
        east = v / w * (cos(th0) - cos(th1));
        north = v / w * (sin(th1) - sin(th0));
        east += v * (t - tt) * sin(th1);
        north += v * (t - tt) * cos(th1);
    } else {
        east = v * t * sin(th0);
        north = v * t * cos(th0);
    }
    *lat += north / 111320.0;
    *lon += east / (111320.0 * cos(f.lat * M_PI / 180.0));
    if (trk) {
        double d = fmod(th1 * 180.0 / M_PI, 360.0);
        *trk = (float)(d < 0 ? d + 360 : d);
    }
}

/* ---------------- favourite locations ---------------- */

bool fl_fav_add(const char *name, double lat, double lon)
{
    if (!name || !name[0] || std::isnan(lat) || std::isnan(lon)) return false;
    int slot = -1;
    for (int i = 0; i < FL_FAV_MAX; i++) {
        fl_fav_t &f = g_settings.fl_fav[i];
        if (f.name[0] && !strncasecmp(f.name, name, sizeof(f.name) - 1)) {
            slot = i;
            break;
        }
        if (!f.name[0] && slot < 0) slot = i;
    }
    if (slot < 0) return false;
    fl_fav_t &f = g_settings.fl_fav[slot];
    strlcpy(f.name, name, sizeof(f.name));
    f.lat = (float)lat;
    f.lon = (float)lon;
    app_settings_save();
    return true;
}

void fl_fav_del(int i)
{
    if (i < 0 || i >= FL_FAV_MAX) return;
    for (int k = i; k + 1 < FL_FAV_MAX; k++) g_settings.fl_fav[k] = g_settings.fl_fav[k + 1];
    g_settings.fl_fav[FL_FAV_MAX - 1] = {};
    app_settings_save();
}
