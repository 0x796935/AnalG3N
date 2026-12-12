/* cvbs_int.h - decoder internals shared by the cvbs_*.c files (not for the daemon). */
#ifndef CVBS_INT_H
#define CVBS_INT_H

#include "cvbs.h"

#ifdef CVBS_DEBUG
#include <stdio.h>
#define DBG(...) fprintf(stderr, __VA_ARGS__)
#else
#define DBG(...) ((void)0)
#endif
#ifdef CVBS_PROF
#include <time.h>
extern double cvbs_prof[8];
static inline double prof_now(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
#define PROF_T(v) double v = prof_now()
#define PROF_ADD(i, v) (cvbs_prof[i] += prof_now() - (v))
#else
#define PROF_T(v) ((void)0)
#define PROF_ADD(i, v) ((void)0)
#endif

#define ACQ_MAX  (1u << 19)          /* acquisition window, samples */
#define EH_N     256                 /* H-edge history (grid fit) */
#define LRAW     1100                /* input samples of one line (15.36 MSPS: ~920 incl. taps) */
#define NAL      128                 /* aligned line slots: a whole strip + comb neighbours (power of two) */
#define NSL      4                   /* max parallel slices */
#define SP       64                  /* interpolation phases */
#define ST       8                   /* interpolation taps */
#define XB       64                  /* pixels kept before the active window (the burst runs through the chroma path) */
#define PXO      (XB + 4)            /* index of pixel 0 in px[] (4 more for the filters) */
#define PX_N     (PXO + CVBS_W + 8)  /* line on the 640-px grid: px[PXO + x], x = -XB-4 .. 647 */

typedef struct {
    float   px[PX_N];                /* composite on the line-locked pixel grid (same offset from the H edge on all lines) */
    float   bre, bim;                /* burst phasor (absolute carrier phase) */
    float   cth, sth;                /* cos / sin of the carrier phase of pixel 0 */
    int64_t lam;                     /* line index, INT64_MIN = empty */
    int     ok;                      /* 0 = in a hole / not available */
    int   nclk, nin;               /* FM clicks removed / input samples (noise telemetry) */
} cvbs_aline_t;

typedef struct {                     /* per-slice line scratch */
    float   raw[LRAW], raw2[LRAW];
    uint16_t hraw[LRAW + 8], hraw2[LRAW + 8];   /* half-precision input (cfg.fp16 load path) */
} cvbs_scr_t;

typedef struct { float rre, rim, gu, gv; int color; } cvbs_rowc_t;

struct cvbs {
    cvbs_cfg_t        cfg;
    const cvbs_std_t *std;
    double  spu, L_nom;

    /* line grid: t(lam) = ga + gb * (lam - gl), absolute samples */
    double  ga, gb;
    int64_t gl;
    int64_t eh_lam[EH_N];
    double  eh_t[EH_N];
    int     eh_n, eh_w;
    int64_t lam_meas;                /* lines < lam_meas already measured */

    /* field */
    int     have_grid;               /* grid + field origin valid (flywheel runs) */
    int     locked;                  /* edges agree with the grid */
    int64_t lam0;                    /* line index of field line 0 of the field being built */
    int     par, il_score, vs_prev_ok, vs_prev_par;
    int64_t vs_prev_lam0;
    int     step[2];                 /* learned field step after a par 0 / par 1 field */
    int     strip, weak, vs_done, adv_pending;
    uint64_t need;

    /* levels (codes, polarity applied) */
    float   tip, blank, sync_h;

    /* chroma */
    double  wsc;                     /* carrier, rad per input sample */
    float   ref_re, ref_im, ref_mag; /* smoothed burst phasor, smoothed |burst| */
    int     color_on;
    uint32_t clk_n, clk_s;           /* clicks / samples in the current field */
    int     burst_rej;               /* bursts skipped in a row as outliers */
    float   pal_pol;                 /* PAL V-switch polarity vs line number (EMA of +-1) */
    float   agree;                   /* HYBRID: EMA of bursts agreeing with the line comb_d before (same phase) */

    cvbs_aline_t al[NAL];
    float   sinc[SP][ST];             /* input -> pixel grid: low-pass interpolator */
    uint16_t sinch[SP][ST];           /* the same in IEEE half precision (cfg.fp16 load path) */
    float   bp[3];                    /* chroma band-pass on the pixel grid: centre, +-1, +-2 */
    float   mk[4];                    /* comb match: subcarrier notch, then 3-px mean (7 taps: centre .. +-3) */
    float   lo_c[PX_N], lo_s[PX_N];   /* cos / sin (dth * x), x = j - PXO: carrier phase past pixel 0 */
    double  pp, th0, dth, lo_gb;      /* pixel pitch (samples); carrier phase of pixel 0 past the H edge; per pixel;
                                         line length the tables were made for */
    cvbs_scr_t scr[NSL];              /* per-slice scratch */
    cvbs_rowc_t rowc[CVBS_H_MAX];     /* per-row chroma reference (sequential burst PLL) */

    /* output */
    int      rows;                   /* active rows of the current standard */
    uint32_t *fb;                                 /* current field: one of fbuf, rotating with hist */
    uint8_t  row_ok[CVBS_H_MAX];     /* 1 decoded, 2 concealed, 0 pending */
#define NHIST 4
    uint32_t fbuf[NHIST + 1][CVBS_W * CVBS_H_MAX]; /* the current field and the history, no copies */
    uint32_t *hist[NHIST], *spare;               /* presented fields, ring: hist[hh] newest; spare = evicted */
    uint8_t  hl[NHIST][CVBS_W * CVBS_H_MAX];     /* their luma (concealment motion test) */
    int      hist_par[NHIST], hist_n, hh, out_par;
    int      pushed;                     /* the current field is already hist[hh] (closed, not advanced) */
    uint8_t  yh[2][CVBS_W * CVBS_H_MAX];  /* temporal NR: filtered luma (0..255) of the last field per parity */
    int      yh_ok[2];
    int      gap_cut;                    /* last concealment decision (gaps across strips) */
    int      yuv;                        /* fields hold YUV rows (cfg.preset == HYBRID) */
    const uint8_t *grain_prev;           /* HYBRID: last same-parity field for the grain filter, 0 = none */
    uint8_t  held[CVBS_H_MAX];           /* HYBRID: fields in a row this row was held from history */

    int8_t   acq[ACQ_MAX];
    cvbs_stats_t st;
};

static inline float cvbs_vget(const cvbs_t *d, const cvbs_view_t *v, uint64_t s)
{
    int x = (int8_t)v->buf[s & v->mask];
    return (float)(d->cfg.invert ? -x : x);
}

/* cvbs_sync.c */
int    cvbs_in_hole(const cvbs_view_t *v, double s, double e);
double cvbs_gt(const cvbs_t *d, int64_t lam);
void   cvbs_grid_add(cvbs_t *d, int64_t lam, double t);
void   cvbs_grid_fit(cvbs_t *d);
int    cvbs_measure(const cvbs_t *d, const cvbs_view_t *v, double pred, double win, double *edge, float *tip, float *blank,
                    float *x);   /* x: LRAW scratch */
int    cvbs_vsync(cvbs_t *d, const cvbs_view_t *v, int64_t lam0, int jlo, int jhi, int jexp, int64_t *lam0_new, int *par);
int    cvbs_acquire(cvbs_t *d, const cvbs_view_t *v);
void   cvbs_set_std(cvbs_t *d, const cvbs_std_t *s);

/* cvbs_line.c */
void   cvbs_line_init(cvbs_t *d);
void   cvbs_line_grid(cvbs_t *d);
void   cvbs_line_load(cvbs_t *d, const cvbs_view_t *v, int64_t lam, cvbs_scr_t *sc);
void   cvbs_line_chroma_ref(cvbs_t *d, int64_t lam, cvbs_rowc_t *rc);
void   cvbs_line_render(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, cvbs_scr_t *sc, uint32_t *dst,
                        uint8_t *yh, int tnr);
void   cvbs_line_render_yuv(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, uint8_t *dst);   /* HYBRID */

/* cvbs_field.c */
void   cvbs_conceal(cvbs_t *d, int r0, int r1);
void   cvbs_field_push(cvbs_t *d);
const uint32_t *cvbs_hist_k(const cvbs_t *d, int k, int *par);   /* k-th newest presented field (1 = newest) */

/* cvbs_yuv.c (HYBRID fields) */
void   cvbs_grain_row(uint8_t *cur, const uint8_t *prev);       /* temporal grain filter, one YUV row in place */
void   cvbs_grain_row_ref(uint8_t *cur, const uint8_t *prev);   /* the same in plain C (tests) */
void   cvbs_conceal_yuv(cvbs_t *d, int a, int b);
void   cvbs_render_native_rows_yuv(const cvbs_t *d, uint8_t *dst, int pitch, int r0, int r1);
void   cvbs_blit_640x360_yuv(const cvbs_t *d, uint32_t *dst, int aspect_16_9);

static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline int   clampi(int x, int lo, int hi) { return x < lo ? lo : (x > hi ? hi : x); }

#endif
