/* sv_race.h - FAST preset (G3): the math of racing the panel beam. Pure, host-tested (test_race.c).
 *
 * The idea (GPL-3.0, own implementation): instead of handing the panel a finished field, every row is scaled into
 * the NV12 buffer that is on the panel the moment the decoder has it, and the panel's refresh is placed just
 * after those writes. That needs the panel to refresh exactly as often as the camera sends fields, so its timing is
 * set once per video session: the pixel clock is fixed (237.6 MHz), the period is h_total * v_total pixels, and
 * among the many (h, v) pairs one is picked that hits the camera's field period within a few ppm while its row
 * time stays close to the rate the field's lines arrive at.
 *
 * Times in us, on CLOCK_MONOTONIC (the panel's vsync and the row writes are both stamped there). */
#ifndef SV_RACE_H
#define SV_RACE_H
#include <math.h>

#define RC_V_MIN     1112         /* v_total range tried (the panel's own 100 Hz mode has 1112 rows) */
#define RC_V_MAX     1320
#define RC_ROWS      1080
#define RC_BLANK     16           /* rows from the vsync event to the first row shown (vsync at v_total - 16) */
#define RC_SLOWER    3e-6         /* panel a little slower than the camera: rows then drift early, never late */

/* (-T/2, T/2] */
static inline double rc_mod(double x, double T) { return x - T * floor(x / T); }   /* [0, T): floor inlines, fmod is libm */
static inline double rc_wrap(double x, double T)
{
    x = rc_mod(x, T);
    if (x > T / 2) x -= T;
    if (x <= -T / 2) x += T;
    return x;
}

/* us per panel row */
static inline double rc_row_us(int h, double pix_mhz) { return h / pix_mhz; }
static inline double rc_period_us(int h, int v, double pix_mhz) { return (double)h * v / pix_mhz; }

/* Rows of a field arrive at: field lines * line time / 1080 output rows */
static inline double rc_in_row_us(int field_lines, int pal) { return field_lines * (pal ? 64.0 : 63.5556) / RC_ROWS; }

/* Pick (h, v) for a refresh of `period` us: rate error first (1 ppm drifts 1 ms in 17 min; row-speed mismatch only
 * moves the lead between top and bottom of the field), then rows that keep up with the lines. With the fixed pixel
 * clock the best pair is 0..6.5 ppm slow. Returns the period error in ppm (>= 0: never faster). */
static inline double rc_pick_hv(double period, double pix_mhz, double in_row_us, int *h_out, int *v_out)
{
    const double want = period * pix_mhz;        /* pixels per refresh */
    double best = 1e30, ppm_best = 0;
    *h_out = 0; *v_out = 0;
    for (int v = RC_V_MIN; v <= RC_V_MAX; v++) {
        const double h = ceil(want / v);         /* ceil: never shorter than wanted */
        const double ppm = (h * v / want - 1.0) * 1e6;
        const double mism = fabs(h / pix_mhz - in_row_us) * RC_ROWS;   /* us the panel gains/loses over a field */
        const double cost = ppm * 1000.0 + mism;
        if (cost < best) { best = cost; ppm_best = ppm; *h_out = (int)h; *v_out = v; }
    }
    return ppm_best;
}

/* Rows [r0..) written at w must be on the panel no earlier than w + lead: the latest vsync that still satisfies
 * that is the field's anchor A = w + lead - (RC_BLANK + r0) * row. The panel's vsync for the field should sit at the
 * largest A of its batches (the tightest one). */
static inline double rc_anchor(double w, int r0, double lead, double row_us)
{
    return w + lead - (RC_BLANK + r0) * row_us;
}

/* Least-squares slope/intercept of y over x (n points). 0 = ok. */
static inline int rc_fit(const double *x, const double *y, int n, double *slope, double *icpt)
{
    if (n < 2) return -1;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (int i = 0; i < n; i++) { sx += x[i]; sy += y[i]; sxx += x[i] * x[i]; sxy += x[i] * y[i]; }
    const double d = n * sxx - sx * sx;
    if (fabs(d) < 1e-12) return -1;
    *slope = (n * sxy - sx * sy) / d;
    *icpt = (sy - *slope * sx) / n;
    return 0;
}

/* in-place insertion sort, then the k-th smallest */
static inline double rc_kth(double *a, int n, int k)
{
    for (int i = 1; i < n; i++) {
        double x = a[i];
        int j = i;
        for (; j > 0 && a[j - 1] > x; j--) a[j] = a[j - 1];
        a[j] = x;
    }
    return a[k < 0 ? 0 : k >= n ? n - 1 : k];
}
#endif
