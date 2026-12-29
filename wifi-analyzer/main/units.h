#pragma once
/* Display units for the flight radar and satellites (g_settings.fl_units).
   Data stays in the feed's units internally (feet, knots, ft/min, km); these
   only format it. */
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>

#include "app_settings.h"

enum { UNITS_METRIC = 0, UNITS_AVIATION = 1, UNITS_IMPERIAL = 2, UNITS_N };

#define UNITS_OPTIONS "Metric (m, km/h, km)\nAviation (ft, kt, NM)\nImperial (ft, mph, mi)"

static inline int units_mode(void)
{
    return g_settings.fl_units < UNITS_N ? (int)g_settings.fl_units : (int)UNITS_METRIC;
}

/* distance unit: km, NM or mi */
static inline const char *u_dist_unit(void)
{
    static const char *U[] = {"km", "NM", "mi"};
    return U[units_mode()];
}

static inline double u_km_per_unit(void)
{
    static const double K[] = {1.0, 1.852, 1.609344};
    return K[units_mode()];
}

/* "12.3 km" / "6.6 NM"; decimals = 0 or 1 (1 below 10 units when decimals < 0) */
static inline void u_dist(char *b, size_t n, double km, int decimals = 1)
{
    double v = km / u_km_per_unit();
    if (decimals < 0) decimals = fabs(v) < 10 ? 1 : 0;
    snprintf(b, n, "%.*f %s", decimals, v, u_dist_unit());
}

/* altitude from feet: "10970 m" / "FL360" / "36,000 ft" */
static inline void u_alt_ft(char *b, size_t n, int ft)
{
    switch (units_mode()) {
    case UNITS_AVIATION:
        if (ft >= 10000) snprintf(b, n, "FL%03d", (ft + 50) / 100);
        else snprintf(b, n, "%d ft", ft);
        break;
    case UNITS_IMPERIAL:
        if (ft >= 1000 || ft <= -1000) snprintf(b, n, "%d,%03d ft", ft / 1000, std::abs(ft % 1000));
        else snprintf(b, n, "%d ft", ft);
        break;
    default: {
        int m = (int)lround(ft * 0.3048);
        if (m >= 1000) m = (m + 5) / 10 * 10;
        snprintf(b, n, "%d m", m);
    }
    }
}

/* ground speed from knots: "833 km/h" / "450 kt" / "518 mph" */
static inline void u_speed_kt(char *b, size_t n, double kt)
{
    switch (units_mode()) {
    case UNITS_AVIATION: snprintf(b, n, "%d kt", (int)lround(kt)); break;
    case UNITS_IMPERIAL: snprintf(b, n, "%d mph", (int)lround(kt * 1.150779)); break;
    default: snprintf(b, n, "%d km/h", (int)lround(kt * 1.852));
    }
}

/* speed from km/h (satellites: 27600 km/h) */
static inline void u_speed_kmh(char *b, size_t n, double kmh)
{
    u_speed_kt(b, n, kmh / 1.852);
}

/* vertical rate from ft/min, signed: "+4.1 m/s" / "+800 fpm" / "+800 ft/min" */
static inline void u_vrate_fpm(char *b, size_t n, double fpm)
{
    switch (units_mode()) {
    case UNITS_AVIATION: snprintf(b, n, "%+d fpm", (int)lround(fpm)); break;
    case UNITS_IMPERIAL: snprintf(b, n, "%+d ft/min", (int)lround(fpm)); break;
    default: snprintf(b, n, "%+.1f m/s", fpm * 0.00508);
    }
}
