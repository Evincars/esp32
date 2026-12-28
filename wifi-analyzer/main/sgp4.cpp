#include "sgp4.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

/* WGS-72, as the element sets are fitted with it */
static const double MU = 398600.8, RE = 6378.135, J2 = 0.001082616, J3 = -0.00000253881, J4 = -0.00000165597;
static const double TWOPI = 2.0 * M_PI, D2R = M_PI / 180.0, X2O3 = 2.0 / 3.0;
static double xke(void) { return 60.0 / sqrt(RE * RE * RE / MU); }

bool sgp4_init(sgp4_t *s, double epoch_jd, double incl_deg, double raan_deg, double ecc, double argp_deg,
               double ma_deg, double mm_rev_day, double bstar)
{
    *s = {};
    if (!(mm_rev_day > 0) || ecc < 0 || ecc >= 1) return false;
    s->epoch_jd = epoch_jd;
    s->bstar = bstar;
    s->inclo = incl_deg * D2R;
    s->nodeo = raan_deg * D2R;
    s->ecco = ecc;
    s->argpo = argp_deg * D2R;
    s->mo = ma_deg * D2R;
    s->no_kozai = mm_rev_day * TWOPI / 1440.0;
    const double XKE = xke(), J3OJ2 = J3 / J2;

    /* initl: un-Kozai the mean motion, epoch quantities */
    double eccsq = ecc * ecc, omeosq = 1.0 - eccsq, rteosq = sqrt(omeosq);
    double cosio = cos(s->inclo), cosio2 = cosio * cosio;
    double ak = pow(XKE / s->no_kozai, X2O3);
    double d1 = 0.75 * J2 * (3.0 * cosio2 - 1.0) / (rteosq * omeosq);
    double del = d1 / (ak * ak);
    double adel = ak * (1.0 - del * del - del * (1.0 / 3.0 + 134.0 * del * del / 81.0));
    del = d1 / (adel * adel);
    double no = s->no_kozai / (1.0 + del);
    s->no_unkozai = no;
    double ao = pow(XKE / no, X2O3);
    double sinio = sin(s->inclo);
    double po = ao * omeosq;
    double con42 = 1.0 - 5.0 * cosio2;
    s->con41 = -con42 - cosio2 - cosio2;
    double posq = po * po;
    double rp = ao * (1.0 - ecc);
    if (TWOPI / no >= 225.0) return false; /* deep space: SDP4 not implemented */

    /* sgp4init, near-earth part */
    double ss = 78.0 / RE + 1.0;
    double qzms2t = pow((120.0 - 78.0) / RE, 4.0);
    s->isimp = rp < (220.0 / RE + 1.0);
    double sfour = ss, qzms24 = qzms2t;
    double perige = (rp - 1.0) * RE;
    if (perige < 156.0) {
        sfour = perige - 78.0;
        if (perige < 98.0) sfour = 20.0;
        qzms24 = pow((120.0 - sfour) / RE, 4.0);
        sfour = sfour / RE + 1.0;
    }
    double pinvsq = 1.0 / posq;
    double tsi = 1.0 / (ao - sfour);
    s->eta = ao * ecc * tsi;
    double etasq = s->eta * s->eta, eeta = ecc * s->eta;
    double psisq = fabs(1.0 - etasq);
    double coef = qzms24 * pow(tsi, 4.0);
    double coef1 = coef / pow(psisq, 3.5);
    double cc2 = coef1 * no *
                 (ao * (1.0 + 1.5 * etasq + eeta * (4.0 + etasq)) +
                  0.375 * J2 * tsi / psisq * s->con41 * (8.0 + 3.0 * etasq * (8.0 + etasq)));
    s->cc1 = bstar * cc2;
    double cc3 = 0.0;
    if (ecc > 1.0e-4) cc3 = -2.0 * coef * tsi * J3OJ2 * no * sinio / ecc;
    s->x1mth2 = 1.0 - cosio2;
    s->cc4 = 2.0 * no * coef1 * ao * omeosq *
             (s->eta * (2.0 + 0.5 * etasq) + ecc * (0.5 + 2.0 * etasq) -
              J2 * tsi / (ao * psisq) *
                  (-3.0 * s->con41 * (1.0 - 2.0 * eeta + etasq * (1.5 - 0.5 * eeta)) +
                   0.75 * s->x1mth2 * (2.0 * etasq - eeta * (1.0 + etasq)) * cos(2.0 * s->argpo)));
    s->cc5 = 2.0 * coef1 * ao * omeosq * (1.0 + 2.75 * (etasq + eeta) + eeta * etasq);
    double cosio4 = cosio2 * cosio2;
    double temp1 = 1.5 * J2 * pinvsq * no;
    double temp2 = 0.5 * temp1 * J2 * pinvsq;
    double temp3 = -0.46875 * J4 * pinvsq * pinvsq * no;
    s->mdot = no + 0.5 * temp1 * rteosq * s->con41 + 0.0625 * temp2 * rteosq * (13.0 - 78.0 * cosio2 + 137.0 * cosio4);
    s->argpdot = -0.5 * temp1 * con42 + 0.0625 * temp2 * (7.0 - 114.0 * cosio2 + 395.0 * cosio4) +
                 temp3 * (3.0 - 36.0 * cosio2 + 49.0 * cosio4);
    double xhdot1 = -temp1 * cosio;
    s->nodedot = xhdot1 + (0.5 * temp2 * (4.0 - 19.0 * cosio2) + 2.0 * temp3 * (3.0 - 7.0 * cosio2)) * cosio;
    s->omgcof = bstar * cc3 * cos(s->argpo);
    s->xmcof = 0.0;
    if (ecc > 1.0e-4) s->xmcof = -X2O3 * coef * bstar / eeta;
    s->nodecf = 3.5 * omeosq * xhdot1 * s->cc1;
    s->t2cof = 1.5 * s->cc1;
    if (fabs(cosio + 1.0) > 1.5e-12) s->xlcof = -0.25 * J3OJ2 * sinio * (3.0 + 5.0 * cosio) / (1.0 + cosio);
    else s->xlcof = -0.25 * J3OJ2 * sinio * (3.0 + 5.0 * cosio) / 1.5e-12;
    s->aycof = -0.5 * J3OJ2 * sinio;
    s->delmo = pow(1.0 + s->eta * cos(s->mo), 3);
    s->sinmao = sin(s->mo);
    s->x7thm1 = 7.0 * cosio2 - 1.0;
    if (!s->isimp) {
        double cc1sq = s->cc1 * s->cc1;
        s->d2 = 4.0 * ao * tsi * cc1sq;
        double temp = s->d2 * tsi * s->cc1 / 3.0;
        s->d3 = (17.0 * ao + sfour) * temp;
        s->d4 = 0.5 * temp * ao * tsi * (221.0 * ao + 31.0 * sfour) * s->cc1;
        s->t3cof = s->d2 + 2.0 * cc1sq;
        s->t4cof = 0.25 * (3.0 * s->d3 + s->cc1 * (12.0 * s->d2 + 10.0 * cc1sq));
        s->t5cof = 0.2 * (3.0 * s->d4 + 12.0 * s->cc1 * s->d3 + 6.0 * s->d2 * s->d2 + 15.0 * cc1sq * (2.0 * s->d2 + cc1sq));
    }
    return true;
}

