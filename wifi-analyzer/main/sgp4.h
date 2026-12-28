#pragma once

#include <cstdint>

/* Near-earth SGP4 orbit propagator (Vallado et al., "Revisiting Spacetrack
   Report #3", 2006; WGS-72 constants, "improved" mode off like the reference
   implementation's default) plus the few astronomy helpers the satellite
   tracker needs. Deep-space objects (period >= 225 min) are refused: everything
   bright enough to see in the evening sky from the ground (ISS, Tiangong,
   Hubble, Starlink) is near-earth.

   Elements come from CelesTrak's OMM/CSV format (mean elements, degrees). */

typedef struct {
    /* input */
    double epoch_jd;           /* Julian date (UTC) of the elements */
    double bstar, inclo, nodeo, ecco, argpo, mo, no_kozai; /* rad, rad/min */
    /* initialised by sgp4_init */
    int isimp;
    double aycof, con41, cc1, cc4, cc5, d2, d3, d4, delmo, eta, argpdot, omgcof, sinmao, t2cof, t3cof, t4cof,
        t5cof, x1mth2, x7thm1, mdot, nodedot, xlcof, xmcof, nodecf, no_unkozai;
} sgp4_t;

/* Mean elements as published (degrees, revolutions/day, epoch as a Julian date).
   Returns false for deep-space or malformed elements. */
bool sgp4_init(sgp4_t *s, double epoch_jd, double incl_deg, double raan_deg, double ecc, double argp_deg,
               double ma_deg, double mm_rev_day, double bstar);

/* Position (km) and velocity (km/s) in the TEME frame, `tsince_min` minutes
   after the epoch. Returns false when the orbit has decayed or diverged. */
bool sgp4_run(const sgp4_t *s, double tsince_min, double r[3], double v[3]);

/* ---- astronomy helpers ---- */
double sgp4_jd_from_unix(double unix_s);
/* Julian date from an OMM epoch "2026-12-27T13:44:07.012896" (UTC), 0 on error. */
double sgp4_jd_from_iso(const char *iso);
/* Greenwich mean sidereal time (rad) for a UT1 Julian date. */
double sgp4_gmst(double jd);

typedef struct {
    double lat, lon, alt_km; /* sub-satellite point (WGS-84 geodetic, deg) */
    double az, el, range_km; /* seen from the observer (deg) */
    bool sunlit;             /* outside the Earth's shadow */
} sgp4_look_t;

/* TEME position at time `jd` -> ground point and look angles from the observer. */
void sgp4_look(const double r_teme[3], double jd, double obs_lat, double obs_lon, double obs_alt_km,
               sgp4_look_t *out);
/* Elevation of the Sun's centre (deg) for the observer. */
double sgp4_sun_el(double jd, double obs_lat, double obs_lon);