bool sgp4_run(const sgp4_t *s, double t, double r[3], double v[3])
{
    const double XKE = xke(), VKMPERSEC = RE * XKE / 60.0;
    double xmdf = s->mo + s->mdot * t;
    double argpdf = s->argpo + s->argpdot * t;
    double nodedf = s->nodeo + s->nodedot * t;
    double argpm = argpdf, mm = xmdf;
    double t2 = t * t;
    double nodem = nodedf + s->nodecf * t2;
    double tempa = 1.0 - s->cc1 * t;
    double tempe = s->bstar * s->cc4 * t;
    double templ = s->t2cof * t2;
    if (!s->isimp) {
        double delomg = s->omgcof * t;
        double delmtemp = 1.0 + s->eta * cos(xmdf);
        double delm = s->xmcof * (delmtemp * delmtemp * delmtemp - s->delmo);
        double temp = delomg + delm;
        mm = xmdf + temp;
        argpm = argpdf - temp;
        double t3 = t2 * t, t4 = t3 * t;
        tempa = tempa - s->d2 * t2 - s->d3 * t3 - s->d4 * t4;
        tempe = tempe + s->bstar * s->cc5 * (sin(mm) - s->sinmao);
        templ = templ + s->t3cof * t3 + t4 * (s->t4cof + t * s->t5cof);
    }
    double nm = s->no_unkozai, em = s->ecco, inclm = s->inclo;
    if (nm <= 0.0) return false;
    double am = pow(XKE / nm, X2O3) * tempa * tempa;
    nm = XKE / pow(am, 1.5);
    em = em - tempe;
    if (em >= 1.0 || em < -0.001 || am < 0.95) return false;
    if (em < 1.0e-6) em = 1.0e-6;
    mm = mm + s->no_unkozai * templ;
    double xlm = mm + argpm + nodem;
    nodem = fmod(nodem, TWOPI);
    argpm = fmod(argpm, TWOPI);
    xlm = fmod(xlm, TWOPI);
    mm = fmod(xlm - argpm - nodem, TWOPI);
    double sinip = sin(inclm), cosip = cos(inclm);

    /* long period periodics */
    double axnl = em * cos(argpm);
    double temp = 1.0 / (am * (1.0 - em * em));
    double aynl = em * sin(argpm) + temp * s->aycof;
    double xl = mm + argpm + nodem + temp * s->xlcof * axnl;

    /* Kepler's equation */
    double u = fmod(xl - nodem, TWOPI);
    double eo1 = u, tem5 = 9999.9, sineo1 = 0, coseo1 = 0;
    for (int ktr = 1; fabs(tem5) >= 1.0e-12 && ktr <= 10; ktr++) {
        sineo1 = sin(eo1);
        coseo1 = cos(eo1);
        tem5 = 1.0 - coseo1 * axnl - sineo1 * aynl;
        tem5 = (u - aynl * coseo1 + axnl * sineo1 - eo1) / tem5;
        if (fabs(tem5) >= 0.95) tem5 = tem5 > 0.0 ? 0.95 : -0.95;
        eo1 = eo1 + tem5;
    }

    /* short period preliminary quantities */
    double ecose = axnl * coseo1 + aynl * sineo1;
    double esine = axnl * sineo1 - aynl * coseo1;
    double el2 = axnl * axnl + aynl * aynl;
    double pl = am * (1.0 - el2);
    if (pl < 0.0) return false;
    double rl = am * (1.0 - ecose);
    double rdotl = sqrt(am) * esine / rl;
    double rvdotl = sqrt(pl) / rl;
    double betal = sqrt(1.0 - el2);
    temp = esine / (1.0 + betal);
    double sinu = am / rl * (sineo1 - aynl - axnl * temp);
    double cosu = am / rl * (coseo1 - axnl + aynl * temp);
    double su = atan2(sinu, cosu);
    double sin2u = (cosu + cosu) * sinu;
    double cos2u = 1.0 - 2.0 * sinu * sinu;
    temp = 1.0 / pl;
    double temp1 = 0.5 * J2 * temp;
    double temp2 = temp1 * temp;

    /* short periodics */
    double mrt = rl * (1.0 - 1.5 * temp2 * betal * s->con41) + 0.5 * temp1 * s->x1mth2 * cos2u;
    su = su - 0.25 * temp2 * s->x7thm1 * sin2u;
    double xnode = nodem + 1.5 * temp2 * cosip * sin2u;
    double xinc = inclm + 1.5 * temp2 * cosip * sinip * cos2u;
    double mvt = rdotl - nm * temp1 * s->x1mth2 * sin2u / XKE;
    double rvdot = rvdotl + nm * temp1 * (s->x1mth2 * cos2u + 1.5 * s->con41) / XKE;

    double sinsu = sin(su), cossu = cos(su), snod = sin(xnode), cnod = cos(xnode), sini = sin(xinc), cosi = cos(xinc);
    double xmx = -snod * cosi, xmy = cnod * cosi;
    double ux = xmx * sinsu + cnod * cossu, uy = xmy * sinsu + snod * cossu, uz = sini * sinsu;
    double vx = xmx * cossu - cnod * sinsu, vy = xmy * cossu - snod * sinsu, vz = sini * cossu;
    r[0] = mrt * ux * RE;
    r[1] = mrt * uy * RE;
    r[2] = mrt * uz * RE;
    v[0] = (mvt * ux + rvdot * vx) * VKMPERSEC;
    v[1] = (mvt * uy + rvdot * vy) * VKMPERSEC;
    v[2] = (mvt * uz + rvdot * vz) * VKMPERSEC;
    return mrt >= 1.0; /* below the surface: decayed */
}

/* ---------------- astronomy ---------------- */

double sgp4_jd_from_unix(double unix_s)
{
    return unix_s / 86400.0 + 2440587.5;
}

double sgp4_jd_from_iso(const char *iso)
{
    int Y, M, D, h, m;
    double sec;
    if (!iso || sscanf(iso, "%d-%d-%dT%d:%d:%lf", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
    if (M < 1 || M > 12 || D < 1 || D > 31) return 0;
    /* days from 1970-01-01 (proleptic Gregorian) */
    int y = Y - (M <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = (long)era * 146097 + doe - 719468;
    return 2440587.5 + days + (h * 3600.0 + m * 60.0 + sec) / 86400.0;
}

double sgp4_gmst(double jd)
{
    double tut1 = (jd - 2451545.0) / 36525.0;
    double temp = -6.2e-6 * tut1 * tut1 * tut1 + 0.093104 * tut1 * tut1 +
                  (876600.0 * 3600.0 + 8640184.812866) * tut1 + 67310.54841; /* seconds */
    temp = fmod(temp * D2R / 240.0, TWOPI);
    return temp < 0 ? temp + TWOPI : temp;
}

/* unit vector to the Sun, mean equator of date (good to ~0.01 deg) */
static void sun_dir(double jd, double out[3])
{
    double n = jd - 2451545.0;
    double L = fmod(280.460 + 0.9856474 * n, 360.0) * D2R;
    double g = fmod(357.528 + 0.9856003 * n, 360.0) * D2R;
    double lam = L + (1.915 * sin(g) + 0.020 * sin(2 * g)) * D2R;
    double eps = (23.439 - 0.0000004 * n) * D2R;
    out[0] = cos(lam);
    out[1] = cos(eps) * sin(lam);
    out[2] = sin(eps) * sin(lam);
}

/* WGS-84 */
static const double A84 = 6378.137, E2 = 6.69437999014e-3;

static void geodetic_to_ecef(double lat, double lon, double h, double out[3])
{
    double sl = sin(lat * D2R), cl = cos(lat * D2R);
    double N = A84 / sqrt(1 - E2 * sl * sl);
    out[0] = (N + h) * cl * cos(lon * D2R);
    out[1] = (N + h) * cl * sin(lon * D2R);
    out[2] = (N * (1 - E2) + h) * sl;
}

static void teme_to_ecef(const double r[3], double gmst, double out[3])
{
    double c = cos(gmst), s = sin(gmst);
    out[0] = c * r[0] + s * r[1];
    out[1] = -s * r[0] + c * r[1];
    out[2] = r[2];
}

void sgp4_look(const double r[3], double jd, double obs_lat, double obs_lon, double obs_alt_km, sgp4_look_t *out)
{
    double g = sgp4_gmst(jd), e[3];
    teme_to_ecef(r, g, e);

    /* sub-satellite point */
    double p = sqrt(e[0] * e[0] + e[1] * e[1]);
    double lat = atan2(e[2], p * (1 - E2)), h = 0;
    for (int i = 0; i < 4; i++) {
        double sl = sin(lat), N = A84 / sqrt(1 - E2 * sl * sl);
        h = p / cos(lat) - N;
        lat = atan2(e[2], p * (1 - E2 * N / (N + h)));
    }
    out->lat = lat / D2R;
    out->lon = atan2(e[1], e[0]) / D2R;
    out->alt_km = h;

    /* look angles (east-north-up at the observer) */
    double o[3];
    geodetic_to_ecef(obs_lat, obs_lon, obs_alt_km, o);
    double d[3] = {e[0] - o[0], e[1] - o[1], e[2] - o[2]};
    double sf = sin(obs_lat * D2R), cf = cos(obs_lat * D2R), sl = sin(obs_lon * D2R), cl = cos(obs_lon * D2R);
    double east = -sl * d[0] + cl * d[1];
    double north = -sf * cl * d[0] - sf * sl * d[1] + cf * d[2];
    double up = cf * cl * d[0] + cf * sl * d[1] + sf * d[2];
    double rng = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    double az = atan2(east, north) / D2R;
    out->az = az < 0 ? az + 360 : az;
    out->el = asin(up / rng) / D2R;
    out->range_km = rng;

    /* Earth's shadow as a cylinder (penumbra ignored) */
    double sd[3];
    sun_dir(jd, sd);
    double dot = r[0] * sd[0] + r[1] * sd[1] + r[2] * sd[2];
    if (dot > 0) {
        out->sunlit = true;
    } else {
        double px = r[0] - dot * sd[0], py = r[1] - dot * sd[1], pz = r[2] - dot * sd[2];
        out->sunlit = sqrt(px * px + py * py + pz * pz) > A84;
    }
}

double sgp4_sun_el(double jd, double obs_lat, double obs_lon)
{
    double sd[3], e[3];
    sun_dir(jd, sd);
    teme_to_ecef(sd, sgp4_gmst(jd), e);
    double sf = sin(obs_lat * D2R), cf = cos(obs_lat * D2R), sl = sin(obs_lon * D2R), cl = cos(obs_lon * D2R);
    double up = cf * cl * e[0] + cf * sl * e[1] + sf * e[2];
    return asin(up) / D2R;
}
