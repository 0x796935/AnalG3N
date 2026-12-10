/*
 * fm_cvbs_demod.c — Real-time Analog FPV (NTSC / PAL) FM-CVBS demodulator
 *
 * Self-contained C99 implementation designed for 5.8 GHz analog FPV SDR I/Q
 * streams (30.72 / 15.36 / 7.68 MSPS). Supports:
 *   - Envelope-gated FM click blanking for low-SNR threshold extension
 *   - LM1881-style sync separator + matched-filter flywheel fallback
 *   - Phase-preserving free-run holdover (eliminates horizontal tear on missed syncs)
 *   - Continuous-clock subcarrier burst PLL with crystal-drift tracking &
 *     zero-phase chroma filtering (holds color across full 240/288-line fields)
 */

#include "fm_cvbs_demod.h"

/* Optional stage profiler (host / NDK bench builds only: -DCVBS_PROF). Zero cost otherwise. */
#ifdef CVBS_PROF
#include <time.h>
double g_cprof_us[8]; /* 0 analyze, 1 burst, 2 render, 3 postprocess, 4 segment total */
static inline double cprof_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec * 1e-3;
}
#define CPROF_BEGIN(v) double v = cprof_now()
#define CPROF_END(v, i) (g_cprof_us[i] += cprof_now() - (v))
#else
#define CPROF_BEGIN(v) ((void)0)
#define CPROF_END(v, i) ((void)0)
#endif

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define CVBS_HAS_NEON 1
#else
#define CVBS_HAS_NEON 0
#endif


#define PI_F          3.14159265358979323846f
#define TWO_PI_F      6.28318530717958647692f
#define INV_TWO_PI_F  0.15915494309189533577f
#define HALF_PI_F     1.57079632679489661923f
#define TWO_PI_D      6.283185307179586476925286766559

/* Zero-libm freestanding math helpers (ARM64 fsqrt / Newton-Raphson, exact double trig) */
static inline float fast_sqrtf(float x)
{
    if (x <= 0.0f) return 0.0f;
#if defined(__aarch64__)
    float r;
    __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
    return r;
#else
    union { float f; uint32_t u; } v = { x };
    v.u = 0x5f3759dfu - (v.u >> 1);
    float inv = v.f;
    inv = inv * (1.5f - 0.5f * x * inv * inv);
    inv = inv * (1.5f - 0.5f * x * inv * inv);
    return x * inv;
#endif
}

static inline double wrap_2pi_d(double x)
{
    const double inv_2pi = 0.15915494309189533576888376337251;
    int64_t k = (int64_t)(x * inv_2pi);
    x -= (double)k * TWO_PI_D;
    if (x < 0.0) x += TWO_PI_D;
    else if (x >= TWO_PI_D) x -= TWO_PI_D;
    return x;
}

/* High-accuracy freestanding sin/cos in double (< 1e-7 err, used only on 38-sample burst) */
static inline double fs_sin_d(double x)
{
    x = wrap_2pi_d(x);
    if (x > 3.14159265358979323846) x -= TWO_PI_D;
    int neg = 0;
    if (x < 0.0) { x = -x; neg = 1; }
    if (x > 1.57079632679489661923) x = 3.14159265358979323846 - x;
    double x2 = x * x;
    double r = x * (1.0 + x2 * (-1.0/6.0 + x2 * (1.0/120.0 + x2 * (-1.0/5040.0 + x2 * (1.0/362880.0)))));
    return neg ? -r : r;
}

static inline double fs_cos_d(double x)
{
    return fs_sin_d(x + 1.57079632679489661923);
}

static inline float fs_hypot_f(double a, double b)
{
    return fast_sqrtf((float)(a * a + b * b));
}


/* Fast rational atan2 approximation: max error < 0.004 rad, zero libm calls */
static inline float fast_atan2f(float y, float x)
{
    float ax = x < 0.0f ? -x : x;
    float ay = y < 0.0f ? -y : y;
    float mn = ax < ay ? ax : ay;
    float mx = ax > ay ? ax : ay;
    if (mx < 1e-12f) return 0.0f;
    float a = mn / mx;
    float s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = HALF_PI_F - r;
    if (x < 0.0f) r = PI_F - r;
    if (y < 0.0f) r = -r;
    return r;
}

/* O(1) fast sin/cos approximation via Bhaskara/parabolic polynomial for chroma LO */
static inline float fast_sinf(float x)
{
    float k = (float)(int)(x * INV_TWO_PI_F + (x >= 0.0f ? 0.5f : -0.5f));
    x -= k * TWO_PI_F;
    const float B = 4.0f / PI_F;
    const float C = -4.0f / (PI_F * PI_F);
    float y = B * x + C * x * (x < 0.0f ? -x : x);
    return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
}

static inline float fast_cosf(float x)
{
    return fast_sinf(x + HALF_PI_F);
}

static inline int clamp_u8(float v)
{
    int iv = (int)(v + 0.5f);
    if (iv < 0) return 0;
    if (iv > 255) return 255;
    return iv;
}

static const fm_cvbs_demod_t *s_prev_owner = (const fm_cvbs_demod_t *)0;
static int s_prev_valid_h = 0; /* v8.0 static-only zero-ghosting TNR state */

/* 3-field zero-copy-ring history (F_prev, F_prev2, F_prev3) for WEAVE & ADAPTIVE (YADIF-lite) */
static const fm_cvbs_demod_t *s_deint_owner = (const fm_cvbs_demod_t *)0;
static uint32_t s_deint_fb[3][CVBS_OUT_W * CVBS_OUT_H_MAX] __attribute__((aligned(16)));
static int      s_deint_h[3]       = { 0, 0, 0 };
static int      s_deint_parity[3]  = { 0, 0, 0 };
static int      s_deint_valid[3]   = { 0, 0, 0 };
static int      s_deint_head       = 0;
int fmcvbs_ntsc_vflip = 0;
static uint32_t s_deint_saved_fnum = 0u;

/* Concealment history (adapted from HaloG3N): last field shown, full height, as presented. */
static const fm_cvbs_demod_t *s_cc_owner = (const fm_cvbs_demod_t *)0;
static uint32_t s_cc_prev[CVBS_OUT_W * CVBS_OUT_H_MAX] __attribute__((aligned(16)));
static int      s_cc_h     = 0;
static int      s_cc_valid = 0;
static uint8_t  s_cc_age[CVBS_OUT_H_MAX]; /* fields in a row each row was concealed/rejected */

static void deint_reset_history(const fm_cvbs_demod_t *d)
{
    if (d == s_deint_owner) {
        s_deint_valid[0]   = 0;
        s_deint_valid[1]   = 0;
        s_deint_valid[2]   = 0;
        s_deint_saved_fnum = d->frames_completed;
    }
    if (d == s_cc_owner) s_cc_valid = 0;
}

static int s_last_pause_kind = CVBS_PAUSE_NONE;

int fm_cvbs_last_pause_kind(void)
{
    return s_last_pause_kind;
}

void fm_cvbs_notify_discontinuity(fm_cvbs_demod_t *d)
{
    if (!d) return;
    deint_reset_history(d);
    d->field_parity_valid = 0;
}

static void deint_snapshot_before_write(const fm_cvbs_demod_t *d)
{
    if (!d || d->deinterlace_mode < CVBS_DEINT_WEAVE) return;
    if (d->frames_completed == 0u || d->out_h <= 0 || d->out_h > CVBS_OUT_H_MAX) return;
    if (d == s_deint_owner && d->frames_completed == s_deint_saved_fnum) return;
    if (d != s_deint_owner) {
        s_deint_owner    = d;
        s_deint_valid[0] = 0;
        s_deint_valid[1] = 0;
        s_deint_valid[2] = 0;
    }
    s_deint_head = (s_deint_head + 1) % 3;
    const uint64_t *__restrict__ src64 = (const uint64_t *)d->fb;
    uint64_t       *__restrict__ dst64 = (uint64_t *)s_deint_fb[s_deint_head];
    int n64 = (d->out_h * CVBS_OUT_W) >> 1;
    for (int i = 0; i < n64; i++) dst64[i] = src64[i];
    s_deint_h[s_deint_head]      = d->out_h;
    s_deint_parity[s_deint_head] = d->field_parity & 1;
    s_deint_valid[s_deint_head]  = 1;
    s_deint_saved_fnum           = d->frames_completed;
}

/* Advance field parity cleanly when strip 0 is skipped/coasted under concealment,
 * so strips 1..3 of an interlaced field never inherit the previous field's parity. */
void fm_cvbs_notify_skipped_strip0(fm_cvbs_demod_t *d)
{
    if (!d) return;
    deint_snapshot_before_write(d);
    if (d->field_parity_valid && d->interlaced_score >= 2) {
        d->field_parity ^= 1;
    }
}

/* Field-end snapshot (strip path): the field exactly as shown becomes the deinterlace
 * history, even when strip 0 (which normally snapshots) was lost. saved_fnum makes the
 * next strip 0 skip its own snapshot of the same field. */
static void deint_snapshot_field_end(const fm_cvbs_demod_t *d)
{
    if (!d || d->deinterlace_mode < CVBS_DEINT_WEAVE) return;
    if (d->out_h <= 0 || d->out_h > CVBS_OUT_H_MAX) return;
    if (d != s_deint_owner) {
        s_deint_owner    = d;
        s_deint_valid[0] = 0;
        s_deint_valid[1] = 0;
        s_deint_valid[2] = 0;
    }
    s_deint_head = (s_deint_head + 1) % 3;
    const uint64_t *__restrict__ src64 = (const uint64_t *)d->fb;
    uint64_t       *__restrict__ dst64 = (uint64_t *)s_deint_fb[s_deint_head];
    int n64 = (d->out_h * CVBS_OUT_W) >> 1;
    for (int i = 0; i < n64; i++) dst64[i] = src64[i];
    s_deint_h[s_deint_head]      = d->out_h;
    s_deint_parity[s_deint_head] = d->field_parity & 1;
    s_deint_valid[s_deint_head]  = 1;
    s_deint_saved_fnum           = d->frames_completed;
}

void fm_cvbs_init(fm_cvbs_demod_t *d, uint32_t sample_rate_hz, int enable_color)
{
    uint8_t *p = (uint8_t *)d;
    for (uint32_t i = 0; i < sizeof(*d); i++) p[i] = 0;
    if (d == s_prev_owner) s_prev_valid_h = 0;
    deint_reset_history(d);

    if (sample_rate_hz == 0) sample_rate_hz = 15360000u;
    d->sample_rate_hz   = sample_rate_hz;
    d->enable_color     = enable_color;
    d->force_std        = CVBS_STD_AUTO;
    d->video_mode       = enable_color ? CVBS_VMODE_QUALITY : CVBS_VMODE_FAST_BW;
    d->deinterlace_mode = CVBS_DEINT_BOB;
    d->detected_std     = CVBS_STD_NTSC;
    d->out_h            = 240;

    /* Nominal NTSC line period = 63.5555 us */
    d->nom_line_samples = (float)sample_rate_hz / 15734.2657f;

    /* 1-pole baseband video LPF (~6.2 MHz when fs >= 15M to preserve 3.58/4.43 MHz chroma,
     * or 0.38 * fs for lower rates like 7.68 MSPS) */
    float fc = (float)sample_rate_hz * 0.42f;
    if (fc > 6400000.0f) fc = 6400000.0f;
    float rc = 1.0f / (TWO_PI_F * fc);
    float dt = 1.0f / (float)sample_rate_hz;
    d->lpf_alpha = dt / (rc + dt);

    /* Dedicated ~450 kHz LM1881-style sync-separator LPF (crushes FM noise clicks!) */
    float rc_s = 1.0f / (TWO_PI_F * 450000.0f);
    d->sync_lpf_alpha = dt / (rc_s + dt);

    d->sync_level  = -1.0f;
    d->white_level =  1.0f;
    d->level_init  =  0.0f;
    d->line_pos    =  0.0f;
    d->cur_line    =  0;
}

void fm_cvbs_set_standard(fm_cvbs_demod_t *d, cvbs_std_t std)
{
    if (!d) return;
    d->force_std = std;
    if (d == s_prev_owner) s_prev_valid_h = 0;
    deint_reset_history(d);
    d->field_parity       = 0;
    d->field_parity_valid = 0;
    d->interlaced_score   = 0;
    const float fs = (float)(d->sample_rate_hz ? d->sample_rate_hz : 15360000u);
    if (std == CVBS_STD_PAL) {
        d->detected_std     = CVBS_STD_PAL;
        d->nom_line_samples = fs / 15625.0f;
        d->out_h            = 288;
        d->chroma_pll_init  = 0;
        d->chroma_active    = 0;
        d->pal_prev_valid   = 0;
    } else if (std == CVBS_STD_NTSC) {
        d->detected_std     = CVBS_STD_NTSC;
        d->nom_line_samples = fs / 15734.2657f;
        d->out_h            = 240;
        d->chroma_pll_init  = 0;
        d->chroma_active    = 0;
        d->pal_prev_valid   = 0;
    } else {
        d->std_burst_votes = 0;
        d->burst_ntsc_acc  = 0.0f;
        d->burst_pal_acc   = 0.0f;
        d->meas_line_votes = 0;
        d->meas_line_samples = 0.0f;
    }
}

void fm_cvbs_set_video_mode(fm_cvbs_demod_t *d, cvbs_vmode_t mode)
{
    if (!d) return;
    d->video_mode = mode;
    d->enable_color = (mode != CVBS_VMODE_FAST_BW) ? 1 : 0;
    d->pal_prev_valid = 0;
    if (d == s_prev_owner) s_prev_valid_h = 0;
    deint_reset_history(d);
}

void fm_cvbs_set_deinterlace(fm_cvbs_demod_t *d, cvbs_deint_t mode)
{
    if (!d) return;
    if ((int)mode < (int)CVBS_DEINT_BOB) mode = CVBS_DEINT_BOB;
    if ((int)mode > (int)CVBS_DEINT_ADAPTIVE) mode = CVBS_DEINT_ADAPTIVE;
    if (d->deinterlace_mode != mode) {
        if (mode < CVBS_DEINT_WEAVE || d->deinterlace_mode < CVBS_DEINT_WEAVE) {
            deint_reset_history(d);
        }
        d->deinterlace_mode = mode;
    }
}

void fm_cvbs_set_parfor(fm_cvbs_demod_t *d, fm_cvbs_parfor_fn parfor)
{
    if (!d) return;
    d->parfor = parfor;
}

static inline float median3f(float a, float b, float c)
{
    if (a > b) { float t = a; a = b; b = t; }
    if (b > c) { float t = b; b = c; c = t; }
    if (a > b) { b = a; }
    return b;
}

/* Outlier-gated 3-tap median FM click despiker:
 * 0.0% modification on clean FM video; suppresses 1-sample +/-pi clipping/threshold clicks. */
static inline float despike_bb_sample(fm_cvbs_demod_t *d, float bb)
{
    if (!d->bb_win_init) {
        d->bb_s0 = bb;
        d->bb_s1 = bb;
        d->bb_win_init = 1;
        return bb;
    }
    float s0 = d->bb_s0;
    float s1 = d->bb_s1;
    float s2 = bb;
    d->bb_s0 = s1;
    d->bb_s1 = s2;

    float m = median3f(s0, s1, s2);
    float diff = s1 - m;
    if (diff < 0.0f) diff = -diff;
    if (diff > 1.45f) {
        d->click_rate = 0.998f * d->click_rate + 0.002f;
        return m;
    }
    d->click_rate *= 0.998f;
    return s1;
}

/* Render one completed scanline from d->line_buf[0 .. d->line_len-1] into d->fb */
static void decode_scanline(fm_cvbs_demod_t *d)
{
    const float fs = (float)d->sample_rate_hz;
    /* Honor explicit force_std even if caller wrote d->force_std directly */
    if (d->force_std == CVBS_STD_PAL && d->detected_std != CVBS_STD_PAL) {
        d->detected_std     = CVBS_STD_PAL;
        d->nom_line_samples = fs / 15625.0f;
        d->out_h            = 288;
        d->chroma_pll_init  = 0;
        d->chroma_active    = 0;
        d->pal_prev_valid   = 0;
    } else if (d->force_std == CVBS_STD_NTSC && d->detected_std != CVBS_STD_NTSC) {
        d->detected_std     = CVBS_STD_NTSC;
        d->nom_line_samples = fs / 15734.2657f;
        d->out_h            = 240;
        d->chroma_pll_init  = 0;
        d->chroma_active    = 0;
        d->pal_prev_valid   = 0;
    }

    const int is_pal = (d->detected_std == CVBS_STD_PAL);
    const int first_active = is_pal ? 23 : 20;
    const int active_h     = is_pal ? 288 : 240;
    d->out_h = active_h;

    int y = d->cur_line - first_active;
    if (d->line_len < 64) return;

    const float us_to_s = fs * 1e-6f;

    /* Standard video line geometry (measured from H-sync falling edge = 0 us):
     *   Sync tip:     0.0 ..  4.7 us
     *   Back porch:   4.7 ..  9.4 us  (color burst ~5.3 .. 7.8 us)
     *   Active video: 9.75 .. 62.15 us (NTSC) / 10.6 .. 62.6 us (PAL)
     */
    int bp_s0 = (int)(5.0f * us_to_s);
    int bp_s1 = (int)(8.8f * us_to_s);
    int st_s0 = (int)(0.8f * us_to_s);
    int st_s1 = (int)(3.9f * us_to_s);
    if (bp_s1 >= d->line_len) bp_s1 = d->line_len - 1;
    if (st_s1 >= d->line_len) st_s1 = d->line_len - 1;

    /* Per-line DC clamping using clean 450 kHz sync_buf[] for sync-tip and
     * outlier-clamped line_buf[] for back-porch (kills horizontal dark/bright streaking). */
    float glob_span_pre = d->white_level - d->sync_level;
    if (glob_span_pre < 0.05f) glob_span_pre = 0.05f;
    float clamp_lo = d->sync_level - 0.25f * glob_span_pre;
    float clamp_hi = d->white_level + 0.25f * glob_span_pre;

    float sync_avg = 0.0f;
    int sync_n = 0;
    for (int i = st_s0; i < st_s1; i++) {
        float sv = d->sync_buf[i];
        if (sv < clamp_lo) sv = clamp_lo;
        if (sv > clamp_hi) sv = clamp_hi;
        sync_avg += sv;
        sync_n++;
    }
    if (sync_n > 0) sync_avg /= (float)sync_n;
    else sync_avg = d->sync_level;

    float blank_avg = 0.0f;
    int blank_n = 0;
    for (int i = bp_s0; i < bp_s1; i++) {
        float bv = d->line_buf[i];
        if (bv < clamp_lo) bv = clamp_lo;
        if (bv > clamp_hi) bv = clamp_hi;
        blank_avg += bv;
        blank_n++;
    }
    if (blank_n > 0) blank_avg /= (float)blank_n;
    else blank_avg = sync_avg + 0.286f * (d->white_level - d->sync_level);

    /* Sync pulse height = 0.2857 of full composite swing (40 IRE / 140 IRE).
     * Blend per-line sync height with smoothed sync height & global envelope for noise immunity. */
    float line_sync_h = blank_avg - sync_avg;
    float glob_span   = glob_span_pre;
    float video_span = (d->smoothed_sync_h > 0.02f)
                           ? (d->smoothed_sync_h * 2.5f)
                           : (glob_span * 0.7143f);

    int sync_height_valid = (line_sync_h > glob_span * 0.12f && line_sync_h < glob_span * 0.50f);
    if (sync_height_valid) {
        if (d->smoothed_sync_h <= 0.0f) {
            d->smoothed_sync_h = line_sync_h;
            d->smoothed_blank  = blank_avg;
        } else {
            d->smoothed_sync_h = 0.85f * d->smoothed_sync_h + 0.15f * line_sync_h;
            d->smoothed_blank  = 0.72f * d->smoothed_blank  + 0.28f * blank_avg;
            /* Gently dampen line-to-line black-level jitter on noisy/clipped captures */
            blank_avg = 0.65f * blank_avg + 0.35f * d->smoothed_blank;
        }
        /* 40 IRE sync -> 100 IRE white = 2.5 * sync_h */
        video_span = 0.45f * (line_sync_h * 2.5f) + 0.55f * (d->smoothed_sync_h * 2.5f);
        /* Anchor sync_thr_locked at exact 50% sync-to-blanking midpoint (20 IRE, scene-invariant) */
        if (d->hsync_locked) {
            float mid = 0.5f * (sync_avg + blank_avg);
            d->sync_thr_locked = (d->sync_thr_locked == 0.0f)
                                     ? mid
                                     : (0.78f * d->sync_thr_locked + 0.22f * mid);
        }
    } else if (d->smoothed_sync_h > 0.02f) {
        /* Marginal/free-run line: fall back toward smoothed back-porch clamp */
        blank_avg = 0.25f * blank_avg + 0.75f * d->smoothed_blank;
    }
    if (video_span < 0.04f) video_span = 0.04f;
    float inv_video_span = 1.0f / video_span;

    /* Continuous-clock quadrature color burst PLL (runs on every line including VBI
     * so phase is already rock-solid by line 20 and holds across the full field!).
     * Automatically distinguishes PAL (4.43 MHz) vs NTSC (3.58 MHz) in the first few lines. */
    int use_chroma = 0;
    float chroma_sat = 0.0f;
    float ref_c = 1.0f, ref_s = 0.0f;

    if (d->force_std == CVBS_STD_AUTO && d->std_burst_votes < 8 && sync_height_valid &&
        d->enable_color && fs >= 10000000.0f && bp_s1 > bp_s0 + 12) {
        int cb0 = (int)(5.3f * us_to_s);
        int cb1 = (int)(7.8f * us_to_s);
        if (cb1 > d->line_len - 1) cb1 = d->line_len - 1;
        if (cb1 - cb0 > 8) {
            const double w_n = TWO_PI_D * 3579545.454545 / (double)d->sample_rate_hz;
            const double w_p = TWO_PI_D * 4433618.75     / (double)d->sample_rate_hz;
            float dnc = (float)fs_cos_d(w_n), dns = (float)fs_sin_d(w_n);
            float dpc = (float)fs_cos_d(w_p), dps = (float)fs_sin_d(w_p);
            float cn_re = (float)fs_cos_d(w_n * (double)cb0), cn_im = (float)fs_sin_d(w_n * (double)cb0);
            float cp_re = (float)fs_cos_d(w_p * (double)cb0), cp_im = (float)fs_sin_d(w_p * (double)cb0);
            float nc = 0.0f, ns_ = 0.0f, pc = 0.0f, ps = 0.0f;
            int cn = 0;
            for (int i = cb0; i < cb1; i++) {
                float v = (d->line_buf[i] - blank_avg) * inv_video_span;
                nc  += v * cn_re; ns_ += v * cn_im;
                pc  += v * cp_re; ps  += v * cp_im;
                float tnr = cn_re * dnc - cn_im * dns;
                cn_im = cn_re * dns + cn_im * dnc; cn_re = tnr;
                float tpr = cp_re * dpc - cp_im * dps;
                cp_im = cp_re * dps + cp_im * dpc; cp_re = tpr;
                cn++;
            }
            float an = 2.0f * fast_sqrtf(nc * nc + ns_ * ns_) / (float)cn;
            float ap = 2.0f * fast_sqrtf(pc * pc + ps  * ps)  / (float)cn;
            d->burst_ntsc_acc += an;
            d->burst_pal_acc  += ap;
            d->std_burst_votes++;
            if (d->std_burst_votes >= 5) {
                float mean_p = d->burst_pal_acc  / (float)d->std_burst_votes;
                float mean_n = d->burst_ntsc_acc / (float)d->std_burst_votes;
                if (mean_p > mean_n * 1.28f && mean_p > 0.026f) {
                    if (d->detected_std != CVBS_STD_PAL) {
                        d->detected_std     = CVBS_STD_PAL;
                        d->nom_line_samples = fs / 15625.0f;
                        d->out_h            = 288;
                        d->chroma_pll_init  = 0;
                        d->chroma_active    = 0;
                        d->pal_prev_valid   = 0;
                    }
                    d->std_burst_votes = 8;
                } else if (mean_n > mean_p * 1.28f && mean_n > 0.026f) {
                    if (d->detected_std != CVBS_STD_NTSC) {
                        d->detected_std     = CVBS_STD_NTSC;
                        d->nom_line_samples = fs / 15734.2657f;
                        d->out_h            = 240;
                        d->chroma_pll_init  = 0;
                        d->chroma_active    = 0;
                        d->pal_prev_valid   = 0;
                    }
                    d->std_burst_votes = 8;
                } else if (d->std_burst_votes >= 8) {
                    /* Ambiguous/noisy burst: reset window so H-period or cleaner lines can decide */
                    d->std_burst_votes = 0;
                    d->burst_ntsc_acc  = 0.0f;
                    d->burst_pal_acc   = 0.0f;
                }
            }
        }
    }

    /* H-line period discriminator (15625 Hz PAL vs 15734.26 Hz NTSC = 6.83 samples/line @ 15.36 MSPS):
     * immune to RF clipping and works even on monochrome or noisy-burst signals! */
    if (d->force_std == CVBS_STD_AUTO && d->meas_line_votes >= 14) {
        const float pal_n  = fs / 15625.0f;
        const float ntsc_n = fs / 15734.2657f;
        const float mid_n  = 0.5f * (pal_n + ntsc_n);
        const float margin = 0.22f * (pal_n - ntsc_n);
        if (d->meas_line_samples > mid_n + margin && d->detected_std != CVBS_STD_PAL) {
            d->detected_std     = CVBS_STD_PAL;
            d->nom_line_samples = pal_n;
            d->out_h            = 288;
            d->chroma_pll_init  = 0;
            d->chroma_active    = 0;
            d->pal_prev_valid   = 0;
            d->std_burst_votes  = 8;
        } else if (d->meas_line_samples < mid_n - margin && d->detected_std != CVBS_STD_NTSC) {
            d->detected_std     = CVBS_STD_NTSC;
            d->nom_line_samples = ntsc_n;
            d->out_h            = 240;
            d->chroma_pll_init  = 0;
            d->chroma_active    = 0;
            d->pal_prev_valid   = 0;
            d->std_burst_votes  = 8;
        }
    }

    const int is_pal_now = (d->detected_std == CVBS_STD_PAL);
    const int active_h_now = is_pal_now ? 288 : 240;
    const int first_act_now = is_pal_now ? 23 : 20;
    d->out_h = active_h_now;
    y = d->cur_line - first_act_now;

    const double fsc_d = is_pal_now ? 4433618.75 : 3579545.454545;
    const double w_sc_d = TWO_PI_D * fsc_d / (double)d->sample_rate_hz;
    const float  w_sc   = (float)w_sc_d;
    const double ph_base_d = wrap_2pi_d(w_sc_d * (double)d->line_start_idx);
    int pal_v_sign = (d->pal_v_sign == -1) ? -1 : 1;

    if (d->enable_color && fs >= 10000000.0f && bp_s1 > bp_s0 + 12) {
        int cb0 = (int)(5.3f * us_to_s);
        int cb1 = (int)(7.8f * us_to_s);
        if (cb1 > d->line_len - 1) cb1 = d->line_len - 1;
        float acc_c = 0.0f, acc_s = 0.0f;
        int cn = 0;
        double ph0 = wrap_2pi_d(ph_base_d + w_sc_d * (double)cb0);
        float c_osc = (float)fs_cos_d(ph0), s_osc = (float)fs_sin_d(ph0);
        float c_stp = (float)fs_cos_d(w_sc_d), s_stp = (float)fs_sin_d(w_sc_d);
        for (int i = cb0; i < cb1; i++) {
            float v = (d->line_buf[i] - blank_avg) * inv_video_span;
            acc_c += v * c_osc;
            acc_s += v * s_osc;
            float nc_ = c_osc * c_stp - s_osc * s_stp;
            s_osc = c_osc * s_stp + s_osc * c_stp;
            c_osc = nc_;
            cn++;
        }
        if (cn > 8) {
            /* 2 * mean(v * exp(-j * ph)) = (c_re, c_im) */
            float c_re = (2.0f * acc_c) / (float)cn;
            float c_im = (-2.0f * acc_s) / (float)cn;
            float amp  = fast_sqrtf(c_re * c_re + c_im * c_im);
            d->last_burst_amp = amp * amp;

            if (amp > 0.022f && amp < 0.65f) {
                if (!d->chroma_pll_init) {
                    d->chroma_pll_c    = c_re;
                    d->chroma_pll_s    = c_im;
                    d->chroma_inst_amp = amp;
                    d->chroma_fsc_dphi = 0.0f;
                    d->pal_prev_bc     = c_re;
                    d->pal_prev_bs     = c_im;
                    d->pal_v_sign      = 1;
                    d->chroma_pll_init = 1;
                } else if (is_pal_now && d->chroma_pll_init == 1) {
                    /* Instant 2-line PAL acquire: consecutive PAL bursts swing by +-90 deg + dphi. */
                    float dth = fast_atan2f(c_im * d->pal_prev_bc - c_re * d->pal_prev_bs,
                                            c_re * d->pal_prev_bc + c_im * d->pal_prev_bs);
                    pal_v_sign = (dth >= 0.0f) ? 1 : -1;
                    d->pal_v_sign = pal_v_sign;
                    float est_dphi = dth - (pal_v_sign > 0 ? HALF_PI_F : -HALF_PI_F);
                    if (est_dphi >  0.25f) est_dphi =  0.25f;
                    if (est_dphi < -0.25f) est_dphi = -0.25f;
                    d->chroma_fsc_dphi = est_dphi;
                    const float inv_s2 = 0.70710678f;
                    float u_re = (pal_v_sign > 0) ? (inv_s2 * (c_re + c_im)) : (inv_s2 * (c_re - c_im));
                    float u_im = (pal_v_sign > 0) ? (inv_s2 * (c_im - c_re)) : (inv_s2 * (c_im + c_re));
                    d->chroma_pll_c    = u_re;
                    d->chroma_pll_s    = u_im;
                    d->chroma_inst_amp = 0.5f * (d->chroma_inst_amp + amp);
                    d->pal_prev_bc     = c_re;
                    d->pal_prev_bs     = c_im;
                    d->chroma_pll_init = 2;
                } else {
                    d->chroma_inst_amp = 0.80f * d->chroma_inst_amp + 0.20f * amp;
                    /* Advance PLL phasor by tracked crystal drift (rad/line) */
                    float cd = fast_cosf(d->chroma_fsc_dphi);
                    float sd = fast_sinf(d->chroma_fsc_dphi);
                    float rot_c = d->chroma_pll_c * cd - d->chroma_pll_s * sd;
                    float rot_s = d->chroma_pll_c * sd + d->chroma_pll_s * cd;

                    float u_re = c_re;
                    float u_im = c_im;
                    if (is_pal_now) {
                        /* PAL swinging burst alternates +-45 deg around -U (180 deg).
                         * Detect V-switch sign from cross product with PLL -U axis and
                         * un-swing by -+45 deg so PLL coherently integrates -U. */
                        float cross = rot_c * c_im - rot_s * c_re;
                        pal_v_sign = (cross >= 0.0f) ? 1 : -1;
                        d->pal_v_sign = pal_v_sign;
                        const float inv_s2 = 0.70710678f;
                        if (pal_v_sign > 0) {
                            /* rotate by -45 deg */
                            u_re = inv_s2 * (c_re + c_im);
                            u_im = inv_s2 * (c_im - c_re);
                        } else {
                            /* rotate by +45 deg */
                            u_re = inv_s2 * (c_re - c_im);
                            u_im = inv_s2 * (c_im + c_re);
                        }
                        d->pal_prev_bc = c_re;
                        d->pal_prev_bs = c_im;
                    }

                    float err = fast_atan2f(u_im * rot_c - u_re * rot_s,
                                            u_re * rot_c + u_im * rot_s);
                    float abs_err = err < 0.0f ? -err : err;

                    if (abs_err > 1.6f && amp > 0.055f) {
                        /* Sudden phase jump (e.g. DMA overrun skip): fast re-acquire */
                        d->chroma_pll_c = 0.45f * rot_c + 0.55f * u_re;
                        d->chroma_pll_s = 0.45f * rot_s + 0.55f * u_im;
                    } else {
                        if (abs_err < 1.0f) {
                            d->chroma_fsc_dphi += 0.08f * err;
                            if (d->chroma_fsc_dphi >  0.25f) d->chroma_fsc_dphi =  0.25f;
                            if (d->chroma_fsc_dphi < -0.25f) d->chroma_fsc_dphi = -0.25f;
                        }
                        /* Coherent IIR integration across ~5 lines (+7 dB burst SNR) */
                        d->chroma_pll_c = 0.78f * rot_c + 0.22f * u_re;
                        d->chroma_pll_s = 0.78f * rot_s + 0.22f * u_im;
                    }
                }
            } else if (d->chroma_pll_init) {
                /* Coast smoothly across noisy or VBI lines without dropping hue */
                float cd = fast_cosf(d->chroma_fsc_dphi);
                float sd = fast_sinf(d->chroma_fsc_dphi);
                float rot_c = d->chroma_pll_c * cd - d->chroma_pll_s * sd;
                float rot_s = d->chroma_pll_c * sd + d->chroma_pll_s * cd;
                d->chroma_pll_c = 0.93f * rot_c;
                d->chroma_pll_s = 0.93f * rot_s;
                if (is_pal_now) {
                    pal_v_sign = -pal_v_sign;
                    d->pal_v_sign = pal_v_sign;
                }
            }

            if (d->chroma_pll_init) {
                float pll_amp = fast_sqrtf(d->chroma_pll_c * d->chroma_pll_c +
                                      d->chroma_pll_s * d->chroma_pll_s);
                /* Phase coherence |E[c]| / E[|c|]: real burst >0.55, white noise ~0.25-0.38.
                 * Never kill color when real coherent burst is present (b_coh >= 0.55);
                 * only tighten gate when click_rate is very high (>8%) AND coherence is weak. */
                float b_coh = pll_amp / (d->chroma_inst_amp + 1e-5f);
                float coh_on  = (d->click_rate > 0.08f) ? 0.62f : 0.46f;
                float coh_off = (d->click_rate > 0.08f) ? 0.48f : 0.34f;
                float amp_on  = (d->click_rate > 0.08f) ? 0.036f : 0.022f;
                /* Hysteretic color killer gated by BOTH amplitude AND inter-line phase coherence */
                if (!d->chroma_active && pll_amp > amp_on && b_coh > coh_on) d->chroma_active = 1;
                else if (d->chroma_active && (pll_amp < 0.015f || b_coh < coh_off)) d->chroma_active = 0;

                /* Mute chroma on unlocked / noisy lines to prevent false rainbow confetti */
                if (d->chroma_active && pll_amp > 1e-5f && sync_height_valid && d->missed_hsync <= 2) {
                    float inv_p = 1.0f / pll_amp;
                    /* Burst is at 180 deg (-U axis), so ref = -pll / |pll| */
                    ref_c = -d->chroma_pll_c * inv_p;
                    ref_s = -d->chroma_pll_s * inv_p;
                    chroma_sat = (pll_amp - 0.015f) / 0.024f;
                    if (chroma_sat > 1.0f) chroma_sat = 1.0f;
                    if (chroma_sat < 0.0f) chroma_sat = 0.0f;
                    /* Only attenuate chroma if coherence is weak under severe clipping */
                    if (d->click_rate > 0.08f && b_coh < 0.65f) {
                        float att = 1.0f - (d->click_rate - 0.08f) * 4.0f;
                        if (att < 0.25f) att = 0.25f;
                        chroma_sat *= att;
                    }
                    if (chroma_sat > 0.05f) {
                        use_chroma = 1;
                        d->color_locked = 1;
                    } else {
                        d->color_locked = 0;
                    }
                } else {
                    d->color_locked = 0;
                }
            }
        }
    }

    if (y < 0 || y >= active_h_now) return;
    if (use_chroma) d->color_lines_count++;

    /* Subtle sub-sample falling-edge refinement on clean lines (reduces H-jitter < 0.25 px) */
    float fine_off = 0.0f;
    if (sync_height_valid && d->missed_hsync == 0) {
        float mid = 0.5f * (sync_avg + blank_avg);
        int srch = (int)(1.8f * us_to_s);
        if (srch > d->line_len - 2) srch = d->line_len - 2;
        for (int i = 0; i < srch; i++) {
            float a = d->sync_buf[i];
            float b = d->sync_buf[i + 1];
            if (a >= mid && b < mid) {
                float frac = (a - mid) / (a - b + 1e-6f);
                /* Nominal sync_buf delay is ~0.35 us */
                float off = ((float)i + frac) - 0.35f * us_to_s;
                float lim = 0.65f * us_to_s;
                if (off >  lim) off =  lim;
                if (off < -lim) off = -lim;
                fine_off = off;
                break;
            }
        }
    }

    const float act_start = (is_pal_now ? 10.6f : 9.75f) * us_to_s + fine_off;
    const float act_dur   = (is_pal_now ? 52.0f : 52.4f) * us_to_s;
    const float step      = act_dur / (float)CVBS_OUT_W;

    /* Exact fractional half-subcarrier-cycle offset for clean zero-dot-crawl comb notch */
    const float sc_half_f = 0.5f * fs / (float)fsc_d;
    const int   sc_margin = (int)sc_half_f + 2;

    uint32_t *row = &d->fb[y * CVBS_OUT_W];

    const float *const lb = d->line_buf;
    const int max_idx = d->line_len - 2;
    const float min_fpos = (float)sc_margin;
    const float max_fpos = (float)(d->line_len - sc_margin - 2);

    if (use_chroma) {
        float y_arr[CVBS_OUT_W];
        float u_pad[CVBS_OUT_W + 6];
        float v_pad[CVBS_OUT_W + 6];
        float *const u_raw = u_pad + 3;
        float *const v_raw = v_pad + 3;
        /* Automatic Color Control (ACC): normalize chroma gain by measured burst amplitude
         * (nominal 0.15 of 100-IRE span) to compensate for RF/video filter rolloff at 4.43 MHz. */
        float pll_amp_now = fast_sqrtf(d->chroma_pll_c * d->chroma_pll_c +
                                  d->chroma_pll_s * d->chroma_pll_s);
        float acc_mul = (pll_amp_now > 0.025f) ? (0.15f / pll_amp_now) : 1.0f;
        if (acc_mul < 0.85f) acc_mul = 0.85f;
        if (acc_mul > 2.40f) acc_mul = 2.40f;
        const float c_gain = 2.35f * chroma_sat * (is_pal_now ? acc_mul : 1.0f);
        const float w_sc_eff = w_sc + d->chroma_fsc_dphi / d->nom_line_samples;
        const float cb_mid   = 6.55f * us_to_s;
        /* Pre-rotate oscillator by conj(ref) and fold c_gain * 0.5f * inv_video_span once per line! */
        const double dph_px = (double)w_sc_eff * (double)step;
        const float osc_dc = (float)fs_cos_d(dph_px);
        const float osc_ds = (float)fs_sin_d(dph_px);
        double ph_init = wrap_2pi_d(ph_base_d + w_sc_d * (double)act_start +
                                    (double)(w_sc_eff - w_sc) * (double)(act_start - cb_mid));
        float c0 = (float)fs_cos_d(ph_init);
        float s0 = (float)fs_sin_d(ph_init);
        const float v_sign_f = is_pal_now ? (-(float)pal_v_sign) : 1.0f;
        const float c_scale  = 0.5f * c_gain * inv_video_span;
        float lo_re =  (c0 * ref_c - s0 * ref_s) * c_scale;
        float lo_im = -(s0 * ref_c + c0 * ref_s) * c_scale;

        float fpos = act_start;
        for (int x = 0; x < CVBS_OUT_W; x++, fpos += step) {
            float fp0 = fpos;
            if (fp0 < min_fpos) fp0 = min_fpos;
            else if (fp0 > max_fpos) fp0 = max_fpos;

            int idx = (int)fp0;
            float frac = fp0 - (float)idx;
            float raw = lb[idx] + frac * (lb[idx + 1] - lb[idx]);

            float fp = fp0 - sc_half_f;
            int   ip = (int)fp;
            if (ip < 0) ip = 0; else if (ip > max_idx) ip = max_idx;
            float rp = lb[ip] + (fp - (float)ip) * (lb[ip + 1] - lb[ip]);

            float fn = fp0 + sc_half_f;
            int   in_ = (int)fn;
            if (in_ < 0) in_ = 0; else if (in_ > max_idx) in_ = max_idx;
            float rn = lb[in_] + (fn - (float)in_) * (lb[in_ + 1] - lb[in_]);

            float avg_pn = 0.5f * (rp + rn);
            y_arr[x] = (0.5f * (raw + avg_pn) - blank_avg) * inv_video_span;
            float c_diff = raw - avg_pn;
            u_raw[x] = c_diff * lo_re;
            v_raw[x] = c_diff * (lo_im * v_sign_f);

            float next_re = lo_re * osc_dc + lo_im * osc_ds;
            lo_im         = lo_im * osc_dc - lo_re * osc_ds;
            lo_re         = next_re;
        }

        /* O(1) zero-phase symmetric 7-tap running boxcar chroma LPF (7x faster, 0 divisions!) */
        u_pad[0] = u_pad[1] = u_pad[2] = u_raw[0];
        v_pad[0] = v_pad[1] = v_pad[2] = v_raw[0];
        u_raw[CVBS_OUT_W] = u_raw[CVBS_OUT_W + 1] = u_raw[CVBS_OUT_W + 2] = u_raw[CVBS_OUT_W - 1];
        v_raw[CVBS_OUT_W] = v_raw[CVBS_OUT_W + 1] = v_raw[CVBS_OUT_W + 2] = v_raw[CVBS_OUT_W - 1];
        float usum = u_pad[0] + u_pad[1] + u_pad[2] + u_pad[3] + u_pad[4] + u_pad[5] + u_pad[6];
        float vsum = v_pad[0] + v_pad[1] + v_pad[2] + v_pad[3] + v_pad[4] + v_pad[5] + v_pad[6];
        const float inv7 = 1.0f / 7.0f;
        const int use_pal_comb = (is_pal_now && d->pal_prev_valid) ? 1 : 0;
        float *const pu = d->pal_prev_u;
        float *const pv = d->pal_prev_v;

        for (int x = 0; x < CVBS_OUT_W; x++) {
            float uf = usum * inv7;
            float vf = vsum * inv7;
            if (x + 7 < CVBS_OUT_W + 6) {
                usum += u_pad[x + 7] - u_pad[x];
                vsum += v_pad[x + 7] - v_pad[x];
            }
            if (is_pal_now) {
                float u_out = use_pal_comb ? (0.5f * (uf + pu[x])) : uf;
                float v_out = use_pal_comb ? (0.5f * (vf + pv[x])) : vf;
                pu[x] = uf;
                pv[x] = vf;
                uf = u_out;
                vf = v_out;
            }
            float yv = y_arr[x] * 255.0f;
            float r = yv + 290.70f * vf;
            float g = yv - 100.725f * uf - 148.155f * vf;
            float b = yv + 518.16f * uf;
            row[x] = 0xff000000u |
                     ((uint32_t)clamp_u8(r) << 16) |
                     ((uint32_t)clamp_u8(g) << 8)  |
                     (uint32_t)clamp_u8(b);
        }
        if (is_pal_now) d->pal_prev_valid = 1;
    } else {
        if (is_pal_now) d->pal_prev_valid = 0;
        const float y_scale = 255.0f * inv_video_span;
        float fpos = act_start;
        for (int x = 0; x < CVBS_OUT_W; x++, fpos += step) {
            float fp0 = fpos;
            if (fp0 < min_fpos) fp0 = min_fpos;
            else if (fp0 > max_fpos) fp0 = max_fpos;

            int idx = (int)fp0;
            float frac = fp0 - (float)idx;
            float raw = lb[idx] + frac * (lb[idx + 1] - lb[idx]);

            float fp = fp0 - sc_half_f;
            int   ip = (int)fp;
            if (ip < 0) ip = 0; else if (ip > max_idx) ip = max_idx;
            float rp = lb[ip] + (fp - (float)ip) * (lb[ip + 1] - lb[ip]);

            float fn = fp0 + sc_half_f;
            int   in_ = (int)fn;
            if (in_ < 0) in_ = 0; else if (in_ > max_idx) in_ = max_idx;
            float rn = lb[in_] + (fn - (float)in_) * (lb[in_ + 1] - lb[in_]);

            float y_val = (0.5f * raw + 0.25f * (rp + rn) - blank_avg) * y_scale;
            uint32_t g8 = (uint32_t)clamp_u8(y_val);
            row[x] = 0xff000000u | (g8 << 16) | (g8 << 8) | g8;
        }
    }
}

/* Matched-filter H-sync recovery inside a narrow flywheel window around nom_line_samples.
 * Uses preceding front-porch vs sync-tip contrast (100% DC-drift immune, fits inside 1.08*nom).
 * Returns best falling-edge sample index in d->sync_buf[], or -1 if no clear pulse found. */
static int find_mf_hsync_in_window(const fm_cvbs_demod_t *d, float *out_st, float *out_fp)
{
    const float fs = (float)d->sample_rate_hz;
    const float us = fs * 1e-6f;
    const int n_fp = (int)(2.5f * us);
    const int n_st = (int)(4.0f * us);
    if (n_fp < 4 || n_st < 4) return -1;

    int nom = (int)(d->nom_line_samples + 0.5f);
    int win = (int)(d->nom_line_samples * 0.025f);
    int lo  = nom - win;
    int hi  = nom + win;
    if (lo < n_fp + 4) lo = n_fp + 4;
    if (hi + n_st >= d->line_len) hi = d->line_len - n_st - 1;
    if (hi <= lo) return -1;

    float span = d->white_level - d->sync_level;
    float min_contrast = (d->smoothed_sync_h > 0.04f)
                             ? (0.55f * d->smoothed_sync_h)
                             : (0.16f * span);
    if (min_contrast < 0.09f) min_contrast = 0.09f;

    float best_c = -1e9f, best_st = 0.0f, best_fp = 0.0f;
    int   best_i = -1;
    const float inv_fp = 1.0f / (float)n_fp;
    const float inv_st = 1.0f / (float)n_st;
    int step = (fs > 20000000.0f) ? 2 : 1;

    for (int i = lo; i <= hi; i += step) {
        float fp_sum = 0.0f, st_sum = 0.0f;
        for (int k = 1; k <= n_fp; k++) fp_sum += d->sync_buf[i - k];
        for (int k = 0; k <  n_st; k++) st_sum += d->sync_buf[i + k];
        float fp_m = fp_sum * inv_fp;
        float st_m = st_sum * inv_st;
        float c = fp_m - st_m;
        if (c > best_c) {
            best_c  = c;
            best_st = st_m;
            best_fp = fp_m;
            best_i  = i;
        }
    }
    if (best_i >= 0 && best_c >= min_contrast) {
        if (out_st) *out_st = best_st;
        if (out_fp) *out_fp = best_fp;
        return best_i;
    }
    return -1;
}

/* Core per-sample baseband processor shared by i16, i8, env, and f32 inputs */
static inline int process_baseband_sample(fm_cvbs_demod_t *d, float bb)
{
    int field_done = 0;

    /* 1-pole video LPF + dedicated LM1881-style sync-separator LPF (~450 kHz) */
    d->lpf_y    += d->lpf_alpha      * (bb - d->lpf_y);
    d->sync_lpf += d->sync_lpf_alpha * (bb - d->sync_lpf);
    float v  = d->lpf_y;
    float vs = d->sync_lpf;

    /* Adaptive envelope tracking on the clean 450 kHz sync_lpf (outlier-clamped) */
    if (d->level_init < 128.0f) {
        if (d->level_init == 0.0f) {
            d->sync_level  = vs;
            d->white_level = vs + 0.2f;
        } else {
            if (vs < d->sync_level)  d->sync_level  = vs;
            if (vs > d->white_level) d->white_level = vs;
        }
        d->level_init += 1.0f;
    } else {
        float ds = vs - d->sync_level;
        if (ds < -0.35f) ds = -0.35f;
        if (vs < d->sync_level)  d->sync_level  += 0.03f * ds;
        else                     d->sync_level  += 0.00003f * ds;

        float dw = vs - d->white_level;
        if (dw > 0.35f) dw = 0.35f;
        if (vs > d->white_level) d->white_level += 0.015f * dw;
        else                     d->white_level += 0.00002f * dw;
    }

    float span = d->white_level - d->sync_level;
    if (span < 0.08f) span = 0.08f;

    /* Sync slice threshold sits halfway between sync-tip (0.0) and blanking (0.286) = 0.145;
     * when locked, prefer the scene-brightness-invariant 50% sync/blanking plateau midpoint */
    float sync_thr = (d->hsync_locked && d->sync_thr_locked != 0.0f)
                         ? d->sync_thr_locked
                         : (d->sync_level + 0.145f * span);

    /* Store video + sync-LPF sample into current scanline buffer */
    if (d->line_len == 0) {
        d->line_start_idx = d->sample_idx;
    }
    if (d->line_len < CVBS_LINE_BUF_N) {
        d->line_buf[d->line_len] = v;
        d->sync_buf[d->line_len] = vs;
        d->line_len++;
    }
    d->sample_idx++;

    const float fs = (float)d->sample_rate_hz;
    const int min_hsync_s = (int)(fs * 2.0e-6f);   /* >= 2.0 us -> valid H-sync */
    const int vsync_s     = (int)(fs * 13.0e-6f);  /* >= 13.0 us -> broad V-sync pulse */

    /* Leaky sync integrator tolerates FM noise clicks even at low SNR */
    if (vs < sync_thr) {
        d->sync_int += 1.0f;
        d->sync_run = (int)d->sync_int;
        if (!d->in_sync && d->sync_run >= min_hsync_s) {
            d->in_sync = 1;
            int min_phase_ok = d->hsync_locked ? (d->line_pos > d->nom_line_samples * 0.80f)
                                               : (d->line_pos > d->nom_line_samples * 0.55f);
            if (min_phase_ok) {
                int lead = d->sync_run + (int)(fs * 0.35e-6f);
                int trim = d->line_len - lead;
                /* Measure true spacing from previous H-sync falling edge */
                float spacing = d->line_pos - (float)lead;
                int periodic_ok = (spacing >= d->nom_line_samples * 0.92f &&
                                   spacing <= d->nom_line_samples * 1.08f);
                if (trim > 0) d->line_len = trim;
                if (d->hsync_locked) {
                    decode_scanline(d);
                }

                int keep = lead;
                if (keep > CVBS_LINE_BUF_N) keep = CVBS_LINE_BUF_N;
                if (trim > 0 && trim + keep <= CVBS_LINE_BUF_N) {
                    for (int k = 0; k < keep; k++) {
                        d->line_buf[k] = d->line_buf[trim + k];
                        d->sync_buf[k] = d->sync_buf[trim + k];
                    }
                    d->line_start_idx += (uint64_t)trim;
                } else {
                    for (int k = 0; k < keep; k++) {
                        d->line_buf[k] = d->sync_level;
                        d->sync_buf[k] = d->sync_level;
                    }
                    d->line_start_idx = d->sample_idx - (uint64_t)keep;
                }
                d->line_len = keep;
                d->line_pos = (float)keep;
                d->cur_line++;
                if (d->hsync_locked) {
                    d->hsync_count++;
                    d->missed_hsync = 0;
                    /* Track true H-line period (for rock-solid PAL vs NTSC H-rate detection) */
                    float pal_n  = fs / 15625.0f;
                    float ntsc_n = fs / 15734.2657f;
                    if (spacing >= ntsc_n * 0.985f && spacing <= pal_n * 1.015f) {
                        if (d->meas_line_votes == 0) {
                            d->meas_line_samples = spacing;
                        } else {
                            d->meas_line_samples = 0.90f * d->meas_line_samples + 0.10f * spacing;
                        }
                        if (d->meas_line_votes < 1000) d->meas_line_votes++;
                    }
                } else if (periodic_ok) {
                    d->hsync_consec++;
                    if (d->hsync_consec >= 2) {
                        d->hsync_locked = 1;
                        d->hsync_count += 2u;
                        d->missed_hsync = 0;
                    }
                } else {
                    /* First edge candidate: anchor line_pos and wait for 1H-spaced confirmation */
                    d->hsync_consec = 0;
                }
                if (d->vsync_cooldown > 0) d->vsync_cooldown--;
            }
        }
        /* Broad V-sync pulse detection (>= 13.0 us continuous sync) */
        if (d->sync_run >= vsync_s && d->vsync_cooldown == 0) {
            d->vsync_count++;
            d->lines_last_field = d->cur_line;
            if (d->force_std == CVBS_STD_AUTO && d->cur_line > 200 && d->cur_line < 350) {
                if (d->cur_line > 285) {
                    d->detected_std = CVBS_STD_PAL;
                    d->nom_line_samples = fs / 15625.0f;
                    d->out_h = 288;
                } else {
                    d->detected_std = CVBS_STD_NTSC;
                    d->nom_line_samples = fs / 15734.2657f;
                    d->out_h = 240;
                }
            }
            if (d->cur_line > 100) {
                d->frames_completed++;
                field_done = 1;
            }
            d->cur_line = 0;
            d->vsync_cooldown = 180;
        }
    } else {
        d->sync_int -= 2.0f;
        if (d->sync_int <= 0.0f) {
            d->sync_int = 0.0f;
            d->in_sync = 0;
            d->sync_run = 0;
        }
    }

    /* Flywheel free-run with matched-filter recovery & phase-preserving tail copy */
    d->line_pos += 1.0f;
    if (d->line_pos >= d->nom_line_samples * 1.08f) {
        int trim = (int)(d->nom_line_samples + 0.5f);
        int mf_hit = -1;
        float mf_st = 0.0f, mf_fp = 0.0f;
        if (d->hsync_locked) {
            mf_hit = find_mf_hsync_in_window(d, &mf_st, &mf_fp);
            if (mf_hit > 0) {
                trim = mf_hit;
            }
        }

        int orig_len = d->line_len;
        if (trim > 0 && trim < orig_len) {
            d->line_len = trim;
        }
        if (d->hsync_locked) {
            decode_scanline(d);
        }

        /* Preserve exact tail samples so next line stays horizontally aligned (zero tear!) */
        int keep = orig_len - trim;
        if (keep < 0) keep = 0;
        if (keep > CVBS_LINE_BUF_N) keep = CVBS_LINE_BUF_N;
        if (trim > 0 && keep > 0 && trim + keep <= CVBS_LINE_BUF_N) {
            for (int k = 0; k < keep; k++) {
                d->line_buf[k] = d->line_buf[trim + k];
                d->sync_buf[k] = d->sync_buf[trim + k];
            }
            d->line_start_idx += (uint64_t)trim;
            d->line_len = keep;
            d->line_pos = (float)keep;
        } else {
            d->line_len = 0;
            d->line_pos -= d->nom_line_samples;
            d->line_start_idx = d->sample_idx;
        }

        d->cur_line++;
        if (mf_hit > 0) {
            /* Re-anchor slicer threshold on DC-drift-immune matched-filter sync hit */
            float mid = 0.5f * (mf_st + mf_fp);
            d->sync_thr_locked = (d->sync_thr_locked == 0.0f)
                                     ? mid
                                     : (0.65f * d->sync_thr_locked + 0.35f * mid);
            d->sync_level = 0.70f * d->sync_level + 0.30f * mf_st;
            d->hsync_count++;
            d->hsync_mf_recovered++;
            d->missed_hsync = 0;
        } else {
            d->missed_hsync++;
            if (d->missed_hsync == 4 || d->missed_hsync == 10) {
                /* Fast carrier-jump recovery: re-seed envelope & contrast tracker */
                d->sync_level = vs;
                d->white_level = vs + 0.25f;
                d->sync_thr_locked = 0.0f;
                d->smoothed_sync_h = 0.0f;
            }
            if (d->missed_hsync >= 18) {
                d->hsync_locked = 0;
                d->hsync_consec = 0;
                d->sync_thr_locked = 0.0f;
            }
        }
        if (d->vsync_cooldown > 0) d->vsync_cooldown--;
        if (d->cur_line >= (d->detected_std == CVBS_STD_PAL ? 313 : 263)) {
            d->cur_line = 0;
            d->frames_completed++;
            field_done = 1;
        }
    }

    return field_done;
}

int fm_cvbs_process_i16(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count)
{
    int fields = 0;
    int32_t pi = d->prev_i;
    int32_t pq = d->prev_q;
    float avg_m2 = d->avg_mag2;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    float dc_i = d->dc_i;
    float dc_q = d->dc_q;
    for (uint32_t n = 0; n < count; n++) {
        int32_t ci = iq[2u * n];
        int32_t cq = iq[2u * n + 1u];
        dc_i += 0.00015f * ((float)ci - dc_i);
        dc_q += 0.00015f * ((float)cq - dc_q);
        float fpi = (float)pi - dc_i, fpq = (float)pq - dc_q;
        float fci = (float)ci - dc_i, fcq = (float)cq - dc_q;
        float cross = fpi * fcq - fpq * fci;
        float dot   = fpi * fci + fpq * fcq;
        float pm2   = fpi * fpi + fpq * fpq;
        float cm2   = fci * fci + fcq * fcq;
        pi = ci;
        pq = cq;

        if (avg_m2 <= 1.0f) avg_m2 = cm2 + 1.0f;
        else                avg_m2 += 0.002f * (cm2 - avg_m2);

        float df = sign * fast_atan2f(cross, dot);

        /* Envelope-gated FM click blanker: suppress deep-fade +/-pi threshold spikes */
        float mmin = cm2 < pm2 ? cm2 : pm2;
        float thr  = 0.015f * avg_m2;
        if (mmin < thr && thr > 1.0f) {
            float g = mmin / thr;
            df = d->lpf_y + g * (df - d->lpf_y);
        }

        fields += process_baseband_sample(d, despike_bb_sample(d, df));
    }
    d->dc_i     = dc_i;
    d->dc_q     = dc_q;
    d->prev_i   = pi;
    d->prev_q   = pq;
    d->avg_mag2 = avg_m2;
    return fields;
}

int fm_cvbs_process_bb_f32(fm_cvbs_demod_t *d, const float *bb, uint32_t count)
{
    int fields = 0;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    for (uint32_t n = 0; n < count; n++) {
        fields += process_baseband_sample(d, sign * bb[n]);
    }
    return fields;
}


void fm_cvbs_begin_disjoint_field(fm_cvbs_demod_t *d, int start_line)
{
    if (!d) return;
    d->line_len        = 0;
    d->line_pos        = 0.0f;
    d->hsync_locked    = 0;
    d->hsync_consec    = 0;
    d->missed_hsync    = 0;
    d->sync_int        = 0.0f;
    d->sync_run        = 0;
    d->in_sync         = 0;
    d->vsync_cooldown  = 0;
    d->chroma_pll_init = 0;
    d->pal_prev_valid  = 0;
    d->bb_win_init     = 0;
    d->cur_line        = start_line >= 0 ? start_line : 0;
}

int fm_cvbs_find_vsync_end_i8(const int8_t *bb, uint32_t count, int invert_fm)
{
    if (!bb || count < 4096u) return -1;
    const int sign = invert_fm ? -1 : 1;
    int32_t mn = 32767, mx = -32768;
    int32_t lp = ((int32_t)bb[0] * sign) << 4;
    for (uint32_t i = 0; i < count; i += 8u) {
        int32_t v = ((int32_t)bb[i] * sign) << 4;
        lp += (v - lp) >> 1;
        if (i >= 32u) {
            if (lp < mn) mn = lp;
            if (lp > mx) mx = lp;
        }
    }
    int32_t span = mx - mn;
    if (span < 192) return -1;
    int32_t thr = mn + ((span * 46) >> 8); /* ~18% above min */

    lp = ((int32_t)bb[0] * sign) << 4;
    int run = 0;
    int last_broad_end = -1;
    int broad_count = 0;
    for (uint32_t i = 0; i < count; i += 8u) {
        int32_t v = ((int32_t)bb[i] * sign) << 4;
        lp += (v - lp) >> 1;
        if (lp < thr) {
            run++;
        } else {
            if (run >= 22) { /* >= 11.5 us broad V-sync pulse @ 15.36 MSPS / 8 */
                last_broad_end = (int)i;
                broad_count++;
            }
            run = 0;
        }
    }
    return (broad_count >= 2) ? last_broad_end : -1;
}

int fm_cvbs_find_vsync_end_iq8(const int8_t *iq, uint32_t count, int invert_fm)
{
    if (!iq || count < 4096u) return -1;
    const float sign = invert_fm ? -1.0f : 1.0f;
    float mn = 1e9f, mx = -1e9f, lp = 0.0f;
    for (uint32_t i = 1u; i < count; i += 8u) {
        float pi = (float)iq[2u * (i - 1u)], pq = (float)iq[2u * (i - 1u) + 1u];
        float ci = (float)iq[2u * i],        cq = (float)iq[2u * i + 1u];
        float v = sign * fast_atan2f(pi * cq - pq * ci, pi * ci + pq * cq);
        lp += 0.5f * (v - lp);
        if (i >= 128u) {
            if (lp < mn) mn = lp;
            if (lp > mx) mx = lp;
        }
    }
    float span = mx - mn;
    if (span < 0.15f) return -1;
    float thr = mn + 0.18f * span;
    lp = 0.0f;
    int run = 0, last_broad_end = -1, broad_count = 0;
    for (uint32_t i = 1u; i < count; i += 8u) {
        float pi = (float)iq[2u * (i - 1u)], pq = (float)iq[2u * (i - 1u) + 1u];
        float ci = (float)iq[2u * i],        cq = (float)iq[2u * i + 1u];
        float v = sign * fast_atan2f(pi * cq - pq * ci, pi * ci + pq * cq);
        lp += 0.5f * (v - lp);
        if (lp < thr) {
            run++;
        } else {
            if (run >= 24) {
                last_broad_end = (int)i;
                broad_count++;
            }
            run = 0;
        }
    }
    return (broad_count >= 2) ? last_broad_end : -1;
}

int fm_cvbs_find_vsync_end_iq16(const int16_t *iq, uint32_t count, int invert_fm)
{
    if (!iq || count < 4096u) return -1;
    const float sign = invert_fm ? -1.0f : 1.0f;
    float mn = 1e9f, mx = -1e9f, lp = 0.0f;
    for (uint32_t i = 1u; i < count; i += 8u) {
        float pi = (float)iq[2u * (i - 1u)], pq = (float)iq[2u * (i - 1u) + 1u];
        float ci = (float)iq[2u * i],        cq = (float)iq[2u * i + 1u];
        float v = sign * fast_atan2f(pi * cq - pq * ci, pi * ci + pq * cq);
        lp += 0.5f * (v - lp);
        if (i >= 128u) {
            if (lp < mn) mn = lp;
            if (lp > mx) mx = lp;
        }
    }
    float span = mx - mn;
    if (span < 0.15f) return -1;
    float thr = mn + 0.18f * span;
    lp = 0.0f;
    int run = 0, last_broad_end = -1, broad_count = 0;
    for (uint32_t i = 1u; i < count; i += 8u) {
        float pi = (float)iq[2u * (i - 1u)], pq = (float)iq[2u * (i - 1u) + 1u];
        float ci = (float)iq[2u * i],        cq = (float)iq[2u * i + 1u];
        float v = sign * fast_atan2f(pi * cq - pq * ci, pi * ci + pq * cq);
        lp += 0.5f * (v - lp);
        if (lp < thr) {
            run++;
        } else {
            if (run >= 24) {
                last_broad_end = (int)i;
                broad_count++;
            }
            run = 0;
        }
    }
    return (broad_count >= 2) ? last_broad_end : -1;
}

int fm_cvbs_process_bb_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count)
{
    int fields = 0;
    if (!d || !bb || count == 0u) return 0;

    /* Matches FM-S8 / ITCM LUT contract: +/-127 codes == +/-pi rad/sample */
    const float scale   = (d->invert_fm ? -1.0f : 1.0f) * (PI_F / 127.0f);
    const float lpf_a   = d->lpf_alpha;
    const float sync_a  = d->sync_lpf_alpha;
    float *const lbuf   = d->line_buf;
    float *const sbuf   = d->sync_buf;

    /* Register-hoisted hot state (eliminates 15+ struct loads/stores per sample on Cortex-A55!) */
    float lpf_y     = d->lpf_y;
    float sync_lpf  = d->sync_lpf;
    float sync_lvl  = d->sync_level;
    float white_lvl = d->white_level;
    float span      = white_lvl - sync_lvl; if (span < 0.08f) span = 0.08f;
    float sync_thr  = (d->hsync_locked && d->sync_thr_locked != 0.0f)
                          ? d->sync_thr_locked
                          : (sync_lvl + 0.145f * span);
    float line_pos  = d->line_pos;
    float max_pos   = d->nom_line_samples * 1.08f;
    float sync_int  = d->sync_int;
    int   line_len  = d->line_len;
    int   lvl_ready = (d->level_init >= 128.0f) ? 1 : 0;
    uint64_t s_idx  = d->sample_idx;

    if (!d->bb_win_init) {
        float x0 = (float)bb[0] * scale;
        d->bb_s0 = x0;
        d->bb_s1 = x0;
        d->bb_win_init = 1;
    }
    float bb0 = d->bb_s0;
    float bb1 = d->bb_s1;
    uint32_t clicks = 0u;

    for (uint32_t n = 0; n < count; n++) {
        /* Inline branch-minimized outlier-gated 3-tap median FM click despiker */
        float x = (float)bb[n] * scale;
        float v_in = bb1;
        float avg = 0.5f * (bb0 + x);
        float d_mid = bb1 - avg;
        if (__builtin_expect(d_mid > 1.45f || d_mid < -1.45f, 0)) {
            float m = median3f(bb0, bb1, x);
            float dm = bb1 - m;
            if (dm > 1.45f || dm < -1.45f) {
                v_in = m;
                clicks++;
            }
        }
        bb0 = bb1;
        bb1 = x;

        float ny  = lpf_y    + lpf_a  * (v_in - lpf_y);
        float nvs = sync_lpf + sync_a * (v_in - sync_lpf);

        if (__builtin_expect(lvl_ready && nvs >= sync_thr && sync_int == 0.0f &&
                             (line_pos + 1.0f) < max_pos, 1)) {
            /* FAST PATH (~93% of all samples): pure ARM64 FP registers, zero struct traffic! */
            lpf_y    = ny;
            sync_lpf = nvs;
            if ((n & 7u) == 0u) {
                float ds = nvs - sync_lvl;
                if (ds < -0.35f) ds = -0.35f;
                sync_lvl += (nvs < sync_lvl ? 0.12f : 0.00024f) * ds;
                float dw = nvs - white_lvl;
                if (dw > 0.35f) dw = 0.35f;
                white_lvl += (nvs > white_lvl ? 0.08f : 0.00016f) * dw;
                if (!(d->hsync_locked && d->sync_thr_locked != 0.0f)) {
                    float sp = white_lvl - sync_lvl;
                    if (sp < 0.08f) sp = 0.08f;
                    sync_thr = sync_lvl + 0.145f * sp;
                }
            }
            if (__builtin_expect(line_len == 0, 0)) {
                d->line_start_idx = s_idx;
            }
            if (__builtin_expect(line_len < CVBS_LINE_BUF_N, 1)) {
                lbuf[line_len] = lpf_y;
                sbuf[line_len] = sync_lpf;
                line_len++;
            }
            s_idx++;
            line_pos += 1.0f;
        } else {
            /* Slow path (~7% of samples: sync pulses, flywheel edges, scanline decode) */
            d->lpf_y       = lpf_y;
            d->sync_lpf    = sync_lpf;
            d->sync_level  = sync_lvl;
            d->white_level = white_lvl;
            d->line_len    = line_len;
            d->line_pos    = line_pos;
            d->sample_idx  = s_idx;
            fields += process_baseband_sample(d, v_in);
            lpf_y     = d->lpf_y;
            sync_lpf  = d->sync_lpf;
            sync_lvl  = d->sync_level;
            white_lvl = d->white_level;
            line_len  = d->line_len;
            line_pos  = d->line_pos;
            sync_int  = d->sync_int;
            s_idx     = d->sample_idx;
            max_pos   = d->nom_line_samples * 1.08f;
            lvl_ready = (d->level_init >= 128.0f) ? 1 : 0;
            float sp  = white_lvl - sync_lvl;
            if (sp < 0.08f) sp = 0.08f;
            sync_thr  = (d->hsync_locked && d->sync_thr_locked != 0.0f)
                            ? d->sync_thr_locked
                            : (sync_lvl + 0.145f * sp);
        }
    }

    d->lpf_y       = lpf_y;
    d->sync_lpf    = sync_lpf;
    d->sync_level  = sync_lvl;
    d->white_level = white_lvl;
    d->line_len    = line_len;
    d->line_pos    = line_pos;
    d->sample_idx  = s_idx;
    d->bb_s0       = bb0;
    d->bb_s1       = bb1;
    float chunk_cr = (float)clicks / (float)count;
    d->click_rate  = 0.70f * d->click_rate + 0.30f * chunk_cr;
    return fields;
}

int fm_cvbs_process_i8(fm_cvbs_demod_t *d, const int8_t *iq, uint32_t count)
{
    int fields = 0;
    int32_t pi = d->prev_i;
    int32_t pq = d->prev_q;
    float avg_m2 = d->avg_mag2;
    float dc_i = d->dc_i;
    float dc_q = d->dc_q;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    for (uint32_t n = 0; n < count; n++) {
        int32_t ci = iq[2u * n];
        int32_t cq = iq[2u * n + 1u];
        dc_i += 0.00015f * ((float)ci - dc_i);
        dc_q += 0.00015f * ((float)cq - dc_q);
        float fpi = (float)pi - dc_i, fpq = (float)pq - dc_q;
        float fci = (float)ci - dc_i, fcq = (float)cq - dc_q;
        float cross = fpi * fcq - fpq * fci;
        float dot   = fpi * fci + fpq * fcq;
        float pm2   = fpi * fpi + fpq * fpq;
        float cm2   = fci * fci + fcq * fcq;
        pi = ci;
        pq = cq;

        if (avg_m2 <= 1.0f) avg_m2 = cm2 + 1.0f;
        else                avg_m2 += 0.002f * (cm2 - avg_m2);

        float df = sign * fast_atan2f(cross, dot);

        float mmin = cm2 < pm2 ? cm2 : pm2;
        float thr  = 0.015f * avg_m2;
        if (mmin < thr && thr > 1.0f) {
            float g = mmin / thr;
            df = d->lpf_y + g * (df - d->lpf_y);
        }

        fields += process_baseband_sample(d, despike_bb_sample(d, df));
    }
    d->dc_i     = dc_i;
    d->dc_q     = dc_q;
    d->prev_i   = pi;
    d->prev_q   = pq;
    d->avg_mag2 = avg_m2;
    return fields;
}

/* ---- Textbook Global Full-Field Time-Base-Corrected (TBC) Decoder ----
 * Implements established ADV7180 / LM1881 / ld-decode analog video principles
 * over a complete disjoint 21.33 ms PAL or 17.07 ms NTSC int8 FM baseband field:
 *   1. Global 256-bin histogram sync slicing (p2 sync tip / p98 white)
 *   2. 16-tap integer boxcar sync separator (zero extra field-sized RAM!)
 *   3. Circular-phase PAL/NTSC consensus + 2-pass OLS flywheel regression
 *      t(m) = t0 + m * L_exact (tracks exact VTX crystal ppm drift!)
 *   4. LM1881 broad-pulse duty integrator V-sync (weighted centroid + wrap-around)
 *      with 20-line circular dark-VBI fallback -> exact modulo-312/262 line map
 *   5. Tight +/-14-sample sub-sample H-sync edge snap + frame-median sync height
 *   6. 280-line coherent frame color burst lock (+24 dB burst SNR, 0 B&W flicker!)
 *   7. Top-to-bottom active line render with true adjacent-line PAL delay comb
 */
#define TBC_MAX_EDGES 512
#define TBC_MAX_LINES 384
#define TBC_MAX_SEGS  4

/* Fast inline 3-tap outlier-gated despiker directly on signed int8 FM baseband */
static inline float tbc_sample_despiked(const int8_t *bb, int idx, int sign)
{
    float s0 = (float)((int)bb[idx - 1] * sign);
    float s1 = (float)((int)bb[idx]     * sign);
    float s2 = (float)((int)bb[idx + 1] * sign);
    float avg = 0.5f * (s0 + s2);
    float dm  = s1 - avg;
    if (__builtin_expect(dm > 58.0f || dm < -58.0f, 0)) {
        float m = median3f(s0, s1, s2);
        float d2 = s1 - m;
        if (d2 > 58.0f || d2 < -58.0f) return m;
    }
    return s1;
}

static inline double tbc_rem_sym(double x, double m)
{
    double k = (double)(int64_t)(x / m + (x >= 0.0 ? 0.5 : -0.5));
    double r = x - k * m;
    if (r >=  0.5 * m) r -= m;
    if (r <  -0.5 * m) r += m;
    return r;
}

static float tbc_eval_circ_R_strided(const float *edges, int n_edges, double L_cand, int step, double *out_phi)
{
    const double w = TWO_PI_D / L_cand;
    double c_sum = 0.0, s_sum = 0.0;
    int cnt = 0;
    for (int k = 0; k < n_edges; k += step) {
        double ph = wrap_2pi_d((double)edges[k] * w);
        c_sum += fs_cos_d(ph);
        s_sum += fs_sin_d(ph);
        cnt++;
    }
    if (out_phi) *out_phi = (double)fast_atan2f((float)s_sum, (float)c_sum);
    return (cnt > 0) ? (fs_hypot_f(c_sum, s_sum) / (float)cnt) : 0.0f;
}

/* Partition H-sync falling edges into phase-contiguous segments whenever a sustained
 * hardware DMA pause (e.g. Sparrow2 6.000 ms O4 TDD gate -> +254-sample phase jump) occurs. */
static int tbc_segment_edges(const float *edges, int n_edges, double L_nom,
                             int seg_s[TBC_MAX_SEGS], int seg_e[TBC_MAX_SEGS])
{
    if (n_edges <= 0) return 0;
    int n_segs = 1;
    seg_s[0] = 0;
    double anchor = (double)edges[0];

    const double tol = L_nom * 0.0265; /* ~26 samples @ 15.36 MSPS, ~13 @ 7.68 MSPS */
    const double tol_old = L_nom * 0.0285;
    for (int k = 1; k < n_edges; k++) {
        double e  = (double)edges[k];
        double df = e - anchor;
        double rem = tbc_rem_sym(df, L_nom);
        double arem = rem < 0.0 ? -rem : rem;
        if (arem < tol) {
            anchor = e;
            continue;
        }
        /* Tolerate 0.5H equalizing pulses & V-sync half-line transitions without moving anchor */
        double rem_h = tbc_rem_sym(df, 0.5 * L_nom);
        double arem_h = rem_h < 0.0 ? -rem_h : rem_h;
        if ((df > 0.43 * L_nom && df < 0.57 * L_nom) || (df > 1.45 * L_nom && arem_h < tol)) {
            continue;
        }
        /* Sustained phase discontinuity? Check next edges modulo 0.5*L_nom so 0.5H equalizing
         * and V-sync pulses immediately after a 6 ms DMA pause STILL split at the EXACT first
         * post-pause edge (never swallowing a post-pause V-sync into the pre-pause segment!). */
        if (k + 4 < n_edges && n_segs < TBC_MAX_SEGS) {
            int ok_new = 1;
            int off_old = 0;
            for (int j = 1; j <= 4; j++) {
                double dstep = (double)edges[k + j] - (double)edges[k + j - 1];
                double rj = tbc_rem_sym(dstep, 0.5 * L_nom);
                if (rj < -tol || rj > tol) { ok_new = 0; break; }
                double rold = tbc_rem_sym((double)edges[k + j] - anchor, 0.5 * L_nom);
                if (rold < -tol_old || rold > tol_old) off_old++;
            }
            if (ok_new && off_old >= 3) {
                seg_e[n_segs - 1] = k;
                seg_s[n_segs]     = k;
                n_segs++;
                anchor = e;
            }
        }
    }
    seg_e[n_segs - 1] = n_edges;
    return n_segs;
}

static float tbc_eval_segmented_R(const float *edges, int n_edges, double L_nom,
                                  int seg_s[TBC_MAX_SEGS], int seg_e[TBC_MAX_SEGS], int *out_nsegs,
                                  double seg_L[TBC_MAX_SEGS], double seg_ph[TBC_MAX_SEGS], float seg_R[TBC_MAX_SEGS])
{
    static const double ppm_offs[5] = { -0.16, -0.08, 0.0, 0.08, 0.16 };
    int ns = tbc_segment_edges(edges, n_edges, L_nom, seg_s, seg_e);
    if (out_nsegs) *out_nsegs = ns;

    float w_sum = 0.0f;
    int   e_sum = 0;
    const double ppm_scale = L_nom / 983.0;
    for (int s = 0; s < ns; s++) {
        int len = seg_e[s] - seg_s[s];
        if (seg_L)  seg_L[s]  = L_nom;
        if (seg_ph) seg_ph[s] = 0.0;
        if (seg_R)  seg_R[s]  = 0.0f;
        if (len < 18) continue;
        int step = (len > 120) ? 2 : 1;
        float best_r = -1.0f;
        double best_L = L_nom, best_ph = 0.0;
        for (int k = 0; k < 5; k++) {
            double ph = 0.0;
            double Lc = L_nom + ppm_offs[k] * ppm_scale;
            float r = tbc_eval_circ_R_strided(&edges[seg_s[s]], len, Lc, step, &ph);
            if (r > best_r) { best_r = r; best_L = Lc; best_ph = ph; }
        }
        if (seg_L)  seg_L[s]  = best_L;
        if (seg_ph) seg_ph[s] = best_ph;
        if (seg_R)  seg_R[s]  = best_r;
        w_sum += best_r * (float)len;
        e_sum += len;
    }
    return (e_sum >= 20) ? (w_sum / (float)e_sum) : 0.0f;
}

typedef struct {
    int    edge_s;
    int    edge_e;
    double bound_lo;
    double bound_hi;
    double t0;
    double L_exact;
    int    n_lines;
    float  best_R;
    float  vs_sum;
    float  vs_cent;
    int    has_vs;
    int    has_orig;
    int    vs_orig;
    int    vs_parity;
    float  min_dark_sum;
    int    dark_orig;
    float  duty[TBC_MAX_LINES];
} tbc_seg_t;

/* Measure sub-line broad V-sync half-line phase (0 = Even/Top 0.0H, 1 = Odd/Bottom 0.5H, -1 = unsure).
 * Works identically on both PAL (625i) and NTSC (525i), and stays 0 on non-interlaced 240p/288p cameras! */
static void tbc_line_half_duty(const int8_t *bb, uint32_t count, int sign,
                               double t0, double L_exact, int m,
                               int32_t thr4, int dstep,
                               float *out_h0, float *out_h1)
{
    const int iL    = (int)(L_exact + 0.5);
    const int halfL = iL >> 1;
    int p0 = (int)(t0 + (double)m * L_exact + 0.5);
    int lo0 = 0, tot0 = 0, lo1 = 0, tot1 = 0;
    if (p0 >= 0) {
        for (int k = 0; k + 4 < halfL && p0 + k + 4 < (int)count; k += dstep) {
            int p = p0 + k;
            int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
            if (v4 < thr4) lo0++;
            tot0++;
        }
        for (int k = halfL; k + 4 < iL && p0 + k + 4 < (int)count; k += dstep) {
            int p = p0 + k;
            int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
            if (v4 < thr4) lo1++;
            tot1++;
        }
    }
    *out_h0 = (tot0 > 0) ? ((float)lo0 / (float)tot0) : 0.0f;
    *out_h1 = (tot1 > 0) ? ((float)lo1 / (float)tot1) : 0.0f;
}

static int tbc_measure_vsync_parity(const int8_t *bb, uint32_t count, int sign,
                                    double t0, double L_exact, int n_lines,
                                    int m_start, int m_len,
                                    int32_t thr4, int dstep, int is_pal)
{
    if (m_len < 2 || m_start < 0 || m_start + m_len > n_lines) return -1;
    int m_first = m_start;
    int m_last  = m_start + m_len - 1;
    float f0 = 0.0f, f1 = 0.0f, l0 = 0.0f, l1 = 0.0f;
    tbc_line_half_duty(bb, count, sign, t0, L_exact, m_first, thr4, dstep, &f0, &f1);
    if (f0 >= 0.48f && m_first > 0) {
        float pf0 = 0.0f, pf1 = 0.0f;
        tbc_line_half_duty(bb, count, sign, t0, L_exact, m_first - 1, thr4, dstep, &pf0, &pf1);
        if (pf0 < 0.28f && pf1 >= 0.45f) { f0 = pf0; f1 = pf1; }
    }
    if (f1 - f0 > 0.30f && f1 >= 0.45f) return 1; /* Broad V-sync starts at 0.5H (Odd/Bottom field) */
    if (f0 >= 0.45f && f1 >= 0.45f)     return 0; /* Broad V-sync starts at 0.0H (Even/Top field) */

    if (is_pal) {
        tbc_line_half_duty(bb, count, sign, t0, L_exact, m_last, thr4, dstep, &l0, &l1);
        if (l1 >= 0.48f && m_last + 1 < n_lines) {
            float nl0 = 0.0f, nl1 = 0.0f;
            tbc_line_half_duty(bb, count, sign, t0, L_exact, m_last + 1, thr4, dstep, &nl0, &nl1);
            if (nl0 >= 0.45f && nl1 < 0.28f) { l0 = nl0; l1 = nl1; }
        }
        if (l0 - l1 > 0.30f && l0 >= 0.45f) return 0;
        if (l0 >= 0.45f && l1 >= 0.45f)     return 1;
    }
    return -1;
}

static void tbc_update_field_parity(fm_cvbs_demod_t *d, int measured_parity)
{
    if (measured_parity >= 0) {
        if (d->field_parity_valid) {
            if (measured_parity != d->field_parity) {
                if (d->interlaced_score < 8) d->interlaced_score += 2;
                if (d->interlaced_score > 8) d->interlaced_score = 8;
            } else {
                if (d->interlaced_score > 0) d->interlaced_score--;
            }
        }
        d->field_parity       = measured_parity & 1;
        d->field_parity_valid = 1;
    } else if (d->field_parity_valid && d->interlaced_score >= 2) {
        d->field_parity ^= 1;
    } else {
        d->field_parity       = 0;
        d->field_parity_valid = 0;
    }
}

typedef struct {
    float lb[CVBS_LINE_BUF_N];
    float raw_tmp[CVBS_LINE_BUF_N];
    float comb_raw[2][CVBS_OUT_W];
    float comb_y1d[2][CVBS_OUT_W];
    float pal_prev_u[CVBS_OUT_W];
    float pal_prev_v[CVBS_OUT_W];
} tbc_slice_ws_t;

static tbc_slice_ws_t s_tbc_ws[4];

/* 16-byte-aligned planar Y/U/V buffers (+16 px left & right border padding for branchless NEON!) */
#define PP_PAD 16
static uint8_t  s_pp_y[CVBS_OUT_H_MAX][CVBS_OUT_W + 2 * PP_PAD] __attribute__((aligned(16)));
static uint8_t  s_pp_u[CVBS_OUT_H_MAX][CVBS_OUT_W + 2 * PP_PAD] __attribute__((aligned(16)));
static uint8_t  s_pp_v[CVBS_OUT_H_MAX][CVBS_OUT_W + 2 * PP_PAD] __attribute__((aligned(16)));
static uint8_t  s_prev_y[CVBS_OUT_H_MAX][CVBS_OUT_W] __attribute__((aligned(16)));
static uint8_t  s_prev_u[CVBS_OUT_H_MAX][CVBS_OUT_W] __attribute__((aligned(16)));
static uint8_t  s_prev_v[CVBS_OUT_H_MAX][CVBS_OUT_W] __attribute__((aligned(16)));
static uint16_t s_pp_chaos[CVBS_OUT_H_MAX]; /* per-row 2D horizontal+vertical rainbow-confetti count */
static float    s_lo_cos[CVBS_OUT_W] __attribute__((aligned(16)));
static float    s_lo_sin[CVBS_OUT_W] __attribute__((aligned(16)));
static float    s_sinc12[64][12]     __attribute__((aligned(16)));
static float    s_sinc8[64][8]       __attribute__((aligned(16)));
static int      s_sinc12_ready = 0;

/* 64-phase Lanczos fractional-delay resamplers for 10.24 MSPS color:
 *  - NTSC 3.58 MHz: 8-tap Lanczos-4 (s_sinc8, flat within 2.9%, 33% fewer FMAs!)
 *  - PAL  4.43 MHz: 12-tap Lanczos-6 (s_sinc12, keeps 4.43 MHz within 0.79..1.00 near 5.12 MHz Nyquist!) */
static void tbc_init_sinc12(void)
{
    if (s_sinc12_ready) return;
    const double pi_d = 3.14159265358979323846;
    for (int q = 0; q < 64; q++) {
        double fr = (double)q / 64.0;
        double sum12 = 0.0, tmp12[12];
        for (int j = 0; j < 12; j++) {
            double d = (double)(j - 5) - fr;
            double v;
            if (d > -1e-9 && d < 1e-9) {
                v = 1.0;
            } else {
                double pd = pi_d * d;
                double p6 = pd * (1.0 / 6.0);
                v = (fs_sin_d(pd) / pd) * (fs_sin_d(p6) / p6);
            }
            tmp12[j] = v;
            sum12 += v;
        }
        double inv12 = (sum12 > 1e-9) ? (1.0 / sum12) : 1.0;
        for (int j = 0; j < 12; j++) s_sinc12[q][j] = (float)(tmp12[j] * inv12);

        double sum8 = 0.0, tmp8[8];
        for (int j = 0; j < 8; j++) {
            double d = (double)(j - 3) - fr;
            double v;
            if (d > -1e-9 && d < 1e-9) {
                v = 1.0;
            } else {
                double pd = pi_d * d;
                double p4 = pd * 0.25;
                v = (fs_sin_d(pd) / pd) * (fs_sin_d(p4) / p4);
            }
            tmp8[j] = v;
            sum8 += v;
        }
        double inv8 = (sum8 > 1e-9) ? (1.0 / sum8) : 1.0;
        for (int j = 0; j < 8; j++) s_sinc8[q][j] = (float)(tmp8[j] * inv8);
    }
    s_sinc12_ready = 1;
}

#if CVBS_HAS_NEON
/* 5-tap ringing-free Gaussian chroma LPF: [1, 3, 4, 3, 1] / 12 (with pad=2: a=[x-2..x+1], b=[x+2..x+5])
 * Half the halo width of a 7-tap boxcar, zero rectangular sidelobe bounce, -35 dB @ 2*fsc NTSC / -21 dB PAL! */
static inline float32x4_t neon_gauss5_f32(float32x4_t a, float32x4_t b, float32x4_t v_inv12)
{
    float32x4_t xm2 = a;
    float32x4_t xm1 = vextq_f32(a, b, 1);
    float32x4_t x0  = vextq_f32(a, b, 2);
    float32x4_t xp1 = vextq_f32(a, b, 3);
    float32x4_t xp2 = b;
    float32x4_t s1  = vaddq_f32(xm2, xp2);
    float32x4_t s2  = vaddq_f32(xm1, xp1);
    float32x4_t acc = vfmaq_f32(s1, vdupq_n_f32(3.0f), s2);
    acc             = vfmaq_f32(acc, vdupq_n_f32(4.0f), x0);
    return vmulq_f32(acc, v_inv12);
}

static inline float32x4_t neon_box7_f32(float32x4_t a, float32x4_t b, float32x4_t c, float32x4_t v_inv7)
{
    float32x4_t s = vaddq_f32(a, b);
    s = vaddq_f32(s, vextq_f32(a, b, 1));
    s = vaddq_f32(s, vextq_f32(a, b, 2));
    s = vaddq_f32(s, vextq_f32(a, b, 3));
    s = vaddq_f32(s, vextq_f32(b, c, 1));
    s = vaddq_f32(s, vextq_f32(b, c, 2));
    return vmulq_f32(s, v_inv7);
}

static inline uint8x8_t neon_f32x8_to_u8(float32x4_t lo, float32x4_t hi)
{
#if defined(__aarch64__)
    int32x4_t ilo = vcvtnq_s32_f32(lo);
    int32x4_t ihi = vcvtnq_s32_f32(hi);
#else
    const float32x4_t v_half = vdupq_n_f32(0.5f);
    int32x4_t ilo = vcvtq_s32_f32(vaddq_f32(lo, v_half));
    int32x4_t ihi = vcvtq_s32_f32(vaddq_f32(hi, v_half));
#endif
    return vqmovun_s16(vcombine_s16(vqmovn_s32(ilo), vqmovn_s32(ihi)));
}
#endif

typedef struct {
    fm_cvbs_demod_t *d;
    const int8_t    *bb;
    uint32_t         count;
    int              sign, is_pal, is_quality, is_fast_bw, seg_color_ok, comb_d, max_bb_i, pal_even_vsign;
    int              y_base, y_min_valid;
    float            fs, act_start_off, act_dur, px_step, sc_half_f, osc_dc, osc_ds, cb_mid_off;
    float            c_scale, y_scale, inv_video_span, frame_blank, dphi_line, uf_unit_r, uf_unit_i;
    float            lpf_c0, lpf_c1, lpf_c2;
    double           L_exact, w_sc_d, w_sc_eff_d;
    const int       *line_for_y;
    const float     *t_edge, *blank_avg, *b_re, *b_im;
    const uint8_t   *line_locked, *b_ok;
    uint8_t         *row_written;
    uint32_t         slice_clr[4];
} tbc_render_ctx_t;

static void tbc_render_slice(int rel_y_start, int rel_y_end, int slice_id, void *vctx)
{
    tbc_render_ctx_t *c = (tbc_render_ctx_t *)vctx;
    int y_start = c->y_base + rel_y_start;
    int y_end   = c->y_base + rel_y_end;
    tbc_slice_ws_t *ws = &s_tbc_ws[slice_id & 3];
    fm_cvbs_demod_t *const d = c->d;
    const int8_t *const bb = c->bb;
    const int sign = c->sign, is_pal = c->is_pal, is_quality = c->is_quality, is_fast_bw = c->is_fast_bw;
    const int comb_d = c->comb_d, max_bb_i = c->max_bb_i;

    int   comb_y[2]  = { -100, -100 };
    float comb_te[2] = { 0.0f, 0.0f };
    int   pal_pv = 0;
    uint32_t clr_cnt = 0u;

    /* Start 2 lines early on non-zero slices to warm up 2D PAL comb & 1-line delay comb seamlessly! */
    int y_warm = y_start;
    if (c->seg_color_ok && y_start > c->y_min_valid) {
        y_warm = y_start - 2;
        if (y_warm < c->y_min_valid) y_warm = c->y_min_valid;
    }

    for (int y = y_warm; y < y_end; y++) {
        const int is_warmup = (y < y_start) ? 1 : 0;
        int m = c->line_for_y[y];
        if (m < 0) { pal_pv = 0; continue; }
        if (!is_warmup && c->row_written[y]) { pal_pv = 0; continue; }
        uint32_t *row = &d->fb[y * CVBS_OUT_W];

        const float edge_t = c->t_edge[m];
        const float ba = c->line_locked[m] ? (0.75f * c->blank_avg[m] + 0.25f * c->frame_blank) : c->frame_blank;
        const float f_act0 = edge_t + c->act_start_off;

        const int w_pad = (c->fs < 12000000.0f && c->fs >= 9000000.0f) ? 10 : 8;
        int w_start = (int)f_act0 - w_pad;
        int w_end   = (int)(f_act0 + c->act_dur) + w_pad;
        if (w_start < 5) w_start = 5;
        if (w_end > max_bb_i - 4) w_end = max_bb_i - 4;
        int w_len = w_end - w_start + 1;
        if (w_len < 16 || w_len >= CVBS_LINE_BUF_N - 16) { pal_pv = 0; continue; }

        float *__restrict__ const lb = ws->lb;
        if (is_quality) {
            /* 1- & 2-sample FM threshold click blanker + adaptive LPF.
             * At 10.24 MSPS (PAL 4.43 MHz = 156 deg/sample), raise despiker gates
             * so saturated chroma bars never trigger the 1-sample spike blanker! */
            float *__restrict__ const raw_tmp = ws->raw_tmp;
            const int8_t *__restrict__ const bbs = bb + w_start - 2;
            const float fsign = (float)sign;
            const int n_raw = w_len + 4;
            const int low_fs_clr = (c->fs < 12000000.0f) ? 1 : 0;
            const float thr1_f = low_fs_clr ? 80.0f : 52.0f;
            const float thr2_f = low_fs_clr ? 130.0f : 102.0f;
            int k = 0;
#if CVBS_HAS_NEON
            const int16x8_t v_104 = vdupq_n_s16(low_fs_clr ? 160 : 104);
            const int16x8_t v_204 = vdupq_n_s16(low_fs_clr ? 260 : 204);
            const int16x8_t v_36  = vdupq_n_s16(36);
            const float32x4_t v_hsign = vdupq_n_f32(0.5f * fsign);
            for (; k + 8 <= n_raw; k += 8) {
                int8x8_t v_l2 = vld1_s8(bbs + k - 2);
                int8x8_t v_l  = vld1_s8(bbs + k - 1);
                int8x8_t v_c  = vld1_s8(bbs + k);
                int8x8_t v_r  = vld1_s8(bbs + k + 1);
                int8x8_t v_r2 = vld1_s8(bbs + k + 2);
                int16x8_t vc2  = vshlq_n_s16(vmovl_s8(v_c), 1);
                int16x8_t vsum = vaddl_s8(v_l, v_r);
                int16x8_t vsum2 = vaddl_s8(v_l2, v_r2);
                int16x8_t vdif2 = vabdq_s16(vmovl_s8(v_l2), vmovl_s8(v_r2));
                uint16x8_t sp1 = vcgtq_s16(vabdq_s16(vc2, vsum), v_104);
                /* 2-sample threshold click guard (>102/120 codes vs k+-2): catches 2pi FM clicks without touching vivid chroma! */
                uint16x8_t sp2 = vandq_u16(vcgtq_s16(vabdq_s16(vc2, vsum2), v_204), vcltq_s16(vdif2, v_36));
                int16x8_t pick = vbslq_s16(sp1, vsum, vbslq_s16(sp2, vsum2, vc2));
                vst1q_f32(raw_tmp + k,     vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(pick))),  v_hsign));
                vst1q_f32(raw_tmp + k + 4, vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(pick))), v_hsign));
            }
#endif
            for (; k < n_raw; k++) {
                float vc  = (float)bbs[k] * fsign;
                float av1 = 0.5f * (float)((int)bbs[k - 1] + (int)bbs[k + 1]) * fsign;
                float df1 = vc - av1; if (df1 < 0.0f) df1 = -df1;
                if (df1 > thr1_f) {
                    raw_tmp[k] = av1;
                } else {
                    int d2 = (int)bbs[k - 2] - (int)bbs[k + 2]; if (d2 < 0) d2 = -d2;
                    float av2 = 0.5f * (float)((int)bbs[k - 2] + (int)bbs[k + 2]) * fsign;
                    float df2 = vc - av2; if (df2 < 0.0f) df2 = -df2;
                    raw_tmp[k] = (d2 < 36 && df2 > thr2_f) ? av2 : vc;
                }
            }
            k = 0;
            const float fc0 = c->lpf_c0, fc1 = c->lpf_c1, fc2 = c->lpf_c2;
            if (fc2 == 0.0f && fc1 == 0.0f && fc0 == 1.0f) {
                /* Clean 10.24 MSPS video: LPF is identity (M7 3:2 polyphase already band-limits). */
                for (; k < w_len; k++) lb[k] = raw_tmp[k + 2];
            } else if (fc2 == 0.0f) {
                /* 10.24 MSPS snow blend: outer taps are exactly zero -> 3-tap kernel. */
#if CVBS_HAS_NEON
                const float32x4_t vc0 = vdupq_n_f32(fc0);
                const float32x4_t vc1 = vdupq_n_f32(fc1);
                for (; k + 4 <= w_len; k += 4) {
                    const float *p = raw_tmp + k + 2;
                    float32x4_t acc = vmulq_f32(vc0, vld1q_f32(p));
                    acc = vfmaq_f32(acc, vc1, vaddq_f32(vld1q_f32(p - 1), vld1q_f32(p + 1)));
                    vst1q_f32(lb + k, acc);
                }
#endif
                for (; k < w_len; k++) {
                    int j = k + 2;
                    lb[k] = fc0 * raw_tmp[j] + fc1 * (raw_tmp[j - 1] + raw_tmp[j + 1]);
                }
            } else {
#if CVBS_HAS_NEON
                const float32x4_t vc0  = vdupq_n_f32(fc0);
                const float32x4_t vc1  = vdupq_n_f32(fc1);
                const float32x4_t vc2f = vdupq_n_f32(fc2);
                for (; k + 4 <= w_len; k += 4) {
                    const float *p = raw_tmp + k + 2;
                    float32x4_t acc = vmulq_f32(vc0, vld1q_f32(p));
                    acc = vfmaq_f32(acc, vc1,  vaddq_f32(vld1q_f32(p - 1), vld1q_f32(p + 1)));
                    acc = vfmaq_f32(acc, vc2f, vaddq_f32(vld1q_f32(p - 2), vld1q_f32(p + 2)));
                    vst1q_f32(lb + k, acc);
                }
#endif
                for (; k < w_len; k++) {
                    int j = k + 2;
                    lb[k] =  fc0 * raw_tmp[j]
                          +  fc1 * (raw_tmp[j - 1] + raw_tmp[j + 1])
                          +  fc2 * (raw_tmp[j - 2] + raw_tmp[j + 2]);
                }
            }
        } else if (is_fast_bw) {
            /* Sparrow2 M7 already applies 4-tap [1,1,1,1]/4 anti-aliasing notch before 2:1 decimation;
             * apply crisp NEON 3-tap [0.125, 0.750, 0.125] polish so OSD text stays razor-sharp! */
            float *__restrict__ const raw_tmp = ws->raw_tmp;
            const int8_t *__restrict__ const bbs = bb + w_start - 1;
            const float fsign = (float)sign;
            const int n_raw = w_len + 2;
            int k = 0;
#if CVBS_HAS_NEON
            const int16x8_t v_104 = vdupq_n_s16(104);
            const float32x4_t v_hsign = vdupq_n_f32(0.5f * fsign);
            for (; k + 8 <= n_raw; k += 8) {
                int8x8_t v_l = vld1_s8(bbs + k - 1);
                int8x8_t v_c = vld1_s8(bbs + k);
                int8x8_t v_r = vld1_s8(bbs + k + 1);
                int16x8_t vc2  = vshlq_n_s16(vmovl_s8(v_c), 1);
                int16x8_t vsum = vaddl_s8(v_l, v_r);
                uint16x8_t sp  = vcgtq_s16(vabdq_s16(vc2, vsum), v_104);
                int16x8_t pick = vbslq_s16(sp, vsum, vc2);
                vst1q_f32(raw_tmp + k,     vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(pick))),  v_hsign));
                vst1q_f32(raw_tmp + k + 4, vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(pick))), v_hsign));
            }
#endif
            for (; k < n_raw; k++) {
                float vc = (float)bbs[k] * fsign;
                float av = 0.5f * (float)((int)bbs[k - 1] + (int)bbs[k + 1]) * fsign;
                float df = vc - av;
                if (df < 0.0f) df = -df;
                raw_tmp[k] = (df > 52.0f) ? av : vc;
            }
            k = 0;
#if CVBS_HAS_NEON
            const float32x4_t v75 = vdupq_n_f32(0.750f);
            const float32x4_t v125 = vdupq_n_f32(0.125f);
            for (; k + 4 <= w_len; k += 4) {
                const float *p = raw_tmp + k + 1;
                float32x4_t acc = vmulq_f32(v75, vld1q_f32(p));
                acc = vfmaq_f32(acc, v125, vaddq_f32(vld1q_f32(p - 1), vld1q_f32(p + 1)));
                vst1q_f32(lb + k, acc);
            }
#endif
            for (; k < w_len; k++) {
                int j = k + 1;
                lb[k] = 0.750f * raw_tmp[j] + 0.125f * (raw_tmp[j - 1] + raw_tmp[j + 1]);
            }
        } else {
            const float lpf_a = d->lpf_alpha;
            float ly = tbc_sample_despiked(bb, w_start, sign);
            for (int k = 0; k < w_len; k++) {
                float v = tbc_sample_despiked(bb, w_start + k, sign);
                ly += lpf_a * (v - ly);
                lb[k] = ly;
            }
        }
        const float lb_max_f = (float)(w_len - 2);
        const float f_act0_rel = f_act0 - (float)w_start;

        if (c->seg_color_ok) {
            double th_m = wrap_2pi_d((double)m * (double)c->dphi_line);
            float cm = (float)fs_cos_d(th_m);
            float sm = (float)fs_sin_d(th_m);
            float ur = c->uf_unit_r * cm - c->uf_unit_i * sm;
            float ui = c->uf_unit_r * sm + c->uf_unit_i * cm;

            const int pal_vs = is_pal ? (((m & 1) == 0) ? c->pal_even_vsign : -c->pal_even_vsign) : 1;
            if (c->b_ok[m]) {
                float lr = c->b_re[m], li = c->b_im[m];
                if (is_pal) {
                    const float inv_s2 = 0.70710678f;
                    float tr, ti;
                    if (pal_vs > 0) { tr = inv_s2 * (lr + li); ti = inv_s2 * (li - lr); }
                    else            { tr = inv_s2 * (lr - li); ti = inv_s2 * (li + lr); }
                    lr = tr; li = ti;
                }
                float la = fast_sqrtf(lr * lr + li * li);
                if (la > 1e-5f) {
                    lr /= la; li /= la;
                    float dot = ur * lr + ui * li;
                    if (dot > 0.75f) {
                        float br = 0.75f * ur + 0.25f * lr;
                        float bi = 0.75f * ui + 0.25f * li;
                        float ba_n = fast_sqrtf(br * br + bi * bi);
                        if (ba_n > 1e-5f) { ur = br / ba_n; ui = bi / ba_n; }
                    }
                }
            }

            const float ref_c = -ur;
            const float ref_s = -ui;
            /* NTSC V sign. -1 decodes a SMPTE 170M signal correctly (TEST15: burst on -U, V leading U).
             * djAI reports +1 gives the right hues on real captures (yellow showed green, red pink);
             * unconfirmed here, so it is a runtime knob (analog.cmd: set-ntsc-vflip 1) for an A/B check. */
            const float v_sign_f = is_pal ? (-(float)pal_vs) : (fmcvbs_ntsc_vflip ? 1.0f : -1.0f);

            double ph_init = wrap_2pi_d(c->w_sc_d * (double)f_act0 +
                                        (c->w_sc_eff_d - c->w_sc_d) * (double)(c->act_start_off - c->cb_mid_off));
            float c0 = (float)fs_cos_d(ph_init);
            float s0 = (float)fs_sin_d(ph_init);
            float lo_re =  (c0 * ref_c - s0 * ref_s) * c->c_scale;
            float lo_im = -(s0 * ref_c + c0 * ref_s) * c->c_scale;

            float y_arr[CVBS_OUT_W] __attribute__((aligned(16)));
            float u_pad[CVBS_OUT_W + 12] __attribute__((aligned(16)));
            float v_pad[CVBS_OUT_W + 12] __attribute__((aligned(16)));
            float *const u_raw = u_pad + 3;
            float *const v_raw = v_pad + 3;

            const int cslot = is_pal ? (y & 1) : 0;
            int can_comb2d = 0;
            if (is_quality && comb_y[cslot] == y - comb_d) {
                float dte = (edge_t - comb_te[cslot]) - (float)comb_d * (float)c->L_exact;
                if (dte < 0.0f) dte = -dte;
                if (dte < 0.55f) can_comb2d = 1;
            }
            float raw_pad[CVBS_OUT_W + 8] __attribute__((aligned(16)));
            float *__restrict__ const raw_px = raw_pad + 4;
            const float half_px = c->sc_half_f / c->px_step;
            const int   hp_i = (int)half_px;
            const float hp_f = half_px - (float)hp_i;
            const float hp_1 = 1.0f - hp_f;
            const float fpos0 = f_act0_rel - 2.0f * c->px_step;
            const float fpos1 = fpos0 + (float)(CVBS_OUT_W + 4) * c->px_step;
            if (c->fs < 12000000.0f && c->fs >= 9000000.0f &&
                fpos0 >= 5.0f && fpos1 + 0.02f < (float)(w_len - 7)) {
                uint32_t pos_q16 = (uint32_t)(fpos0 * 65536.0f);
                const uint32_t step_q16 = (uint32_t)(c->px_step * 65536.0f + 0.5f);
#if CVBS_HAS_NEON && defined(__aarch64__)
                if (!is_pal) {
                    /* 4-pixel-unrolled 8-tap Lanczos-4 for NTSC 3.58 MHz (0 vaddvq_f32 stalls!) */
                    for (int x = -2; x < CVBS_OUT_W + 2; x += 4) {
                        uint32_t pr0 = pos_q16 + 512u; pos_q16 += step_q16;
                        uint32_t pr1 = pos_q16 + 512u; pos_q16 += step_q16;
                        uint32_t pr2 = pos_q16 + 512u; pos_q16 += step_q16;
                        uint32_t pr3 = pos_q16 + 512u; pos_q16 += step_q16;
                        const float *p0 = lb + (pr0 >> 16) - 3, *w0 = s_sinc8[(pr0 >> 10) & 63u];
                        const float *p1 = lb + (pr1 >> 16) - 3, *w1 = s_sinc8[(pr1 >> 10) & 63u];
                        const float *p2 = lb + (pr2 >> 16) - 3, *w2 = s_sinc8[(pr2 >> 10) & 63u];
                        const float *p3 = lb + (pr3 >> 16) - 3, *w3 = s_sinc8[(pr3 >> 10) & 63u];
                        float32x4_t a0 = vmulq_f32(vld1q_f32(p0),     vld1q_f32(w0));
                        float32x4_t a1 = vmulq_f32(vld1q_f32(p1),     vld1q_f32(w1));
                        float32x4_t a2 = vmulq_f32(vld1q_f32(p2),     vld1q_f32(w2));
                        float32x4_t a3 = vmulq_f32(vld1q_f32(p3),     vld1q_f32(w3));
                        a0 = vfmaq_f32(a0, vld1q_f32(p0 + 4), vld1q_f32(w0 + 4));
                        a1 = vfmaq_f32(a1, vld1q_f32(p1 + 4), vld1q_f32(w1 + 4));
                        a2 = vfmaq_f32(a2, vld1q_f32(p2 + 4), vld1q_f32(w2 + 4));
                        a3 = vfmaq_f32(a3, vld1q_f32(p3 + 4), vld1q_f32(w3 + 4));
                        float32x4_t s01 = vpaddq_f32(a0, a1);
                        float32x4_t s23 = vpaddq_f32(a2, a3);
                        vst1q_f32(raw_px + x, vpaddq_f32(s01, s23));
                    }
                } else {
                    /* 4-pixel-unrolled 12-tap Lanczos-6 for PAL 4.43 MHz (0 vaddvq_f32 stalls!) */
                    for (int x = -2; x < CVBS_OUT_W + 2; x += 4) {
                        uint32_t pr0 = pos_q16 + 512u; pos_q16 += step_q16;
                        uint32_t pr1 = pos_q16 + 512u; pos_q16 += step_q16;
                        uint32_t pr2 = pos_q16 + 512u; pos_q16 += step_q16;
                        uint32_t pr3 = pos_q16 + 512u; pos_q16 += step_q16;
                        const float *p0 = lb + (pr0 >> 16) - 5, *w0 = s_sinc12[(pr0 >> 10) & 63u];
                        const float *p1 = lb + (pr1 >> 16) - 5, *w1 = s_sinc12[(pr1 >> 10) & 63u];
                        const float *p2 = lb + (pr2 >> 16) - 5, *w2 = s_sinc12[(pr2 >> 10) & 63u];
                        const float *p3 = lb + (pr3 >> 16) - 5, *w3 = s_sinc12[(pr3 >> 10) & 63u];
                        float32x4_t a0 = vmulq_f32(vld1q_f32(p0),     vld1q_f32(w0));
                        float32x4_t a1 = vmulq_f32(vld1q_f32(p1),     vld1q_f32(w1));
                        float32x4_t a2 = vmulq_f32(vld1q_f32(p2),     vld1q_f32(w2));
                        float32x4_t a3 = vmulq_f32(vld1q_f32(p3),     vld1q_f32(w3));
                        a0 = vfmaq_f32(a0, vld1q_f32(p0 + 4), vld1q_f32(w0 + 4));
                        a1 = vfmaq_f32(a1, vld1q_f32(p1 + 4), vld1q_f32(w1 + 4));
                        a2 = vfmaq_f32(a2, vld1q_f32(p2 + 4), vld1q_f32(w2 + 4));
                        a3 = vfmaq_f32(a3, vld1q_f32(p3 + 4), vld1q_f32(w3 + 4));
                        a0 = vfmaq_f32(a0, vld1q_f32(p0 + 8), vld1q_f32(w0 + 8));
                        a1 = vfmaq_f32(a1, vld1q_f32(p1 + 8), vld1q_f32(w1 + 8));
                        a2 = vfmaq_f32(a2, vld1q_f32(p2 + 8), vld1q_f32(w2 + 8));
                        a3 = vfmaq_f32(a3, vld1q_f32(p3 + 8), vld1q_f32(w3 + 8));
                        float32x4_t s01 = vpaddq_f32(a0, a1);
                        float32x4_t s23 = vpaddq_f32(a2, a3);
                        vst1q_f32(raw_px + x, vpaddq_f32(s01, s23));
                    }
                }
#else
                if (!is_pal) {
                    for (int x = -2; x < CVBS_OUT_W + 2; x++, pos_q16 += step_q16) {
                        uint32_t pr = pos_q16 + 512u;
                        const float *w = s_sinc8[(pr >> 10) & 63u];
                        const float *p = lb + (pr >> 16) - 3;
                        raw_px[x] = p[0]*w[0] + p[1]*w[1] + p[2]*w[2] + p[3]*w[3]
                                  + p[4]*w[4] + p[5]*w[5] + p[6]*w[6] + p[7]*w[7];
                    }
                } else {
                    for (int x = -2; x < CVBS_OUT_W + 2; x++, pos_q16 += step_q16) {
                        uint32_t pr = pos_q16 + 512u;
                        const float *w = s_sinc12[(pr >> 10) & 63u];
                        const float *p = lb + (pr >> 16) - 5;
                        raw_px[x] = p[0]*w[0] + p[1]*w[1] + p[2]*w[2] + p[3]*w[3]
                                  + p[4]*w[4] + p[5]*w[5] + p[6]*w[6] + p[7]*w[7]
                                  + p[8]*w[8] + p[9]*w[9] + p[10]*w[10] + p[11]*w[11];
                    }
                }
#endif
            } else if (fpos0 >= 0.0f && fpos1 < lb_max_f) {
                uint32_t pos_q16 = (uint32_t)(fpos0 * 65536.0f);
                const uint32_t step_q16 = (uint32_t)(c->px_step * 65536.0f + 0.5f);
                const float inv_65536 = 1.0f / 65536.0f;
                for (int x = -2; x < CVBS_OUT_W + 2; x++, pos_q16 += step_q16) {
                    uint32_t i0 = pos_q16 >> 16;
                    float fr = (float)(pos_q16 & 0xffffu) * inv_65536;
                    raw_px[x] = lb[i0] + fr * (lb[i0 + 1u] - lb[i0]);
                }
            } else {
                float fpos = fpos0;
                for (int x = -2; x < CVBS_OUT_W + 2; x++, fpos += c->px_step) {
                    float fp0 = fpos;
                    if (fp0 < 0.0f) fp0 = 0.0f; else if (fp0 > lb_max_f) fp0 = lb_max_f;
                    int i0 = (int)fp0;
                    raw_px[x] = lb[i0] + (fp0 - (float)i0) * (lb[i0 + 1] - lb[i0]);
                }
            }

            const float inv_vs = c->inv_video_span;
            const float lo_re0 = lo_re;
            const float lo_im0 = lo_im;
            const float lo_re0_v = lo_re0 * v_sign_f;
            const float lo_im0_v = lo_im0 * v_sign_f;
            const float *__restrict__ const lc = s_lo_cos;
            const float *__restrict__ const ls = s_lo_sin;
            /* Explicit 4-wide AArch64 NEON 1D/2D adaptive comb + quadrature chroma demodulator */
            if (is_quality) {
                float *__restrict__ const cr_buf = ws->comb_raw[cslot];
                float *__restrict__ const cy_buf = ws->comb_y1d[cslot];
                if (can_comb2d) {
                    /* Balanced vertical luma gate (0.035..0.15 -> 0.88..0.0): tight 0.88 static 2D
                     * comb suppresses residual 3.58/4.43 MHz dot-crawl on flat neutral areas while
                     * preserving full strip-seam match (>32 dB) and dropping to 0.0 on sharp edges! */
                    const float inv_115 = 0.88f / 0.115f;
#if CVBS_HAS_NEON
                    const float32x4_t v_hp1    = vdupq_n_f32(hp_1);
                    const float32x4_t v_hpf    = vdupq_n_f32(hp_f);
                    const float32x4_t v_half   = vdupq_n_f32(0.5f);
                    const float32x4_t v_ba     = vdupq_n_f32(ba);
                    const float32x4_t v_inv_vs = vdupq_n_f32(inv_vs);
                    const float32x4_t v_015    = vdupq_n_f32(0.15f);
                    const float32x4_t v_inv115 = vdupq_n_f32(inv_115);
                    const float32x4_t v_zero   = vdupq_n_f32(0.0f);
                    const float32x4_t v_088    = vdupq_n_f32(0.88f);
                    const float32x4_t v_re     = vdupq_n_f32(lo_re0);
                    const float32x4_t v_im     = vdupq_n_f32(lo_im0);
                    const float32x4_t v_rev    = vdupq_n_f32(lo_re0_v);
                    const float32x4_t v_imv    = vdupq_n_f32(lo_im0_v);
                    for (int x = 0; x < CVBS_OUT_W; x += 4) {
                        float32x4_t raw    = vld1q_f32(raw_px + x);
                        float32x4_t rp     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x - hp_i)), v_hpf, vld1q_f32(raw_px + x - hp_i - 1));
                        float32x4_t rn     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x + hp_i)), v_hpf, vld1q_f32(raw_px + x + hp_i + 1));
                        float32x4_t avg_pn = vmulq_f32(v_half, vaddq_f32(rp, rn));
                        float32x4_t y_1d   = vsubq_f32(vmulq_f32(v_half, vaddq_f32(raw, avg_pn)), v_ba);
                        float32x4_t c_diff = vsubq_f32(raw, avg_pn);
                        float32x4_t raw_nb = vsubq_f32(raw, v_ba);
                        float32x4_t prev_r = vld1q_f32(cr_buf + x);
                        float32x4_t prev_y = vld1q_f32(cy_buf + x);
                        vst1q_f32(cr_buf + x, raw_nb);
                        vst1q_f32(cy_buf + x, y_1d);

                        float32x4_t dv  = vmulq_f32(vabdq_f32(y_1d, prev_y), v_inv_vs);
                        float32x4_t w2d = vminq_f32(vmaxq_f32(vmulq_f32(vsubq_f32(v_015, dv), v_inv115), v_zero), v_088);
                        float32x4_t y_2d = vmulq_f32(v_half, vaddq_f32(raw_nb, prev_r));
                        float32x4_t c_2d = vsubq_f32(raw_nb, prev_r);
                        y_1d   = vfmaq_f32(y_1d,   w2d, vsubq_f32(y_2d, y_1d));
                        c_diff = vfmaq_f32(c_diff, w2d, vsubq_f32(c_2d, c_diff));

                        float32x4_t cx = vld1q_f32(lc + x);
                        float32x4_t sx = vld1q_f32(ls + x);
                        vst1q_f32(y_arr + x, vmulq_f32(y_1d, v_inv_vs));
                        vst1q_f32(u_raw + x, vmulq_f32(c_diff, vfmaq_f32(vmulq_f32(v_re, cx),  v_im, sx)));
                        vst1q_f32(v_raw + x, vmulq_f32(c_diff, vfmsq_f32(vmulq_f32(v_imv, cx), v_rev, sx)));
                    }
#else
                    for (int x = 0; x < CVBS_OUT_W; x++) {
                        float raw    = raw_px[x];
                        float rp     = hp_1 * raw_px[x - hp_i] + hp_f * raw_px[x - hp_i - 1];
                        float rn     = hp_1 * raw_px[x + hp_i] + hp_f * raw_px[x + hp_i + 1];
                        float avg_pn = 0.5f * (rp + rn);
                        float y_1d   = 0.5f * (raw + avg_pn) - ba;
                        float c_diff = raw - avg_pn;
                        float raw_nb = raw - ba;
                        float prev_r = cr_buf[x];
                        float prev_y = cy_buf[x];
                        cr_buf[x]    = raw_nb;
                        cy_buf[x]    = y_1d;

                        float dv = (y_1d - prev_y) * inv_vs;
                        if (dv < 0.0f) dv = -dv;
                        float w2d = (dv <= 0.035f) ? 0.88f : ((dv < 0.15f) ? ((0.15f - dv) * inv_115) : 0.0f);
                        float y_2d = 0.5f * (raw_nb + prev_r);
                        float c_2d = raw_nb - prev_r;
                        y_1d   += w2d * (y_2d - y_1d);
                        c_diff += w2d * (c_2d - c_diff);

                        float cx = lc[x], sx = ls[x];
                        y_arr[x] = y_1d * inv_vs;
                        u_raw[x] = c_diff * (lo_re0   * cx + lo_im0   * sx);
                        v_raw[x] = c_diff * (lo_im0_v * cx - lo_re0_v * sx);
                    }
#endif
                } else {
#if CVBS_HAS_NEON
                    const float32x4_t v_hp1    = vdupq_n_f32(hp_1);
                    const float32x4_t v_hpf    = vdupq_n_f32(hp_f);
                    const float32x4_t v_half   = vdupq_n_f32(0.5f);
                    const float32x4_t v_ba     = vdupq_n_f32(ba);
                    const float32x4_t v_inv_vs = vdupq_n_f32(inv_vs);
                    const float32x4_t v_re     = vdupq_n_f32(lo_re0);
                    const float32x4_t v_im     = vdupq_n_f32(lo_im0);
                    const float32x4_t v_rev    = vdupq_n_f32(lo_re0_v);
                    const float32x4_t v_imv    = vdupq_n_f32(lo_im0_v);
                    for (int x = 0; x < CVBS_OUT_W; x += 4) {
                        float32x4_t raw    = vld1q_f32(raw_px + x);
                        float32x4_t rp     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x - hp_i)), v_hpf, vld1q_f32(raw_px + x - hp_i - 1));
                        float32x4_t rn     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x + hp_i)), v_hpf, vld1q_f32(raw_px + x + hp_i + 1));
                        float32x4_t avg_pn = vmulq_f32(v_half, vaddq_f32(rp, rn));
                        float32x4_t y_1d   = vsubq_f32(vmulq_f32(v_half, vaddq_f32(raw, avg_pn)), v_ba);
                        float32x4_t c_diff = vsubq_f32(raw, avg_pn);
                        vst1q_f32(cr_buf + x, vsubq_f32(raw, v_ba));
                        vst1q_f32(cy_buf + x, y_1d);
                        float32x4_t cx = vld1q_f32(lc + x);
                        float32x4_t sx = vld1q_f32(ls + x);
                        vst1q_f32(y_arr + x, vmulq_f32(y_1d, v_inv_vs));
                        vst1q_f32(u_raw + x, vmulq_f32(c_diff, vfmaq_f32(vmulq_f32(v_re, cx),  v_im, sx)));
                        vst1q_f32(v_raw + x, vmulq_f32(c_diff, vfmsq_f32(vmulq_f32(v_imv, cx), v_rev, sx)));
                    }
#else
                    for (int x = 0; x < CVBS_OUT_W; x++) {
                        float raw    = raw_px[x];
                        float rp     = hp_1 * raw_px[x - hp_i] + hp_f * raw_px[x - hp_i - 1];
                        float rn     = hp_1 * raw_px[x + hp_i] + hp_f * raw_px[x + hp_i + 1];
                        float avg_pn = 0.5f * (rp + rn);
                        float y_1d   = 0.5f * (raw + avg_pn) - ba;
                        float c_diff = raw - avg_pn;
                        cr_buf[x]    = raw - ba;
                        cy_buf[x]    = y_1d;
                        float cx = lc[x], sx = ls[x];
                        y_arr[x]     = y_1d * inv_vs;
                        u_raw[x]     = c_diff * (lo_re0   * cx + lo_im0   * sx);
                        v_raw[x]     = c_diff * (lo_im0_v * cx - lo_re0_v * sx);
                    }
#endif
                }
                comb_y[cslot]  = y;
                comb_te[cslot] = edge_t;
            } else {
#if CVBS_HAS_NEON
                const float32x4_t v_hp1    = vdupq_n_f32(hp_1);
                const float32x4_t v_hpf    = vdupq_n_f32(hp_f);
                const float32x4_t v_half   = vdupq_n_f32(0.5f);
                const float32x4_t v_ba     = vdupq_n_f32(ba);
                const float32x4_t v_inv_vs = vdupq_n_f32(inv_vs);
                const float32x4_t v_re     = vdupq_n_f32(lo_re0);
                const float32x4_t v_im     = vdupq_n_f32(lo_im0);
                const float32x4_t v_rev    = vdupq_n_f32(lo_re0_v);
                const float32x4_t v_imv    = vdupq_n_f32(lo_im0_v);
                for (int x = 0; x < CVBS_OUT_W; x += 4) {
                    float32x4_t raw    = vld1q_f32(raw_px + x);
                    float32x4_t rp     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x - hp_i)), v_hpf, vld1q_f32(raw_px + x - hp_i - 1));
                    float32x4_t rn     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x + hp_i)), v_hpf, vld1q_f32(raw_px + x + hp_i + 1));
                    float32x4_t avg_pn = vmulq_f32(v_half, vaddq_f32(rp, rn));
                    float32x4_t y_1d   = vsubq_f32(vmulq_f32(v_half, vaddq_f32(raw, avg_pn)), v_ba);
                    float32x4_t c_diff = vsubq_f32(raw, avg_pn);
                    float32x4_t cx = vld1q_f32(lc + x);
                    float32x4_t sx = vld1q_f32(ls + x);
                    vst1q_f32(y_arr + x, vmulq_f32(y_1d, v_inv_vs));
                    vst1q_f32(u_raw + x, vmulq_f32(c_diff, vfmaq_f32(vmulq_f32(v_re, cx),  v_im, sx)));
                    vst1q_f32(v_raw + x, vmulq_f32(c_diff, vfmsq_f32(vmulq_f32(v_imv, cx), v_rev, sx)));
                }
#else
                for (int x = 0; x < CVBS_OUT_W; x++) {
                    float raw    = raw_px[x];
                    float rp     = hp_1 * raw_px[x - hp_i] + hp_f * raw_px[x - hp_i - 1];
                    float rn     = hp_1 * raw_px[x + hp_i] + hp_f * raw_px[x + hp_i + 1];
                    float avg_pn = 0.5f * (rp + rn);
                    float y_1d   = 0.5f * (raw + avg_pn) - ba;
                    float c_diff = raw - avg_pn;
                    float cx = lc[x], sx = ls[x];
                    y_arr[x]     = y_1d * inv_vs;
                    u_raw[x]     = c_diff * (lo_re0   * cx + lo_im0   * sx);
                    v_raw[x]     = c_diff * (lo_im0_v * cx - lo_re0_v * sx);
                }
#endif
            }

            u_pad[0] = u_pad[1] = u_pad[2] = u_raw[0];
            v_pad[0] = v_pad[1] = v_pad[2] = v_raw[0];
            for (int e = 0; e < 9; e++) {
                u_raw[CVBS_OUT_W + e] = u_raw[CVBS_OUT_W - 1];
                v_raw[CVBS_OUT_W + e] = v_raw[CVBS_OUT_W - 1];
            }
            const float inv7 = 1.0f / 7.0f;
            const int use_pal_comb = (is_pal && pal_pv) ? 1 : 0;
            float *__restrict__ const pu = ws->pal_prev_u;
            float *__restrict__ const pv = ws->pal_prev_v;

            if (is_quality) {
                /* 8-wide NEON 5-tap Gaussian [1,3,4,3,1]/12 chroma LPF + PAL delay comb +
                 * ADV7280-style High-Luma White Desaturation (eliminates bright-source green halo!) */
                const float inv12 = 1.0f / 12.0f;
                const float *const ug = u_pad + 1; /* ug[x] = u_raw[x-2], ug[x+2] = u_raw[x] */
                const float *const vg = v_pad + 1;
                if (is_warmup) {
                    if (is_pal) {
#if CVBS_HAS_NEON
                        const float32x4_t v_inv12 = vdupq_n_f32(inv12);
                        float32x4_t u0 = vld1q_f32(ug),     u1 = vld1q_f32(ug + 4);
                        float32x4_t v0 = vld1q_f32(vg),     v1 = vld1q_f32(vg + 4);
                        for (int x = 0; x < CVBS_OUT_W; x += 8) {
                            float32x4_t u2 = vld1q_f32(ug + x + 8);
                            float32x4_t v2 = vld1q_f32(vg + x + 8);
                            vst1q_f32(pu + x,     neon_gauss5_f32(u0, u1, v_inv12));
                            vst1q_f32(pu + x + 4, neon_gauss5_f32(u1, u2, v_inv12));
                            vst1q_f32(pv + x,     neon_gauss5_f32(v0, v1, v_inv12));
                            vst1q_f32(pv + x + 4, neon_gauss5_f32(v1, v2, v_inv12));
                            u0 = u2; u1 = vld1q_f32(ug + x + 12);
                            v0 = v2; v1 = vld1q_f32(vg + x + 12);
                        }
#else
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            pu[x] = (ug[x] + 3.0f * ug[x + 1] + 4.0f * ug[x + 2] + 3.0f * ug[x + 3] + ug[x + 4]) * inv12;
                            pv[x] = (vg[x] + 3.0f * vg[x + 1] + 4.0f * vg[x + 2] + 3.0f * vg[x + 3] + vg[x + 4]) * inv12;
                        }
#endif
                    }
                } else {
                    uint8_t *__restrict__ const py  = &s_pp_y[y][PP_PAD];
                    uint8_t *__restrict__ const pu8 = &s_pp_u[y][PP_PAD];
                    uint8_t *__restrict__ const pv8 = &s_pp_v[y][PP_PAD];
#if CVBS_HAS_NEON
                    const float32x4_t v_inv12 = vdupq_n_f32(inv12);
                    const float32x4_t v_half  = vdupq_n_f32(0.5f);
                    const float32x4_t v_255   = vdupq_n_f32(255.0f);
                    const float32x4_t v_128   = vdupq_n_f32(128.0f);
                    const float32x4_t v_ku    = vdupq_n_f32(290.70f);
                    const float32x4_t v_kv    = vdupq_n_f32(206.00f);
                    /* Gamut-exact High-Luma White Desaturation: preserves 100% pure Yellow (Y=0.886),
                     * smoothly rolls chroma to 0 across Y=0.92..1.04 + gentle shadow desat < 0.04! */
                    const float32x4_t v_hi_top = vdupq_n_f32(1.04f);
                    const float32x4_t v_hi_inv = vdupq_n_f32(1.0f / 0.12f);
                    const float32x4_t v_lo_inv = vdupq_n_f32(1.0f / 0.04f);
                    const float32x4_t v_zero   = vdupq_n_f32(0.0f);
                    const float32x4_t v_one    = vdupq_n_f32(1.0f);
                    float32x4_t u0 = vld1q_f32(ug), u1 = vld1q_f32(ug + 4);
                    float32x4_t v0 = vld1q_f32(vg), v1 = vld1q_f32(vg + 4);
                    if (use_pal_comb) {
                        for (int x = 0; x < CVBS_OUT_W; x += 8) {
                            float32x4_t u2 = vld1q_f32(ug + x + 8);
                            float32x4_t v2 = vld1q_f32(vg + x + 8);
                            float32x4_t uf0 = neon_gauss5_f32(u0, u1, v_inv12);
                            float32x4_t uf1 = neon_gauss5_f32(u1, u2, v_inv12);
                            float32x4_t vf0 = neon_gauss5_f32(v0, v1, v_inv12);
                            float32x4_t vf1 = neon_gauss5_f32(v1, v2, v_inv12);
                            float32x4_t uo0 = vmulq_f32(v_half, vaddq_f32(uf0, vld1q_f32(pu + x)));
                            float32x4_t uo1 = vmulq_f32(v_half, vaddq_f32(uf1, vld1q_f32(pu + x + 4)));
                            float32x4_t vo0 = vmulq_f32(v_half, vaddq_f32(vf0, vld1q_f32(pv + x)));
                            float32x4_t vo1 = vmulq_f32(v_half, vaddq_f32(vf1, vld1q_f32(pv + x + 4)));
                            vst1q_f32(pu + x, uf0); vst1q_f32(pu + x + 4, uf1);
                            vst1q_f32(pv + x, vf0); vst1q_f32(pv + x + 4, vf1);
                            float32x4_t yv0 = vld1q_f32(y_arr + x);
                            float32x4_t yv1 = vld1q_f32(y_arr + x + 4);
                            float32x4_t s0 = vminq_f32(vminq_f32(vmaxq_f32(vmulq_f32(vsubq_f32(v_hi_top, yv0), v_hi_inv), v_zero),
                                                                 vmaxq_f32(vmulq_f32(yv0, v_lo_inv), v_zero)), v_one);
                            float32x4_t s1 = vminq_f32(vminq_f32(vmaxq_f32(vmulq_f32(vsubq_f32(v_hi_top, yv1), v_hi_inv), v_zero),
                                                                 vmaxq_f32(vmulq_f32(yv1, v_lo_inv), v_zero)), v_one);
                            uo0 = vmulq_f32(uo0, s0); uo1 = vmulq_f32(uo1, s1);
                            vo0 = vmulq_f32(vo0, s0); vo1 = vmulq_f32(vo1, s1);
                            vst1_u8(py  + x, neon_f32x8_to_u8(vmulq_f32(yv0, v_255), vmulq_f32(yv1, v_255)));
                            vst1_u8(pu8 + x, neon_f32x8_to_u8(vfmaq_f32(v_128, uo0, v_ku), vfmaq_f32(v_128, uo1, v_ku)));
                            vst1_u8(pv8 + x, neon_f32x8_to_u8(vfmaq_f32(v_128, vo0, v_kv), vfmaq_f32(v_128, vo1, v_kv)));
                            u0 = u2; u1 = vld1q_f32(ug + x + 12);
                            v0 = v2; v1 = vld1q_f32(vg + x + 12);
                        }
                    } else {
                        for (int x = 0; x < CVBS_OUT_W; x += 8) {
                            float32x4_t u2 = vld1q_f32(ug + x + 8);
                            float32x4_t v2 = vld1q_f32(vg + x + 8);
                            float32x4_t uf0 = neon_gauss5_f32(u0, u1, v_inv12);
                            float32x4_t uf1 = neon_gauss5_f32(u1, u2, v_inv12);
                            float32x4_t vf0 = neon_gauss5_f32(v0, v1, v_inv12);
                            float32x4_t vf1 = neon_gauss5_f32(v1, v2, v_inv12);
                            if (is_pal) {
                                vst1q_f32(pu + x, uf0); vst1q_f32(pu + x + 4, uf1);
                                vst1q_f32(pv + x, vf0); vst1q_f32(pv + x + 4, vf1);
                            }
                            float32x4_t yv0 = vld1q_f32(y_arr + x);
                            float32x4_t yv1 = vld1q_f32(y_arr + x + 4);
                            float32x4_t s0 = vminq_f32(vminq_f32(vmaxq_f32(vmulq_f32(vsubq_f32(v_hi_top, yv0), v_hi_inv), v_zero),
                                                                 vmaxq_f32(vmulq_f32(yv0, v_lo_inv), v_zero)), v_one);
                            float32x4_t s1 = vminq_f32(vminq_f32(vmaxq_f32(vmulq_f32(vsubq_f32(v_hi_top, yv1), v_hi_inv), v_zero),
                                                                 vmaxq_f32(vmulq_f32(yv1, v_lo_inv), v_zero)), v_one);
                            uf0 = vmulq_f32(uf0, s0); uf1 = vmulq_f32(uf1, s1);
                            vf0 = vmulq_f32(vf0, s0); vf1 = vmulq_f32(vf1, s1);
                            vst1_u8(py  + x, neon_f32x8_to_u8(vmulq_f32(yv0, v_255), vmulq_f32(yv1, v_255)));
                            vst1_u8(pu8 + x, neon_f32x8_to_u8(vfmaq_f32(v_128, uf0, v_ku), vfmaq_f32(v_128, uf1, v_ku)));
                            vst1_u8(pv8 + x, neon_f32x8_to_u8(vfmaq_f32(v_128, vf0, v_kv), vfmaq_f32(v_128, vf1, v_kv)));
                            u0 = u2; u1 = vld1q_f32(ug + x + 12);
                            v0 = v2; v1 = vld1q_f32(vg + x + 12);
                        }
                    }
#else
                    if (use_pal_comb) {
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            float uf = (ug[x] + 3.0f * ug[x + 1] + 4.0f * ug[x + 2] + 3.0f * ug[x + 3] + ug[x + 4]) * inv12;
                            float vf = (vg[x] + 3.0f * vg[x + 1] + 4.0f * vg[x + 2] + 3.0f * vg[x + 3] + vg[x + 4]) * inv12;
                            float uo = 0.5f * (uf + pu[x]);
                            float vo = 0.5f * (vf + pv[x]);
                            pu[x] = uf; pv[x] = vf;
                            float yv = y_arr[x];
                            float s_hi = (1.04f - yv) * (1.0f / 0.12f);
                            if (s_hi < 0.0f) s_hi = 0.0f; else if (s_hi > 1.0f) s_hi = 1.0f;
                            float s_lo = yv * (1.0f / 0.04f);
                            if (s_lo < 0.0f) s_lo = 0.0f; else if (s_lo > 1.0f) s_lo = 1.0f;
                            float sat = (s_hi < s_lo) ? s_hi : s_lo;
                            float fy = yv * 255.0f;
                            float fu = 128.0f + uo * sat * 290.70f;
                            float fv = 128.0f + vo * sat * 206.00f;
                            if (fy < 0.0f) fy = 0.0f; else if (fy > 255.0f) fy = 255.0f;
                            if (fu < 0.0f) fu = 0.0f; else if (fu > 255.0f) fu = 255.0f;
                            if (fv < 0.0f) fv = 0.0f; else if (fv > 255.0f) fv = 255.0f;
                            py[x] = (uint8_t)(int)(fy + 0.5f);
                            pu8[x] = (uint8_t)(int)(fu + 0.5f);
                            pv8[x] = (uint8_t)(int)(fv + 0.5f);
                        }
                    } else {
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            float uf = (ug[x] + 3.0f * ug[x + 1] + 4.0f * ug[x + 2] + 3.0f * ug[x + 3] + ug[x + 4]) * inv12;
                            float vf = (vg[x] + 3.0f * vg[x + 1] + 4.0f * vg[x + 2] + 3.0f * vg[x + 3] + vg[x + 4]) * inv12;
                            if (is_pal) { pu[x] = uf; pv[x] = vf; }
                            float yv = y_arr[x];
                            float s_hi = (1.04f - yv) * (1.0f / 0.12f);
                            if (s_hi < 0.0f) s_hi = 0.0f; else if (s_hi > 1.0f) s_hi = 1.0f;
                            float s_lo = yv * (1.0f / 0.04f);
                            if (s_lo < 0.0f) s_lo = 0.0f; else if (s_lo > 1.0f) s_lo = 1.0f;
                            float sat = (s_hi < s_lo) ? s_hi : s_lo;
                            float fy = yv * 255.0f;
                            float fu = 128.0f + uf * sat * 290.70f;
                            float fv = 128.0f + vf * sat * 206.00f;
                            if (fy < 0.0f) fy = 0.0f; else if (fy > 255.0f) fy = 255.0f;
                            if (fu < 0.0f) fu = 0.0f; else if (fu > 255.0f) fu = 255.0f;
                            if (fv < 0.0f) fv = 0.0f; else if (fv > 255.0f) fv = 255.0f;
                            py[x] = (uint8_t)(int)(fy + 0.5f);
                            pu8[x] = (uint8_t)(int)(fu + 0.5f);
                            pv8[x] = (uint8_t)(int)(fv + 0.5f);
                        }
                    }
#endif
                }
            } else {
#if CVBS_HAS_NEON
                const float32x4_t v_inv7  = vdupq_n_f32(inv7);
                const float32x4_t v_half  = vdupq_n_f32(0.5f);
                const float32x4_t v_255   = vdupq_n_f32(255.0f);
                const float32x4_t v_krv   = vdupq_n_f32(290.70f);
                const float32x4_t v_kgu   = vdupq_n_f32(100.725f);
                const float32x4_t v_kgv   = vdupq_n_f32(148.155f);
                const float32x4_t v_kbu   = vdupq_n_f32(518.16f);
                const uint8x8_t   v_a8    = vdup_n_u8(255);
                float32x4_t u0 = vld1q_f32(u_pad), u1 = vld1q_f32(u_pad + 4);
                float32x4_t v0 = vld1q_f32(v_pad), v1 = vld1q_f32(v_pad + 4);
                for (int x = 0; x < CVBS_OUT_W; x += 8) {
                    float32x4_t u2 = vld1q_f32(u_pad + x + 8),  u3 = vld1q_f32(u_pad + x + 12);
                    float32x4_t v2 = vld1q_f32(v_pad + x + 8),  v3 = vld1q_f32(v_pad + x + 12);
                    float32x4_t uf0 = neon_box7_f32(u0, u1, u2, v_inv7);
                    float32x4_t uf1 = neon_box7_f32(u1, u2, u3, v_inv7);
                    float32x4_t vf0 = neon_box7_f32(v0, v1, v2, v_inv7);
                    float32x4_t vf1 = neon_box7_f32(v1, v2, v3, v_inv7);
                    float32x4_t uo0 = uf0, uo1 = uf1, vo0 = vf0, vo1 = vf1;
                    if (is_pal) {
                        if (use_pal_comb) {
                            uo0 = vmulq_f32(v_half, vaddq_f32(uf0, vld1q_f32(pu + x)));
                            uo1 = vmulq_f32(v_half, vaddq_f32(uf1, vld1q_f32(pu + x + 4)));
                            vo0 = vmulq_f32(v_half, vaddq_f32(vf0, vld1q_f32(pv + x)));
                            vo1 = vmulq_f32(v_half, vaddq_f32(vf1, vld1q_f32(pv + x + 4)));
                        }
                        vst1q_f32(pu + x, uf0); vst1q_f32(pu + x + 4, uf1);
                        vst1q_f32(pv + x, vf0); vst1q_f32(pv + x + 4, vf1);
                    }
                    if (!is_warmup) {
                        float32x4_t y0 = vmulq_f32(vld1q_f32(y_arr + x),     v_255);
                        float32x4_t y1 = vmulq_f32(vld1q_f32(y_arr + x + 4), v_255);
                        uint8x8x4_t bgra;
                        bgra.val[0] = neon_f32x8_to_u8(vfmaq_f32(y0, uo0, v_kbu), vfmaq_f32(y1, uo1, v_kbu));
                        bgra.val[1] = neon_f32x8_to_u8(vfmsq_f32(vfmsq_f32(y0, uo0, v_kgu), vo0, v_kgv),
                                                       vfmsq_f32(vfmsq_f32(y1, uo1, v_kgu), vo1, v_kgv));
                        bgra.val[2] = neon_f32x8_to_u8(vfmaq_f32(y0, vo0, v_krv), vfmaq_f32(y1, vo1, v_krv));
                        bgra.val[3] = v_a8;
                        vst4_u8((uint8_t *)&row[x], bgra);
                    }
                    u0 = u2; u1 = u3; v0 = v2; v1 = v3;
                }
#else
                for (int x = 0; x < CVBS_OUT_W; x++) {
                    float uf = (u_pad[x] + u_pad[x + 1] + u_pad[x + 2] + u_pad[x + 3] + u_pad[x + 4] + u_pad[x + 5] + u_pad[x + 6]) * inv7;
                    float vf = (v_pad[x] + v_pad[x + 1] + v_pad[x + 2] + v_pad[x + 3] + v_pad[x + 4] + v_pad[x + 5] + v_pad[x + 6]) * inv7;
                    if (is_pal) {
                        float u_out = use_pal_comb ? (0.5f * (uf + pu[x])) : uf;
                        float v_out = use_pal_comb ? (0.5f * (vf + pv[x])) : vf;
                        pu[x] = uf;
                        pv[x] = vf;
                        uf = u_out;
                        vf = v_out;
                    }
                    if (!is_warmup) {
                        float yv = y_arr[x] * 255.0f;
                        float r = yv + 290.70f * vf;
                        float g = yv - 100.725f * uf - 148.155f * vf;
                        float b = yv + 518.16f * uf;
                        row[x] = 0xff000000u |
                                 ((uint32_t)clamp_u8(r) << 16) |
                                 ((uint32_t)clamp_u8(g) << 8)  |
                                 (uint32_t)clamp_u8(b);
                    }
                }
#endif
            }
            if (is_pal) pal_pv = 1;
            if (!is_warmup) clr_cnt++;
        } else if (!is_warmup) {
            pal_pv = 0;
            const int direct_luma = (c->fs < 10000000.0f) ? 1 : 0;
            if (is_fast_bw && direct_luma && f_act0_rel >= 0.0f &&
                f_act0_rel + (float)CVBS_OUT_W * c->px_step < lb_max_f) {
                /* Ultra-fast Q16 fixed-point + NEON grayscale pack for 7.68 MSPS FAST B/W */
                uint32_t pos_q16 = (uint32_t)(f_act0_rel * 65536.0f);
                const uint32_t step_q16 = (uint32_t)(c->px_step * 65536.0f + 0.5f);
                const float inv_65536 = 1.0f / 65536.0f;
                const float bw_scale = c->y_scale * (255.0f / 247.0f);
                const float bw_off   = (-ba * c->y_scale - 4.0f) * (255.0f / 247.0f);
#if CVBS_HAS_NEON
                const uint8x8_t v_a8 = vdup_n_u8(255);
                const float32x4_t v_sc = vdupq_n_f32(bw_scale);
                const float32x4_t v_of = vdupq_n_f32(bw_off);
                float tmp8[8] __attribute__((aligned(16)));
                for (int x = 0; x < CVBS_OUT_W; x += 8) {
                    for (int k = 0; k < 8; k++, pos_q16 += step_q16) {
                        uint32_t i0 = pos_q16 >> 16;
                        float fr = (float)(pos_q16 & 0xffffu) * inv_65536;
                        tmp8[k] = lb[i0] + fr * (lb[i0 + 1u] - lb[i0]);
                    }
                    uint8x8_t g8 = neon_f32x8_to_u8(vfmaq_f32(v_of, vld1q_f32(tmp8),     v_sc),
                                                    vfmaq_f32(v_of, vld1q_f32(tmp8 + 4), v_sc));
                    uint8x8x4_t bgra;
                    bgra.val[0] = g8; bgra.val[1] = g8; bgra.val[2] = g8; bgra.val[3] = v_a8;
                    vst4_u8((uint8_t *)&row[x], bgra);
                }
#else
                for (int x = 0; x < CVBS_OUT_W; x++, pos_q16 += step_q16) {
                    uint32_t i0 = pos_q16 >> 16;
                    float fr = (float)(pos_q16 & 0xffffu) * inv_65536;
                    float raw = lb[i0] + fr * (lb[i0 + 1u] - lb[i0]);
                    uint8_t g8 = clamp_u8(raw * bw_scale + bw_off);
                    row[x] = 0xff000000u | ((uint32_t)g8 << 16) | ((uint32_t)g8 << 8) | (uint32_t)g8;
                }
#endif
            } else {
                float fpos = f_act0_rel;
                uint8_t *__restrict__ const py  = is_quality ? &s_pp_y[y][PP_PAD] : (uint8_t *)0;
                uint8_t *__restrict__ const pu8 = is_quality ? &s_pp_u[y][PP_PAD] : (uint8_t *)0;
                uint8_t *__restrict__ const pv8 = is_quality ? &s_pp_v[y][PP_PAD] : (uint8_t *)0;
                for (int x = 0; x < CVBS_OUT_W; x++, fpos += c->px_step) {
                    float fp0 = fpos;
                    if (fp0 < 2.0f) fp0 = 2.0f; else if (fp0 > lb_max_f - 2.0f) fp0 = lb_max_f - 2.0f;
                    int i0 = (int)fp0;
                    float raw = lb[i0] + (fp0 - (float)i0) * (lb[i0 + 1] - lb[i0]);
                    float luma;
                    if (direct_luma) {
                        luma = raw - ba;
                    } else {
                        float fp = fp0 - c->sc_half_f;
                        if (fp < 0.0f) fp = 0.0f; else if (fp > lb_max_f) fp = lb_max_f;
                        int ip = (int)fp;
                        float rp = lb[ip] + (fp - (float)ip) * (lb[ip + 1] - lb[ip]);

                        float fn = fp0 + c->sc_half_f;
                        if (fn < 0.0f) fn = 0.0f; else if (fn > lb_max_f) fn = lb_max_f;
                        int in_ = (int)fn;
                        float rn = lb[in_] + (fn - (float)in_) * (lb[in_ + 1] - lb[in_]);
                        luma = 0.5f * raw + 0.25f * (rp + rn) - ba;
                    }
                    float y_val = luma * c->y_scale;
                    if (is_fast_bw) y_val = (y_val - 4.0f) * (255.0f / 247.0f);
                    uint8_t g8 = clamp_u8(y_val);
                    if (is_quality) {
                        py[x] = g8; pu8[x] = 128u; pv8[x] = 128u;
                    } else {
                        row[x] = 0xff000000u | ((uint32_t)g8 << 16) | ((uint32_t)g8 << 8) | (uint32_t)g8;
                    }
                }
            }
        }
        if (!is_warmup) c->row_written[y] = 1u;
    }
    c->slice_clr[slice_id & 3] += clr_cnt;
}

/* 3-core parallel per-line edge snap + sync/blank measurement + raw color burst demodulator!
 * Eliminates the redundant second duty scan AND fuses edge snap + 320-line burst extraction into
 * ONE multi-core pass (~3.5x faster on E3T Quad Cortex-A55). */
typedef struct {
    const int8_t *bb;
    uint32_t      count;
    int           sign, do_burst;
    int           e_win, e_box, st0, st1, bp0, bp1, cb_off0, cb_off1;
    float         e_inv, e_maxd, sync_thr, span;
    float         c_stp, s_stp;
    double        t0, L_exact, w_sc_d;
    const float  *duty;
    float        *t_edge;
    float        *blank_avg;
    float        *line_sh;
    uint8_t      *line_locked;
    float        *b_re_raw;
    float        *b_im_raw;
    uint8_t      *b_has;
} tbc_analyze_ctx_t;

static void tbc_analyze_slice(int m0, int m1, int slice_id, void *vctx)
{
    (void)slice_id;
    const tbc_analyze_ctx_t *c = (const tbc_analyze_ctx_t *)vctx;
    const int8_t *bb = c->bb;
    const int count_i = (int)c->count;
    const int sign = c->sign;
    const int e_win = c->e_win, e_box = c->e_box;
    const float e_inv = c->e_inv, e_maxd = c->e_maxd, sync_thr = c->sync_thr;
    const float sh_lo = c->span * 0.12f, sh_hi = c->span * 0.52f;
    const int st0 = c->st0, st1 = c->st1, bp0 = c->bp0, bp1 = c->bp1;
    const float inv_st = 1.0f / (float)(st1 - st0);
    const float inv_bp = 1.0f / (float)(bp1 - bp0);
    const int do_burst = c->do_burst;
    const int cb_off0 = c->cb_off0, cb_off1 = c->cb_off1;
    const float c_stp = c->c_stp, s_stp = c->s_stp;
    const double w_sc_d = c->w_sc_d;

    for (int m = m0; m < m1; m++) {
        double t_pred = c->t0 + (double)m * c->L_exact;
        int center = (int)(t_pred + 0.5);
        float dm = c->duty ? c->duty[m] : 0.0f;
        float best_edge = (float)t_pred;
        float best_dist = 1e9f;
        int found_edge = 0;

        if (dm < 0.28f && center >= (e_win + e_box + 2) && center + (e_win + e_box + 2) < count_i) {
            int p0 = center - e_win;
            int32_t acc8 = 0;
            for (int j = -e_box; j < e_box; j++) acc8 += (int)bb[p0 + j] * sign;
            float prev_b = (float)acc8 * e_inv;
            for (int k = -e_win + 1; k <= e_win; k++) {
                int p = center + k;
                acc8 += ((int)bb[p + e_box - 1] - (int)bb[p - e_box - 1]) * sign;
                float cur_b = (float)acc8 * e_inv;
                if (prev_b >= sync_thr && cur_b < sync_thr) {
                    float frac = (prev_b - sync_thr) / (prev_b - cur_b + 1e-6f);
                    float cand = (float)(p - 1) + frac - 0.5f;
                    float dist = cand - (float)t_pred;
                    if (dist < 0.0f) dist = -dist;
                    if (dist < best_dist && dist <= e_maxd) {
                        best_dist  = dist;
                        best_edge  = cand;
                        found_edge = 1;
                    }
                }
                prev_b = cur_b;
            }
        }

        int e0 = (int)(best_edge + 0.5f);
        if (e0 < 4) e0 = 4;
        if (e0 + bp1 + 4 >= count_i) e0 = count_i - bp1 - 5;

        int32_t ssum = 0, bsum = 0;
        for (int k = st0; k < st1; k++) ssum += (int)bb[e0 + k] * sign;
        for (int k = bp0; k < bp1; k++) bsum += (int)bb[e0 + k] * sign;
        float sa = (float)ssum * inv_st;
        float ba = (float)bsum * inv_bp;
        float sh = ba - sa;

        int ok = (found_edge && sh > sh_lo && sh < sh_hi) ? 1 : 0;
        c->t_edge[m]      = ok ? best_edge : (float)t_pred;
        c->line_locked[m] = (uint8_t)ok;
        c->blank_avg[m]   = ba;
        c->line_sh[m]     = sh;
        c->b_re_raw[m]    = 0.0f;
        c->b_im_raw[m]    = 0.0f;
        c->b_has[m]       = 0u;

        if (do_burst && ok && dm < 0.25f) {
            int i0 = (int)(best_edge + (float)cb_off0 + 0.5f);
            int i1 = (int)(best_edge + (float)cb_off1 + 0.5f);
            if (i0 >= 2 && i1 < count_i - 2 && i1 - i0 >= 10) {
                double ph0 = wrap_2pi_d(w_sc_d * (double)i0);
                float co = (float)fs_cos_d(ph0);
                float so = (float)fs_sin_d(ph0);
                float ac = 0.0f, as_ = 0.0f;
                for (int i = i0; i < i1; i++) {
                    float v = (float)((int)bb[i] * sign) - ba;
                    ac  += v * co;
                    as_ += v * so;
                    float nc = co * c_stp - so * s_stp;
                    so = co * s_stp + so * c_stp;
                    co = nc;
                }
                float inv_n = 2.0f / (float)(i1 - i0);
                c->b_re_raw[m] =  ac  * inv_n;
                c->b_im_raw[m] = -as_ * inv_n;
                c->b_has[m]    = 1u;
            }
        }
    }
}

/* Decode and render one phase-contiguous TBC segment (or sub-field active band [y_lo..y_hi))
 * with its OWN coherent color burst lock. Reuses seg->duty[] (0 redundant duty scans!) and
 * runs edge snap + burst demod in parallel across all cores! */
/* Line starting at sample ls touches the gap-fill hole (with 2 lines before / 1 after, see below) */
static inline int tbc_line_in_hole(const fm_cvbs_demod_t *d, double ls, double L)
{
    return (d->hole_e > d->hole_s &&
            ls + 2.05 * L > (double)d->hole_s && ls - 1.10 * L < (double)d->hole_e) ? 1 : 0;
}

static void tbc_render_segment_band(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                    int sign, int is_pal, float span, float sync_thr,
                                    const tbc_seg_t *seg, const float *opt_duty,
                                    int y_lo, int y_hi, int y_min_valid,
                                    uint8_t row_written[CVBS_OUT_H_MAX],
                                    uint32_t *io_locked, uint32_t *io_color_lines,
                                    int *io_color_ok, float *io_u_amp,
                                    float *out_frame_sync_h, float *out_frame_blank,
                                    double *io_ols_t0, double *io_ols_L,
                                    int min_locked_req, int *out_tail_break,
                                    int allow_flywheel)
{
    const float  fs      = (float)(d->sample_rate_hz ? d->sample_rate_hz : 15360000u);
    const double fs_d    = (double)fs;
    const float  us_to_s = fs * 1e-6f;
    const int field_lines  = is_pal ? 312 : 262;
    const int first_active = is_pal ? 23  : 20;
    const int active_h     = is_pal ? 288 : 240;

    const int n_lines = seg->n_lines;
    const double t0   = seg->t0;
    const double L_exact = seg->L_exact;
    if (n_lines <= 0 || n_lines > TBC_MAX_LINES) return;

    float t_edge[TBC_MAX_LINES];
    float blank_avg[TBC_MAX_LINES];
    float line_sh[TBC_MAX_LINES];
    uint8_t line_locked[TBC_MAX_LINES];
    float b_re[TBC_MAX_LINES];
    float b_im[TBC_MAX_LINES];
    uint8_t b_ok[TBC_MAX_LINES];
    float sh_sorted[TBC_MAX_LINES];
    int   n_sh_valid = 0;
    int   n_locked   = 0;

    const int max_bb_i = (int)count - 4;
    const double fsc_d  = is_pal ? 4433618.75 : 3579545.454545;
    const double w_sc_d = TWO_PI_D * fsc_d / fs_d;
    const float  c_stp  = (float)fs_cos_d(w_sc_d);
    const float  s_stp  = (float)fs_sin_d(w_sc_d);
    const int do_burst  = (d->enable_color && d->video_mode != CVBS_VMODE_FAST_BW && fs >= 10000000.0f) ? 1 : 0;

    tbc_analyze_ctx_t actx;
    actx.bb          = bb;
    actx.count       = count;
    actx.sign        = sign;
    actx.do_burst    = do_burst;
    actx.e_win       = (fs < 9000000.0f) ? 8 : ((fs < 12000000.0f) ? 11 : 15);
    actx.e_box       = (fs < 12000000.0f) ? 2 : 4;
    actx.e_inv       = (fs < 12000000.0f) ? 0.25f : 0.125f;
    actx.e_maxd      = (float)actx.e_win - 1.5f;
    actx.st0         = (int)(0.9f * us_to_s);
    actx.st1         = (int)(3.8f * us_to_s);
    actx.bp0         = (int)(5.2f * us_to_s);
    actx.bp1         = (int)(8.6f * us_to_s);
    actx.cb_off0     = (int)(5.3f * us_to_s);
    actx.cb_off1     = (int)(7.8f * us_to_s);
    actx.sync_thr    = sync_thr;
    actx.span        = span;
    actx.c_stp       = c_stp;
    actx.s_stp       = s_stp;
    actx.t0          = t0;
    actx.L_exact     = L_exact;
    actx.w_sc_d      = w_sc_d;
    actx.duty        = opt_duty;
    actx.t_edge      = t_edge;
    actx.blank_avg   = blank_avg;
    actx.line_sh     = line_sh;
    actx.line_locked = line_locked;
    actx.b_re_raw    = b_re;
    actx.b_im_raw    = b_im;
    actx.b_has       = b_ok;

    CPROF_BEGIN(cp_an);
    if (d->parfor && n_lines >= 36) {
        d->parfor(n_lines, tbc_analyze_slice, &actx);
    } else {
        tbc_analyze_slice(0, n_lines, 0, &actx);
    }
    CPROF_END(cp_an, 0);

    /* Gap-fill hole (no RF data): those lines neither lock nor render, so the rows are left to the
     * concealment. Also the two lines before it (the 2D comb reads the line below) and the one after
     * (discriminator click at the resume). */
    uint8_t in_hole[TBC_MAX_LINES];
    for (int m = 0; m < n_lines; m++) {
        in_hole[m] = (uint8_t)tbc_line_in_hole(d, t0 + (double)m * L_exact, L_exact);
        if (in_hole[m]) { line_locked[m] = 0u; b_ok[m] = 0u; }
    }

    float frame_blank = 0.0f;
    double s_1 = 0.0, s_m = 0.0, s_mm = 0.0, s_e = 0.0, s_me = 0.0;
    for (int m = 0; m < n_lines; m++) {
        if (!line_locked[m]) continue;
        n_locked++;
        frame_blank += blank_avg[m];
        float sh = line_sh[m];
        int pos = n_sh_valid++;
        while (pos > 0 && sh_sorted[pos - 1] > sh) {
            sh_sorted[pos] = sh_sorted[pos - 1];
            pos--;
        }
        sh_sorted[pos] = sh;
        if (io_ols_t0 || io_ols_L) {
            double mf = (double)m, ef = (double)t_edge[m];
            s_1 += 1.0; s_m += mf; s_mm += mf * mf; s_e += ef; s_me += mf * ef;
        }
    }

    int break_m = n_lines;
    if (out_tail_break) {
        *out_tail_break = -1;
        int cur_miss = 0;
        for (int m = 0; m < n_lines; m++) {
            if (in_hole[m]) { cur_miss = 0; continue; }   /* a known hole is not a pause cliff */
            if (!line_locked[m]) {
                if (++cur_miss >= 4) {
                    int b0 = m - 3;
                    int post_ok = 0;
                    for (int j = b0; j < n_lines; j++) if (line_locked[j]) post_ok++;
                    if (post_ok <= 3) {
                        /* Trim 1 line before b0 so a partial scanline cut mid-line by a 6 ms pause is never drawn */
                        int clean_b0 = (b0 > 0) ? (b0 - 1) : 0;
                        break_m = clean_b0;
                        *out_tail_break = clean_b0;
                    }
                    break;
                }
            } else {
                cur_miss = 0;
            }
        }
    }

    int req_l = (min_locked_req > 6) ? min_locked_req : 6;
    *io_locked += (uint32_t)n_locked;
    if (n_locked < req_l) return;

    if (io_ols_t0 && io_ols_L && n_locked >= 24) {
        double denom = s_1 * s_mm - s_m * s_m;
        if (denom > 1e-6) {
            double L_fit = (s_1 * s_me - s_m * s_e) / denom;
            double t0_fit = (s_e - L_fit * s_m) / s_1;
            const double L_nom_c = fs_d / (is_pal ? 15625.0 : 15734.265734265734);
            const double max_dL  = L_nom_c * 0.00045; /* +-450 ppm max crystal tolerance */
            if (L_fit > L_nom_c - max_dL && L_fit < L_nom_c + max_dL) {
                *io_ols_L  = L_fit;
                *io_ols_t0 = t0_fit;
            } else {
                /* Keep L_exact locked to crystal; still refine sub-sample phase t0 from mean residual */
                *io_ols_L  = L_exact;
                *io_ols_t0 = (s_e - L_exact * s_m) / s_1;
            }
        }
    }

    /* Anchor sync_h & blank level gently to locked EMA on weak flywheel strips so snow never pumps brightness */
    float frame_sync_h = (n_sh_valid >= 5) ? sh_sorted[n_sh_valid >> 1] : (span * 0.2857f);
    frame_blank /= (float)n_locked;
    if (allow_flywheel && n_locked < 24 && d->tbc_frame_sync_h > 6.0f) {
        frame_sync_h = 0.70f * d->tbc_frame_sync_h + 0.30f * frame_sync_h;
        frame_blank  = 0.70f * d->tbc_frame_blank  + 0.30f * frame_blank;
    }
    float frame_video_span = frame_sync_h * 2.5f;
    if (frame_video_span < 12.0f) frame_video_span = 12.0f;
    const float inv_video_span = 1.0f / frame_video_span;
    if (out_frame_sync_h) *out_frame_sync_h = frame_sync_h;
    if (out_frame_blank)  *out_frame_blank  = frame_blank;

    int seg_color_ok = 0;
    float dphi_line  = 0.0f;
    float uf_unit_r  = 1.0f, uf_unit_i = 0.0f;
    float chroma_sat = 0.0f;
    float acc_mul    = 1.0f;
    int   pal_even_vsign = 1;
    float u_amp_seg  = 0.0f;

    if (do_burst) {
        /* Scale parallel-extracted raw bursts by inv_video_span and gate valid burst amplitudes */
        for (int m = 0; m < n_lines; m++) {
            if (!b_ok[m]) continue;
            float cr = b_re[m] * inv_video_span;
            float ci = b_im[m] * inv_video_span;
            float amp = fast_sqrtf(cr * cr + ci * ci);
            if (amp > 0.016f && amp < 0.65f) {
                b_re[m] = cr;
                b_im[m] = ci;
            } else {
                b_re[m] = 0.0f;
                b_im[m] = 0.0f;
                b_ok[m] = 0u;
            }
        }

        const int step_m = is_pal ? 2 : 1;
        float dr_sum = 0.0f, di_sum = 0.0f;
        int   d_pairs = 0;
        for (int m = step_m; m < n_lines; m++) {
            if (!b_ok[m] || !b_ok[m - step_m]) continue;
            float r0 = b_re[m - step_m], i0_ = b_im[m - step_m];
            float r1 = b_re[m],          i1_ = b_im[m];
            dr_sum += r1 * r0 + i1_ * i0_;
            di_sum += i1_ * r0 - r1 * i0_;
            d_pairs++;
        }
        if (d_pairs >= 8) {
            dphi_line = fast_atan2f(di_sum, dr_sum) / (float)step_m;
            if (dphi_line >  0.25f) dphi_line =  0.25f;
            if (dphi_line < -0.25f) dphi_line = -0.25f;
        }

        float ee_r = 0.0f, ee_i = 0.0f;
        float eo_r = 0.0f, eo_i = 0.0f;
        float amp_sum = 0.0f;
        int   n_bvalid = 0;

        for (int m = 0; m < n_lines; m++) {
            if (!b_ok[m]) continue;
            double th = wrap_2pi_d(-(double)m * (double)dphi_line);
            float cd = (float)fs_cos_d(th);
            float sd = (float)fs_sin_d(th);
            float dr = b_re[m] * cd - b_im[m] * sd;
            float di = b_re[m] * sd + b_im[m] * cd;
            if ((m & 1) == 0) { ee_r += dr; ee_i += di; }
            else              { eo_r += dr; eo_i += di; }
            amp_sum += fast_sqrtf(b_re[m] * b_re[m] + b_im[m] * b_im[m]);
            n_bvalid++;
        }

        /* Outlier rejection (adapted from HaloG3N): drop burst lines > 60 deg off their parity
         * group's mean so an RF blip cannot poison the whole strip's burst average into grey. */
        if (n_bvalid >= 10) {
            const float me = fast_sqrtf(ee_r * ee_r + ee_i * ee_i);
            const float mo = fast_sqrtf(eo_r * eo_r + eo_i * eo_i);
            if (me > 1e-4f && mo > 1e-4f) {
                const float ger = ee_r / me, gei = ee_i / me, gor = eo_r / mo, goi = eo_i / mo;
                float nee_r = 0.0f, nee_i = 0.0f, neo_r = 0.0f, neo_i = 0.0f, namp = 0.0f;
                int nk = 0;
                for (int m = 0; m < n_lines; m++) {
                    if (!b_ok[m]) continue;
                    double th = wrap_2pi_d(-(double)m * (double)dphi_line);
                    float cd = (float)fs_cos_d(th);
                    float sd = (float)fs_sin_d(th);
                    float dr = b_re[m] * cd - b_im[m] * sd;
                    float di = b_re[m] * sd + b_im[m] * cd;
                    float a  = fast_sqrtf(dr * dr + di * di);
                    float pr = (m & 1) ? gor : ger;
                    float pi_ = (m & 1) ? goi : gei;
                    if (dr * pr + di * pi_ < 0.5f * a) continue;
                    if ((m & 1) == 0) { nee_r += dr; nee_i += di; }
                    else              { neo_r += dr; neo_i += di; }
                    namp += a;
                    nk++;
                }
                if (nk >= 6 && nk * 4 >= n_bvalid) {
                    ee_r = nee_r; ee_i = nee_i; eo_r = neo_r; eo_i = neo_i;
                    amp_sum = namp; n_bvalid = nk;
                }
            }
        }

        const int was_on = d->tbc_color_on ? 1 : 0;
        if (n_bvalid >= (was_on ? 6 : 12)) {
            float uf_r, uf_i;
            if (is_pal) {
                float cross = ee_r * eo_i - ee_i * eo_r;
                pal_even_vsign = (cross >= 0.0f) ? -1 : 1;
                const float inv_s2 = 0.70710678f;
                float ue_r, ue_i, uo_r, uo_i;
                if (pal_even_vsign > 0) {
                    ue_r = inv_s2 * (ee_r + ee_i); ue_i = inv_s2 * (ee_i - ee_r);
                    uo_r = inv_s2 * (eo_r - eo_i); uo_i = inv_s2 * (eo_i + eo_r);
                } else {
                    ue_r = inv_s2 * (ee_r - ee_i); ue_i = inv_s2 * (ee_i + ee_r);
                    uo_r = inv_s2 * (eo_r + eo_i); uo_i = inv_s2 * (eo_i - eo_r);
                }
                uf_r = ue_r + uo_r;
                uf_i = ue_i + uo_i;
            } else {
                uf_r = ee_r + eo_r;
                uf_i = ee_i + eo_i;
            }

            float uf_mag = fast_sqrtf(uf_r * uf_r + uf_i * uf_i);
            u_amp_seg = uf_mag / (float)n_bvalid;
            float mean_amp = amp_sum / (float)n_bvalid;
            float seg_coh = u_amp_seg / (mean_amp + 1e-5f);

            /* Smooth Auto-Color-Killer (ADV7280/RapidFIRE style) with peak-hold + slow release
             * + hysteresis across strips/fields and smoothed PAL ACC gain (zero rainbow snow
             * AND zero strip-by-strip saturation pumping!). */
            float burst_sat = 0.0f, coh_sat = 0.0f;
            if (u_amp_seg > 0.018f && seg_coh > 0.36f && uf_mag > 1e-5f) {
                float amp_sat = (u_amp_seg - 0.014f) / 0.022f;
                if (amp_sat > 1.0f) amp_sat = 1.0f; else if (amp_sat < 0.0f) amp_sat = 0.0f;
                coh_sat = (seg_coh - 0.36f) / 0.22f;
                if (coh_sat > 1.0f) coh_sat = 1.0f; else if (coh_sat < 0.0f) coh_sat = 0.0f;
                burst_sat = amp_sat * coh_sat;
            }
            float cr_sat = was_on ? ((0.095f - d->click_rate) / 0.050f)
                                  : ((0.068f - d->click_rate) / 0.038f);
            if (cr_sat > 1.0f) cr_sat = 1.0f; else if (cr_sat < 0.0f) cr_sat = 0.0f;
            float ema = d->tbc_sat_ema;
            ema = (burst_sat >= ema) ? burst_sat : ema + 0.25f * (burst_sat - ema);
            d->tbc_sat_ema = ema;
            if (!d->tbc_color_on) {
                if (ema >= 0.14f && burst_sat >= 0.08f) d->tbc_color_on = 1;
            } else if (ema < 0.06f) {
                d->tbc_color_on = 0;
            }
            int ref_ok = (u_amp_seg > (was_on ? 0.010f : 0.014f) && seg_coh > (was_on ? 0.22f : 0.30f) &&
                          uf_mag > 1e-5f) ? 1 : 0;
            float sat_now = ema * cr_sat;
            if (d->tbc_color_on && ref_ok && sat_now >= (was_on ? 0.05f : 0.08f)) {
                seg_color_ok = 1;
                chroma_sat = (sat_now > 1.0f) ? 1.0f : sat_now;
                uf_unit_r = uf_r / uf_mag;
                uf_unit_i = uf_i / uf_mag;
                float acc_t = (u_amp_seg > 0.025f) ? (0.15f / u_amp_seg) : 1.0f;
                float max_acc = 1.15f + 0.90f * coh_sat;
                if (acc_t < 0.85f) acc_t = 0.85f;
                if (acc_t > max_acc) acc_t = max_acc;
                d->tbc_acc_ema = (d->tbc_acc_ema <= 0.0f) ? acc_t
                                                          : d->tbc_acc_ema + 0.25f * (acc_t - d->tbc_acc_ema);
                acc_mul = d->tbc_acc_ema;
                *io_color_ok = 1;
                if (u_amp_seg > *io_u_amp) *io_u_amp = u_amp_seg;
            }
        }
    }

    /* Map this segment's lines onto exact active rows y = 0 .. active_h-1 */
    int line_for_y[CVBS_OUT_H_MAX];
    float line_err_y[CVBS_OUT_H_MAX];
    for (int y = 0; y < active_h; y++) {
        line_for_y[y] = -1;
        line_err_y[y] = 1e9f;
    }

    const int32_t fw_vbi_thr4 = (int32_t)((sync_thr - 0.04f * span) * 4.0f);
    const int fw_act0 = (int)(12.0f * us_to_s);
    const int fw_act_step = (int)(2.875f * us_to_s); /* 16 probes across 12..58 us active window */

    for (int m = 0; m < break_m; m++) {
        /* RapidFIRE-style flywheel: when allow_flywheel is active on a locked weak-signal strip,
         * decode snow-corrupted lines at crystal-locked t_edge[m]=t_pred with frame_blank instead
         * of leaving blank/smear bands, while strictly preferring genuinely locked lines and
         * rejecting any V-sync/VBI broad-pulse line (never paints black VBI bars into active video!). */
        if (in_hole[m]) continue;
        const int is_lck = line_locked[m] ? 1 : 0;
        if (!is_lck) {
            if (!allow_flywheel) continue;
            if (line_sh[m] < -0.50f * frame_sync_h) continue;
            int p_base = (int)(t_edge[m] + 0.5f) + fw_act0;
            if (p_base >= 0 && p_base + 15 * fw_act_step + 4 < (int)count) {
                int lo_vbi = 0;
                for (int q = 0; q < 16; q++) {
                    int p = p_base + q * fw_act_step;
                    int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
                    if (v4 < fw_vbi_thr4) lo_vbi++;
                }
                if (lo_vbi >= 6) continue; /* Broad V-sync / VBI pulse -> NEVER render as active row! */
            }
        } else {
            float b_err = blank_avg[m] - frame_blank;
            if (b_err < 0.0f) b_err = -b_err;
            if (b_err > 0.75f * frame_sync_h) continue;
        }

        /* Lines before this segment's own V-sync belong to the previous field (and sit 0.5 line off
         * under the 312/262 modulo): skip them whenever the same row recurs after the V-sync. */
        if (seg->has_vs && m < seg->vs_orig && m + field_lines < n_lines) continue;
        int fl = (m - seg->vs_orig) % field_lines;
        if (fl < 0) fl += field_lines;
        int y = fl - first_active;
        if (y < 0 || y >= active_h) continue;
        float sh_d = line_sh[m] - frame_sync_h;
        if (sh_d < 0.0f) sh_d = -sh_d;
        float cost = is_lck ? sh_d : (1000.0f + sh_d);
        if (cost < line_err_y[y]) {
            line_err_y[y] = cost;
            line_for_y[y] = m;
        }
    }

    const float act_start_off = (is_pal ? 10.6f : 9.75f) * us_to_s;
    const float act_dur       = (is_pal ? 52.0f : 52.4f) * us_to_s;
    const float px_step       = act_dur / (float)CVBS_OUT_W;
    const float sc_half_f     = 0.5f * fs / (float)fsc_d;
    const double w_sc_eff_d   = w_sc_d + (double)dphi_line / L_exact;
    const double dph_px       = w_sc_eff_d * (double)px_step;
    const float  osc_dc       = (float)fs_cos_d(dph_px);
    const float  osc_ds       = (float)fs_sin_d(dph_px);
    if (seg_color_ok) {
        float tc = 1.0f, ts = 0.0f;
        for (int x = 0; x < CVBS_OUT_W; x++) {
            s_lo_cos[x] = tc;
            s_lo_sin[x] = ts;
            float ntc = tc * osc_dc - ts * osc_ds;
            ts        = ts * osc_dc + tc * osc_ds;
            tc        = ntc;
        }
    }
    const float  cb_mid_off   = 6.55f * us_to_s;
    const float  c_gain       = (d->video_mode == CVBS_VMODE_QUALITY ? 2.15f : 2.35f) * chroma_sat * (is_pal ? acc_mul : 1.0f);
    const float  c_scale      = 0.5f * c_gain * inv_video_span;
    const float  y_scale      = 255.0f * inv_video_span;
    if (seg_color_ok && fs < 12000000.0f && fs >= 9000000.0f) tbc_init_sinc12();

    d->pal_prev_valid = 0;
    d->tbc_seg_color_ok = seg_color_ok;
    tbc_render_ctx_t rctx;
    rctx.d = d; rctx.bb = bb; rctx.count = count;
    rctx.sign = sign; rctx.is_pal = is_pal;
    rctx.is_quality = (d->video_mode == CVBS_VMODE_QUALITY) ? 1 : 0;
    rctx.is_fast_bw = (d->video_mode == CVBS_VMODE_FAST_BW) ? 1 : 0;
    rctx.seg_color_ok = seg_color_ok; rctx.comb_d = is_pal ? 2 : 1;
    rctx.max_bb_i = max_bb_i; rctx.pal_even_vsign = pal_even_vsign;
    if (y_lo < 0) y_lo = 0;
    if (y_hi > active_h) y_hi = active_h;
    if (y_min_valid < 0) y_min_valid = 0;
    rctx.y_base = y_lo;
    rctx.y_min_valid = y_min_valid;
    rctx.fs = fs; rctx.act_start_off = act_start_off; rctx.act_dur = act_dur;
    rctx.px_step = px_step; rctx.sc_half_f = sc_half_f;
    rctx.osc_dc = osc_dc; rctx.osc_ds = osc_ds; rctx.cb_mid_off = cb_mid_off;
    rctx.c_scale = c_scale; rctx.y_scale = y_scale; rctx.inv_video_span = inv_video_span;
    /* Adaptive Low-SNR Luma LPF:
     * - At 15.36 MSPS: 5.5 MHz Blackman-sinc on clean video -> 3.0 MHz Gaussian in snow.
     * - At 10.24 MSPS: M7 3:2 polyphase filter already rolls off >4.5 MHz noise, so pass clean
     *   video flat (preserves 4.43 MHz PAL chroma!) and blend to [0.125, 0.75, 0.125] in snow! */
    {
        float sb = (d->click_rate - 0.028f) * (1.0f / 0.032f);
        if (sb < 0.0f) sb = 0.0f; else if (sb > 1.0f) sb = 1.0f;
        if (fs < 12000000.0f) {
            rctx.lpf_c0 = 1.00000f + sb * (0.75000f - 1.00000f);
            rctx.lpf_c1 = 0.00000f + sb * (0.12500f - 0.00000f);
            rctx.lpf_c2 = 0.00000f;
        } else {
            rctx.lpf_c0 =  0.72499f + sb * (0.37500f -  0.72499f);
            rctx.lpf_c1 =  0.15798f + sb * (0.25000f -  0.15798f);
            rctx.lpf_c2 = -0.02047f + sb * (0.06250f - (-0.02047f));
        }
    }
    rctx.frame_blank = frame_blank; rctx.dphi_line = dphi_line;
    rctx.uf_unit_r = uf_unit_r; rctx.uf_unit_i = uf_unit_i;
    rctx.L_exact = L_exact; rctx.w_sc_d = w_sc_d; rctx.w_sc_eff_d = w_sc_eff_d;
    rctx.line_for_y = line_for_y; rctx.t_edge = t_edge; rctx.blank_avg = blank_avg;
    rctx.b_re = b_re; rctx.b_im = b_im; rctx.line_locked = line_locked; rctx.b_ok = b_ok;
    rctx.row_written = row_written;
    rctx.slice_clr[0] = rctx.slice_clr[1] = rctx.slice_clr[2] = rctx.slice_clr[3] = 0u;

    int span_y = y_hi - y_lo;
    CPROF_BEGIN(cp_rd);
    if (span_y > 0) {
        if (d->parfor && span_y >= 24) {
            d->parfor(span_y, tbc_render_slice, &rctx);
        } else {
            tbc_render_slice(0, span_y, 0, &rctx);
        }
    }
    CPROF_END(cp_rd, 2);
    *io_color_lines += rctx.slice_clr[0] + rctx.slice_clr[1] + rctx.slice_clr[2] + rctx.slice_clr[3];
}

/* Ultra-fast AArch64 NEON, 3-core slice-parallel planar Y/U/V post-processor for CVBS_VMODE_QUALITY:
 *   - 2D horizontal+vertical rainbow-confetti detector (zero false triggers on colorful TVs!)
 *   - Chroma-ONLY median replacement on rainbow-confetti bands (NEVER smears luma vertically!)
 *   - Selective 2D impulse/FM-sparkle median [top, left, top-left, bottom] on Y (16 px/iter NEON)
 *   - Per-pixel 1-row chroma-spike median + edge-gated 5-tap denoise on U/V (16 px/iter NEON)
 *   - Edge-preserving 5-tap cross denoise + edge-only unsharp + soft contrast on Y (16 px/iter NEON)
 *   - Single-instruction vst4q_u8 YUV->ARGB32 pack (64 bytes/iter) -> ~12x faster on E3T Cortex-A55! */
static inline int median3i(int a, int b, int c)
{
    if (a > b) { int t = a; a = b; b = t; }
    if (b > c) { int t = b; b = c; c = t; }
    if (a > b) { b = a; }
    return b;
}

static inline uint32_t median3_argb(uint32_t a, uint32_t b, uint32_t c)
{
    int r = median3i((int)((a >> 16) & 0xffu), (int)((b >> 16) & 0xffu), (int)((c >> 16) & 0xffu));
    int g = median3i((int)((a >>  8) & 0xffu), (int)((b >>  8) & 0xffu), (int)((c >>  8) & 0xffu));
    int bl = median3i((int)(a & 0xffu),        (int)(b & 0xffu),         (int)(c & 0xffu));
    return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}

#if CVBS_HAS_NEON
static inline uint8x16_t neon_median3_u8(uint8x16_t a, uint8x16_t b, uint8x16_t c)
{
    uint8x16_t mn = vminq_u8(a, b);
    uint8x16_t mx = vmaxq_u8(a, b);
    return vmaxq_u8(vminq_u8(mx, c), mn);
}
#endif

static void tbc_unpack_row_argb_to_yuv(const uint32_t *src, int y)
{
    uint8_t *__restrict__ py = &s_pp_y[y][PP_PAD];
    uint8_t *__restrict__ pu = &s_pp_u[y][PP_PAD];
    uint8_t *__restrict__ pv = &s_pp_v[y][PP_PAD];
    for (int x = 0; x < CVBS_OUT_W; x++) {
        uint32_t p = src[x];
        int r = (int)((p >> 16) & 0xffu);
        int g = (int)((p >>  8) & 0xffu);
        int b = (int)( p        & 0xffu);
        int yv = (77 * r + 150 * g + 29 * b + 128) >> 8;
        int u8 = 128 + (((b - yv) * 144 + 128) >> 8);
        int v8 = 128 + (((r - yv) * 181 + 128) >> 8);
        if (yv < 0) yv = 0; else if (yv > 255) yv = 255;
        if (u8 < 0) u8 = 0; else if (u8 > 255) u8 = 255;
        if (v8 < 0) v8 = 0; else if (v8 > 255) v8 = 255;
        py[x] = (uint8_t)yv;
        pu[x] = (uint8_t)u8;
        pv[x] = (uint8_t)v8;
    }
}

typedef struct {
    fm_cvbs_demod_t *d;
    int active_h;
    int y_base;
    int pp_y_lo; /* lowest valid row in s_pp_y/u/v */
    int pp_y_hi; /* highest exclusive valid row in s_pp_y/u/v */
    int use_tnr;
    int save_tnr;
} tbc_pp_ctx_t;

/* Pass 1: Clamp 1-px NEON row borders + 16-wide NEON 2D horizontal+vertical rainbow-confetti score */
static void tbc_pp_chaos_slice(int rel_y0, int rel_y1, int slice_id, void *vctx)
{
    (void)slice_id;
    tbc_pp_ctx_t *c = (tbc_pp_ctx_t *)vctx;
    const int y0 = c->y_base + rel_y0;
    const int y1 = c->y_base + rel_y1;
    const int min_y = c->pp_y_lo;
    const int max_y = c->pp_y_hi - 1;
    for (int y = y0; y < y1; y++) {
        uint8_t *py = &s_pp_y[y][PP_PAD];
        uint8_t *pu = &s_pp_u[y][PP_PAD];
        uint8_t *pv = &s_pp_v[y][PP_PAD];
        py[-1] = py[0]; py[CVBS_OUT_W] = py[CVBS_OUT_W - 1];
        pu[-1] = pu[0]; pu[CVBS_OUT_W] = pu[CVBS_OUT_W - 1];
        pv[-1] = pv[0]; pv[CVBS_OUT_W] = pv[CVBS_OUT_W - 1];

        int ym = (y - 2 >= min_y) ? (y - 2) : min_y;
        int yp = (y + 2 <= max_y) ? (y + 2) : max_y;
        const uint8_t *puu = &s_pp_u[ym][PP_PAD], *pud = &s_pp_u[yp][PP_PAD];
        const uint8_t *pvu = &s_pp_v[ym][PP_PAD], *pvd = &s_pp_v[yp][PP_PAD];

        uint16_t chaos = 0u;
        int x = 6;
#if CVBS_HAS_NEON && defined(__aarch64__)
        const uint8x16_t v_26 = vdupq_n_u8(26);
        const uint8x16_t v_18 = vdupq_n_u8(18);
        uint16x8_t v_acc = vdupq_n_u16(0);
        for (; x + 32 <= CVBS_OUT_W - 2; x += 32) {
            uint8x16_t uc  = vld2q_u8(pu  + x).val[0];
            uint8x16_t vc  = vld2q_u8(pv  + x).val[0];
            uint8x16_t ul  = vld2q_u8(pu  + x - 6).val[0];
            uint8x16_t vl  = vld2q_u8(pv  + x - 6).val[0];
            uint8x16_t dh  = vqaddq_u8(vabdq_u8(uc, ul), vabdq_u8(vc, vl));
            uint8x16_t mh  = vcgtq_u8(dh, v_26);
            uint8x16_t uu  = vld2q_u8(puu + x).val[0];
            uint8x16_t vu  = vld2q_u8(pvu + x).val[0];
            uint8x16_t ud  = vld2q_u8(pud + x).val[0];
            uint8x16_t vd  = vld2q_u8(pvd + x).val[0];
            uint8x16_t du  = vqaddq_u8(vabdq_u8(uc, uu), vabdq_u8(vc, vu));
            uint8x16_t dd  = vqaddq_u8(vabdq_u8(uc, ud), vabdq_u8(vc, vd));
            uint8x16_t mv  = vorrq_u8(vcgtq_u8(du, v_18), vcgtq_u8(dd, v_18));
            uint8x16_t hit = vshrq_n_u8(vandq_u8(mh, mv), 7);
            v_acc = vpadalq_u8(v_acc, hit);
        }
        chaos = vaddvq_u16(v_acc);
#endif
        for (; x < CVBS_OUT_W - 2; x += 2) {
            int uc = (int)pu[x], vc = (int)pv[x];
            int dh_u = uc - (int)pu[x - 6]; if (dh_u < 0) dh_u = -dh_u;
            int dh_v = vc - (int)pv[x - 6]; if (dh_v < 0) dh_v = -dh_v;
            if (dh_u + dh_v > 26) {
                int du_u = uc - (int)puu[x]; if (du_u < 0) du_u = -du_u;
                int dv_u = vc - (int)pvu[x]; if (dv_u < 0) dv_u = -dv_u;
                int du_d = uc - (int)pud[x]; if (du_d < 0) du_d = -du_d;
                int dv_d = vc - (int)pvd[x]; if (dv_d < 0) dv_d = -dv_d;
                if ((du_u + dv_u > 18) || (du_d + dv_d > 18)) chaos++;
            }
        }
        s_pp_chaos[y] = chaos;
    }
}

/* Pass 2: Branchless AArch64 NEON planar Y/U/V filter + chroma-only confetti eraser + YUV->ARGB32 pack */
static void tbc_pp_yuv_slice(int rel_y0, int rel_y1, int slice_id, void *vctx)
{
    (void)slice_id;
    tbc_pp_ctx_t *c = (tbc_pp_ctx_t *)vctx;
    const int y0 = c->y_base + rel_y0;
    const int y1 = c->y_base + rel_y1;
    const int min_y = c->pp_y_lo;
    const int max_y = c->pp_y_hi - 1;
    for (int y = y0; y < y1; y++) {
        int ym = (y > min_y) ? (y - 1) : min_y;
        int yp = (y < max_y) ? (y + 1) : max_y;
        const uint8_t *__restrict__ yc0 = &s_pp_y[y][PP_PAD];
        const uint8_t *__restrict__ yu0 = &s_pp_y[ym][PP_PAD];
        const uint8_t *__restrict__ yd0 = &s_pp_y[yp][PP_PAD];
        const uint8_t *__restrict__ uc0 = &s_pp_u[y][PP_PAD];
        const uint8_t *__restrict__ uu0 = &s_pp_u[ym][PP_PAD];
        const uint8_t *__restrict__ ud0 = &s_pp_u[yp][PP_PAD];
        const uint8_t *__restrict__ vc0 = &s_pp_v[y][PP_PAD];
        const uint8_t *__restrict__ vu0 = &s_pp_v[ym][PP_PAD];
        const uint8_t *__restrict__ vd0 = &s_pp_v[yp][PP_PAD];
        uint32_t *__restrict__ dst = &c->d->fb[y * CVBS_OUT_W];

        /* Multi-row wild RGB-confetti band: only borrow chroma within <= 4 nearby rows (never
         * smear foreign color from 12 rows away onto bright highlights!); otherwise desaturate cleanly! */
        const int row_chaos = (s_pp_chaos[y] >= 56u) ? 1 : 0;
        int clean_up = -1, clean_dn = -1;
        if (row_chaos) {
            for (int dy = 1; dy <= 4 && y - dy >= min_y; dy++) {
                if (s_pp_chaos[y - dy] < 44u) { clean_up = y - dy; break; }
            }
            for (int dy = 1; dy <= 4 && y + dy <= max_y; dy++) {
                if (s_pp_chaos[y + dy] < 44u) { clean_dn = y + dy; break; }
            }
        }
        const uint8_t *__restrict__ u_cup = (clean_up >= 0) ? &s_pp_u[clean_up][PP_PAD] : (const uint8_t *)0;
        const uint8_t *__restrict__ v_cup = (clean_up >= 0) ? &s_pp_v[clean_up][PP_PAD] : (const uint8_t *)0;
        const uint8_t *__restrict__ u_cdn = (clean_dn >= 0) ? &s_pp_u[clean_dn][PP_PAD] : u_cup;
        const uint8_t *__restrict__ v_cdn = (clean_dn >= 0) ? &s_pp_v[clean_dn][PP_PAD] : v_cup;
        if (!u_cup && u_cdn) { u_cup = u_cdn; v_cup = v_cdn; }

        const int use_tnr  = c->use_tnr;
        const int save_tnr = c->save_tnr;
        uint8_t *__restrict__ py_prev = &s_prev_y[y][0];
        uint8_t *__restrict__ pu_prev = &s_prev_u[y][0];
        uint8_t *__restrict__ pv_prev = &s_prev_v[y][0];

#if CVBS_HAS_NEON
        /* Tighten luma impulse median on RF-blip chaos rows (14 vs 26) to calm faint 2 ms luma dashes */
        const uint8x16_t v_sp_thr  = vdupq_n_u8(row_chaos ? 14 : 26);
        const uint8x16_t v_y_thr   = vdupq_n_u8(20);
        const uint8x16_t v_cs_thr  = vdupq_n_u8(20);
        const uint8x16_t v_c_thr   = vdupq_n_u8(26);
        const uint8x16_t v_tnr_y   = vdupq_n_u8(9);
        const uint8x16_t v_tnr_yc  = vdupq_n_u8(11);
        const uint8x16_t v_tnr_c   = vdupq_n_u8(12);
        const uint8x16_t v_blk     = vdupq_n_u8(3);
        const uint8x16_t v_128u    = vdupq_n_u8(128);
        const uint8x16_t v_alpha   = vdupq_n_u8(255);
        const int16x8_t  v_128s    = vdupq_n_s16(128);

        for (int x = 0; x < CVBS_OUT_W; x += 16) {
            /* 1. Luma Y: selective 2D impulse median [yu, yl, yd, yul] + edge-gated 5-tap denoise + edge unsharp */
            uint8x16_t yc  = vld1q_u8(yc0 + x);
            uint8x16_t yl  = vld1q_u8(yc0 + x - 1);
            uint8x16_t yr  = vld1q_u8(yc0 + x + 1);
            uint8x16_t yu  = vld1q_u8(yu0 + x);
            uint8x16_t yd  = vld1q_u8(yd0 + x);
            uint8x16_t yul = vld1q_u8(yu0 + x - 1);

            uint8x16_t ymin = vminq_u8(vminq_u8(yu, yl), vminq_u8(yd, yul));
            uint8x16_t ymax = vmaxq_u8(vmaxq_u8(yu, yl), vmaxq_u8(yd, yul));
            uint8x16_t is_sp = vorrq_u8(vcltq_u8(yc, vqsubq_u8(ymin, v_sp_thr)),
                                        vcgtq_u8(yc, vqaddq_u8(ymax, v_sp_thr)));
            yc = vbslq_u8(is_sp, neon_median3_u8(yu, yl, yd), yc);

            uint8x16_t ml = vcltq_u8(vabdq_u8(yl, yc), v_y_thr);
            uint8x16_t mr = vcltq_u8(vabdq_u8(yr, yc), v_y_thr);
            uint8x16_t mu = vcltq_u8(vabdq_u8(yu, yc), v_y_thr);
            uint8x16_t md = vcltq_u8(vabdq_u8(yd, yc), v_y_thr);
            uint8x16_t fl = vbslq_u8(ml, yl, yc);
            uint8x16_t fr = vbslq_u8(mr, yr, yc);
            uint8x16_t fu = vbslq_u8(mu, yu, yc);
            uint8x16_t fd = vbslq_u8(md, yd, yc);
            uint8x16_t yf = vrhaddq_u8(yc, vrhaddq_u8(vrhaddq_u8(fl, fr), vrhaddq_u8(fu, fd)));

            uint8x16_t ys = yf;
            if (!row_chaos) {
                uint8x16_t edge_m  = vmvnq_u8(vandq_u8(vandq_u8(ml, mr), vandq_u8(mu, md)));
                uint8x16_t raw_avg = vrhaddq_u8(vrhaddq_u8(yl, yr), vrhaddq_u8(yu, yd));
                uint8x16_t pos_sh  = vandq_u8(vshrq_n_u8(vqsubq_u8(yf, raw_avg), 2), edge_m);
                uint8x16_t neg_sh  = vandq_u8(vshrq_n_u8(vqsubq_u8(raw_avg, yf), 2), edge_m);
                ys = vqsubq_u8(vqaddq_u8(yf, pos_sh), neg_sh);
            }
            uint8x16_t y_sub = vqsubq_u8(ys, v_blk);
            uint8x16_t y_out = vqaddq_u8(y_sub, vshrq_n_u8(y_sub, 5));

            /* 2. Chroma U & V: confetti-band chroma median OR 1-row spike median + edge-gated 5-tap smooth */
            uint8x16_t u_out, v_out;
            if (row_chaos) {
                if (u_cup) {
                    u_out = neon_median3_u8(vld1q_u8(u_cup + x), vld1q_u8(u_cdn + x), vld1q_u8(u_cup + x - 1));
                    v_out = neon_median3_u8(vld1q_u8(v_cup + x), vld1q_u8(v_cdn + x), vld1q_u8(v_cup + x - 1));
                } else if (use_tnr) {
                    /* No clean row within +-4 (multi-row RF blip): hold previous field's chroma
                     * at half saturation instead of painting a pure-grey horizontal stripe. */
                    u_out = vrhaddq_u8(vld1q_u8(pu_prev + x), v_128u);
                    v_out = vrhaddq_u8(vld1q_u8(pv_prev + x), v_128u);
                } else {
                    u_out = v_128u;
                    v_out = v_128u;
                }
            } else {
                uint8x16_t uc = vld1q_u8(uc0 + x);
                uint8x16_t ul = vld1q_u8(uc0 + x - 1);
                uint8x16_t ur = vld1q_u8(uc0 + x + 1);
                uint8x16_t uu = vld1q_u8(uu0 + x);
                uint8x16_t ud = vld1q_u8(ud0 + x);

                uint8x16_t vc = vld1q_u8(vc0 + x);
                uint8x16_t vl = vld1q_u8(vc0 + x - 1);
                uint8x16_t vr = vld1q_u8(vc0 + x + 1);
                uint8x16_t vu = vld1q_u8(vu0 + x);
                uint8x16_t vd = vld1q_u8(vd0 + x);

                uint8x16_t usp = vandq_u8(vcgtq_u8(vabdq_u8(uc, uu), v_cs_thr),
                                          vcgtq_u8(vabdq_u8(uc, ud), v_cs_thr));
                uint8x16_t vsp = vandq_u8(vcgtq_u8(vabdq_u8(vc, vu), v_cs_thr),
                                          vcgtq_u8(vabdq_u8(vc, vd), v_cs_thr));
                uint8x16_t csp = vorrq_u8(usp, vsp);
                uc = vbslq_u8(csp, neon_median3_u8(uu, ul, ud), uc);
                vc = vbslq_u8(csp, neon_median3_u8(vu, vl, vd), vc);

                /* Joint-bilateral chroma smooth: gate by BOTH chroma diff (<24) AND luma edge
                 * masks (ml/mr/mu/md) so chroma NEVER bleeds across sharp bright-to-dark edges! */
                uint8x16_t ufl = vbslq_u8(vandq_u8(ml, vcltq_u8(vabdq_u8(ul, uc), v_c_thr)), ul, uc);
                uint8x16_t ufr = vbslq_u8(vandq_u8(mr, vcltq_u8(vabdq_u8(ur, uc), v_c_thr)), ur, uc);
                uint8x16_t ufu = vbslq_u8(vandq_u8(mu, vcltq_u8(vabdq_u8(uu, uc), v_c_thr)), uu, uc);
                uint8x16_t ufd = vbslq_u8(vandq_u8(md, vcltq_u8(vabdq_u8(ud, uc), v_c_thr)), ud, uc);
                u_out = vrhaddq_u8(uc, vrhaddq_u8(vrhaddq_u8(ufl, ufr), vrhaddq_u8(ufu, ufd)));

                uint8x16_t vfl = vbslq_u8(vandq_u8(ml, vcltq_u8(vabdq_u8(vl, vc), v_c_thr)), vl, vc);
                uint8x16_t vfr = vbslq_u8(vandq_u8(mr, vcltq_u8(vabdq_u8(vr, vc), v_c_thr)), vr, vc);
                uint8x16_t vfu = vbslq_u8(vandq_u8(mu, vcltq_u8(vabdq_u8(vu, vc), v_c_thr)), vu, vc);
                uint8x16_t vfd = vbslq_u8(vandq_u8(md, vcltq_u8(vabdq_u8(vd, vc), v_c_thr)), vd, vc);
                v_out = vrhaddq_u8(vc, vrhaddq_u8(vrhaddq_u8(vfl, vfr), vrhaddq_u8(vfu, vfd)));
            }

            /* 2b. Zero-ghosting static-only temporal NR:
             *     - Y: 75% cur / 25% prev ONLY where |cur - prev| < 9 (moving pixels = 100% live!)
             *     - U/V: 50% cur / 50% prev ONLY where luma & chroma are BOTH static (zero color trails!) */
            if (use_tnr) {
                uint8x16_t yp_v = vld1q_u8(py_prev + x);
                uint8x16_t dy_t = vabdq_u8(y_out, yp_v);
                y_out = vbslq_u8(vcltq_u8(dy_t, v_tnr_y), vrhaddq_u8(y_out, vrhaddq_u8(y_out, yp_v)), y_out);
                if (!row_chaos) {
                    uint8x16_t up_v = vld1q_u8(pu_prev + x);
                    uint8x16_t vp_v = vld1q_u8(pv_prev + x);
                    uint8x16_t st_y = vcltq_u8(dy_t, v_tnr_yc);
                    uint8x16_t st_u = vandq_u8(st_y, vcltq_u8(vabdq_u8(u_out, up_v), v_tnr_c));
                    uint8x16_t st_v = vandq_u8(st_y, vcltq_u8(vabdq_u8(v_out, vp_v), v_tnr_c));
                    u_out = vbslq_u8(st_u, vrhaddq_u8(u_out, up_v), u_out);
                    v_out = vbslq_u8(st_v, vrhaddq_u8(v_out, vp_v), v_out);
                }
            }
            if (save_tnr) {
                vst1q_u8(py_prev + x, y_out);
                vst1q_u8(pu_prev + x, u_out);
                vst1q_u8(pv_prev + x, v_out);
            }

            /* 3. Post-smooth High-Luma White Desaturation + overflow-free Q7 YUV -> ARGB32 pack:
             *    Preserves 100% pure Yellow (Y=226), smoothly rolls chroma U/V down across
             *    y_out=237..253 so bright white lights can NEVER carry a green/cyan halo! */
            int16x8_t y_lo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y_out)));
            int16x8_t u_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(u_out))), v_128s);
            int16x8_t v_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(v_out))), v_128s);
            int16x8_t s_lo = vminq_s16(vmaxq_s16(vshlq_n_s16(vsubq_s16(vdupq_n_s16(253), y_lo), 2), vdupq_n_s16(0)), vdupq_n_s16(64));
            u_lo = vrshrq_n_s16(vmulq_s16(u_lo, s_lo), 6);
            v_lo = vrshrq_n_s16(vmulq_s16(v_lo, s_lo), 6);
            uint8x8_t r_lo = vqmovun_s16(vaddq_s16(y_lo, vrshrq_n_s16(vmulq_n_s16(v_lo, 181), 7)));
            uint8x8_t g_lo = vqmovun_s16(vsubq_s16(y_lo, vrshrq_n_s16(vaddq_s16(vmulq_n_s16(u_lo, 44), vmulq_n_s16(v_lo, 92)), 7)));
            uint8x8_t b_lo = vqmovun_s16(vaddq_s16(y_lo, vrshrq_n_s16(vmulq_n_s16(u_lo, 228), 7)));

            int16x8_t y_hi = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y_out)));
            int16x8_t u_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(u_out))), v_128s);
            int16x8_t v_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(v_out))), v_128s);
            int16x8_t s_hi = vminq_s16(vmaxq_s16(vshlq_n_s16(vsubq_s16(vdupq_n_s16(253), y_hi), 2), vdupq_n_s16(0)), vdupq_n_s16(64));
            u_hi = vrshrq_n_s16(vmulq_s16(u_hi, s_hi), 6);
            v_hi = vrshrq_n_s16(vmulq_s16(v_hi, s_hi), 6);
            uint8x8_t r_hi = vqmovun_s16(vaddq_s16(y_hi, vrshrq_n_s16(vmulq_n_s16(v_hi, 181), 7)));
            uint8x8_t g_hi = vqmovun_s16(vsubq_s16(y_hi, vrshrq_n_s16(vaddq_s16(vmulq_n_s16(u_hi, 44), vmulq_n_s16(v_hi, 92)), 7)));
            uint8x8_t b_hi = vqmovun_s16(vaddq_s16(y_hi, vrshrq_n_s16(vmulq_n_s16(u_hi, 228), 7)));

            uint8x16x4_t bgra;
            bgra.val[0] = vcombine_u8(b_lo, b_hi);
            bgra.val[1] = vcombine_u8(g_lo, g_hi);
            bgra.val[2] = vcombine_u8(r_lo, r_hi);
            bgra.val[3] = v_alpha;
            vst4q_u8((uint8_t *)&dst[x], bgra);
        }
#else
        const int sp_thr_s = row_chaos ? 14 : 26;
        for (int x = 0; x < CVBS_OUT_W; x++) {
            int yc = yc0[x], yl = yc0[x - 1], yr = yc0[x + 1], yu = yu0[x], yd = yd0[x], yul = yu0[x - 1];
            int ymin = yu < yl ? yu : yl, ymax = yu > yl ? yu : yl;
            if (yd < ymin) ymin = yd; else if (yd > ymax) ymax = yd;
            if (yul < ymin) ymin = yul; else if (yul > ymax) ymax = yul;
            if (yc < ymin - sp_thr_s || yc > ymax + sp_thr_s) yc = median3i(yu, yl, yd);

            int dyl = yl - yc; if (dyl < 0) dyl = -dyl;
            int dyr = yr - yc; if (dyr < 0) dyr = -dyr;
            int dyu = yu - yc; if (dyu < 0) dyu = -dyu;
            int dyd = yd - yc; if (dyd < 0) dyd = -dyd;
            int yf = ((yc << 2) + (dyl < 20 ? yl : yc) + (dyr < 20 ? yr : yc)
                                + (dyu < 20 ? yu : yc) + (dyd < 20 ? yd : yc) + 4) >> 3;
            int ysh = (!row_chaos && (dyl >= 20 || dyr >= 20 || dyu >= 20 || dyd >= 20))
                          ? ((yf - ((yl + yr + yu + yd) >> 2)) >> 2) : 0;
            int yo = yf + ysh - 3; if (yo < 0) yo = 0;
            yo += (yo >> 5); if (yo > 255) yo = 255;

            int uo, vo;
            if (row_chaos) {
                if (u_cup) {
                    uo = median3i(u_cup[x], u_cdn[x], u_cup[x - 1]);
                    vo = median3i(v_cup[x], v_cdn[x], v_cup[x - 1]);
                } else if (use_tnr) {
                    uo = ((int)pu_prev[x] + 128 + 1) >> 1;
                    vo = ((int)pv_prev[x] + 128 + 1) >> 1;
                } else { uo = 128; vo = 128; }
            } else {
                int uc = uc0[x], ul = uc0[x - 1], ur = uc0[x + 1], uu = uu0[x], ud = ud0[x];
                int vc = vc0[x], vl = vc0[x - 1], vr = vc0[x + 1], vu = vu0[x], vd = vd0[x];
                int duu = uc - uu; if (duu < 0) duu = -duu;
                int dud = uc - ud; if (dud < 0) dud = -dud;
                int dvu = vc - vu; if (dvu < 0) dvu = -dvu;
                int dvd = vc - vd; if (dvd < 0) dvd = -dvd;
                if ((duu > 20 && dud > 20) || (dvu > 20 && dvd > 20)) {
                    uc = median3i(uu, ul, ud);
                    vc = median3i(vu, vl, vd);
                }
                int dul = ul - uc; if (dul < 0) dul = -dul;
                int dur = ur - uc; if (dur < 0) dur = -dur;
                duu = uu - uc; if (duu < 0) duu = -duu;
                dud = ud - uc; if (dud < 0) dud = -dud;
                uo = ((uc << 2) + ((dyl < 20 && dul < 26) ? ul : uc) + ((dyr < 20 && dur < 26) ? ur : uc)
                                + ((dyu < 20 && duu < 26) ? uu : uc) + ((dyd < 20 && dud < 26) ? ud : uc) + 4) >> 3;
                int dvl = vl - vc; if (dvl < 0) dvl = -dvl;
                int dvr = vr - vc; if (dvr < 0) dvr = -dvr;
                dvu = vu - vc; if (dvu < 0) dvu = -dvu;
                dvd = vd - vc; if (dvd < 0) dvd = -dvd;
                vo = ((vc << 2) + ((dyl < 20 && dvl < 26) ? vl : vc) + ((dyr < 20 && dvr < 26) ? vr : vc)
                                + ((dyu < 20 && dvu < 26) ? vu : vc) + ((dyd < 20 && dvd < 26) ? vd : vc) + 4) >> 3;
            }
            if (use_tnr) {
                int dy_t = yo - (int)py_prev[x]; if (dy_t < 0) dy_t = -dy_t;
                if (dy_t < 9) yo = (yo * 3 + (int)py_prev[x] + 2) >> 2;
                if (!row_chaos && dy_t < 11) {
                    int du_t = uo - (int)pu_prev[x]; if (du_t < 0) du_t = -du_t;
                    int dv_t = vo - (int)pv_prev[x]; if (dv_t < 0) dv_t = -dv_t;
                    if (du_t < 12) uo = (uo + (int)pu_prev[x] + 1) >> 1;
                    if (dv_t < 12) vo = (vo + (int)pv_prev[x] + 1) >> 1;
                }
            }
            if (save_tnr) {
                py_prev[x] = (uint8_t)yo;
                pu_prev[x] = (uint8_t)uo;
                pv_prev[x] = (uint8_t)vo;
            }
            int s_hi = (253 - yo) << 2;
            if (s_hi < 0) s_hi = 0; else if (s_hi > 64) s_hi = 64;
            int du = ((uo - 128) * s_hi + 32) >> 6;
            int dv = ((vo - 128) * s_hi + 32) >> 6;
            int ro = yo + ((181 * dv + 64) >> 7);
            int go = yo - ((44 * du + 92 * dv + 64) >> 7);
            int bo = yo + ((228 * du + 64) >> 7);
            if (ro < 0) ro = 0; else if (ro > 255) ro = 255;
            if (go < 0) go = 0; else if (go > 255) go = 255;
            if (bo < 0) bo = 0; else if (bo > 255) bo = 255;
            dst[x] = 0xff000000u | ((uint32_t)ro << 16) | ((uint32_t)go << 8) | (uint32_t)bo;
        }
#endif
    }
}

static void tbc_quality_postprocess_band(fm_cvbs_demod_t *d, int active_h,
                                         int out_y0, int out_y1, int pp_y_lo, int pp_y_hi)
{
    if (active_h < 4 || active_h > CVBS_OUT_H_MAX) return;
    if (out_y0 < 0) out_y0 = 0;
    if (out_y1 > active_h) out_y1 = active_h;
    if (pp_y_lo < 0) pp_y_lo = 0;
    if (pp_y_hi > active_h) pp_y_hi = active_h;
    if (out_y1 <= out_y0) return;

    if (!s_prev_owner || (d != s_prev_owner && d->frames_completed > 0u)) {
        s_prev_owner = d;
        s_prev_valid_h = 0;
    }
    int save_tnr = (d == s_prev_owner) ? 1 : 0;
    int use_tnr  = (save_tnr && d->frames_completed > 0u && s_prev_valid_h == active_h) ? 1 : 0;

    /* Clamp left/right borders on overlap rows outside [out_y0..out_y1) too */
    for (int y = pp_y_lo; y < out_y0; y++) {
        uint8_t *py = &s_pp_y[y][PP_PAD], *pu = &s_pp_u[y][PP_PAD], *pv = &s_pp_v[y][PP_PAD];
        py[-1] = py[0]; py[CVBS_OUT_W] = py[CVBS_OUT_W - 1];
        pu[-1] = pu[0]; pu[CVBS_OUT_W] = pu[CVBS_OUT_W - 1];
        pv[-1] = pv[0]; pv[CVBS_OUT_W] = pv[CVBS_OUT_W - 1];
    }
    for (int y = out_y1; y < pp_y_hi; y++) {
        uint8_t *py = &s_pp_y[y][PP_PAD], *pu = &s_pp_u[y][PP_PAD], *pv = &s_pp_v[y][PP_PAD];
        py[-1] = py[0]; py[CVBS_OUT_W] = py[CVBS_OUT_W - 1];
        pu[-1] = pu[0]; pu[CVBS_OUT_W] = pu[CVBS_OUT_W - 1];
        pv[-1] = pv[0]; pv[CVBS_OUT_W] = pv[CVBS_OUT_W - 1];
    }

    tbc_pp_ctx_t pctx = { d, active_h, out_y0, pp_y_lo, pp_y_hi, use_tnr, save_tnr };
    int span = out_y1 - out_y0;
    if (d->parfor && span >= 24) {
        d->parfor(span, tbc_pp_chaos_slice, &pctx);
        d->parfor(span, tbc_pp_yuv_slice,   &pctx);
    } else {
        tbc_pp_chaos_slice(0, span, 0, &pctx);
        tbc_pp_yuv_slice(0, span, 0, &pctx);
    }
    if (save_tnr && out_y1 >= active_h) s_prev_valid_h = active_h;
}

static void tbc_quality_postprocess(fm_cvbs_demod_t *d, int active_h)
{
    tbc_quality_postprocess_band(d, active_h, 0, active_h, 0, active_h);
}

int fm_cvbs_decode_field_tbc_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count)
{
    if (!d || !bb || count < 32768u) return 0;
    /* Whole-field failure codes 21..27 (the strip decoder uses 1..8), so the TBC perf line
     * no longer repeats a stale strip error. */
    d->tbc_last_err = 0;
    d->tbc_last_err_val = 0;

    const float  fs      = (float)(d->sample_rate_hz ? d->sample_rate_hz : 15360000u);
    const double fs_d    = (double)fs;
    const float  us_to_s = fs * 1e-6f;
    const int    sign    = d->invert_fm ? -1 : 1;

    /* 1. Global 256-bin histogram (stride 4) + quick FM click-rate estimate */
    uint32_t hist[256];
    for (int i = 0; i < 256; i++) hist[i] = 0u;
    uint32_t h_total = 0u;
    uint32_t click_hits = 0u, click_chk = 0u;
    for (uint32_t i = 4u; i + 4u < count; i += 4u) {
        int v = (int)bb[i] * sign;
        int b = v + 128;
        if (b < 0) b = 0; else if (b > 255) b = 255;
        hist[b]++;
        h_total++;
        if ((i & 4u) == 0u) {
            int vp = (int)bb[i - 1u] * sign;
            int vn = (int)bb[i + 1u] * sign;
            int dm = v - ((vp + vn) >> 1);
            if (dm > 58 || dm < -58) click_hits++;
            click_chk++;
        }
    }
    if (click_chk > 0u) {
        float cr = (float)click_hits / (float)click_chk;
        d->click_rate = 0.65f * d->click_rate + 0.35f * cr;
    }

    uint32_t t2  = (h_total * 2u)  / 100u;
    uint32_t t98 = (h_total * 98u) / 100u;
    uint32_t acc = 0u;
    float p2 = -64.0f, p98 = 64.0f;
    int got2 = 0, got98 = 0;
    for (int b = 0; b < 256; b++) {
        acc += hist[b];
        if (!got2  && acc >= t2)  { p2  = (float)(b - 128); got2  = 1; }
        if (!got98 && acc >= t98) { p98 = (float)(b - 128); got98 = 1; break; }
    }
    float span = p98 - p2;
    if (span < 18.0f) { d->tbc_last_err = 21; d->tbc_last_err_val = (int)span; return 0; }

    const float sync_thr = p2 + 0.18f * span;
    float span_gate = span;
    if (d->tbc_frame_sync_h > 6.0f && 3.5f * d->tbc_frame_sync_h > span_gate) span_gate = 3.5f * d->tbc_frame_sync_h;

    /* 2. Fast stride-4 block boxcar sync separator (4x fewer iterations on Cortex-A55!) */
    const int box_n = (fs < 12000000.0f) ? 8 : 16;
    const int32_t thr16 = (int32_t)(sync_thr * (float)box_n);
    const int min_hw = (int)(2.2f * us_to_s);
    const int max_hw = (int)(7.8f * us_to_s);

    float edges[TBC_MAX_EDGES];
    int n_edges = 0;

    if (box_n == 16) {
        int32_t blk[4];
        int32_t s16 = 0;
        for (int b = 0; b < 4; b++) {
            int p = b << 2;
            blk[b] = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
            s16 += blk[b];
        }
        int in_low = (s16 < thr16) ? 1 : 0;
        int low_start = 0;
        uint32_t bi = 0u;
        for (uint32_t i = 16u; i + 4u <= count; i += 4u) {
            int32_t b4 = ((int)bb[i] + (int)bb[i + 1u] + (int)bb[i + 2u] + (int)bb[i + 3u]) * sign;
            s16 += b4 - blk[bi];
            blk[bi] = b4;
            bi = (bi + 1u) & 3u;
            int is_low = (s16 < thr16) ? 1 : 0;
            if (__builtin_expect(is_low != in_low, 0)) {
                in_low = is_low;
                if (is_low) {
                    low_start = (int)i;
                } else {
                    int w = (int)i - low_start;
                    if (w >= min_hw && w <= max_hw && n_edges < TBC_MAX_EDGES) {
                        edges[n_edges++] = (float)(low_start - 6);
                    }
                }
            }
        }
    } else {
        int32_t b_prev = ((int)bb[0] + (int)bb[1] + (int)bb[2] + (int)bb[3]) * sign;
        int32_t b_cur  = ((int)bb[4] + (int)bb[5] + (int)bb[6] + (int)bb[7]) * sign;
        int32_t s16 = b_prev + b_cur;
        int in_low = (s16 < thr16) ? 1 : 0;
        int low_start = 0;
        for (uint32_t i = 8u; i + 4u <= count; i += 4u) {
            int32_t b4 = ((int)bb[i] + (int)bb[i + 1u] + (int)bb[i + 2u] + (int)bb[i + 3u]) * sign;
            s16 = b_cur + b4;
            b_cur = b4;
            int is_low = (s16 < thr16) ? 1 : 0;
            if (__builtin_expect(is_low != in_low, 0)) {
                in_low = is_low;
                if (is_low) {
                    low_start = (int)i;
                } else {
                    int w = (int)i - low_start;
                    if (w >= min_hw && w <= max_hw && n_edges < TBC_MAX_EDGES) {
                        edges[n_edges++] = (float)(low_start - 2);
                    }
                }
            }
        }
    }
    const int min_edges_req = (d->frames_completed >= 4u) ? 18 : 25;
    if (n_edges < min_edges_req) { d->tbc_last_err = 22; d->tbc_last_err_val = (int)n_edges; return 0; }

    /* 3. Discontinuity-proof segmented circular-phase PAL vs NTSC consensus
     * Once standard is solidly locked (frames_completed >= 4), test the locked standard FIRST
     * and skip testing the opposite standard if R >= 0.72f (~2x faster!). Also caches winning
     * (L_init, ph_init, R) per segment so Step 4 skips the redundant 5x circular-phase loop! */
    const double L_pal_nom  = fs_d / 15625.0;
    const double L_ntsc_nom = fs_d / 15734.265734265734;

    int seg_sp[TBC_MAX_SEGS], seg_ep[TBC_MAX_SEGS], n_segp = 0;
    int seg_sn[TBC_MAX_SEGS], seg_en[TBC_MAX_SEGS], n_segn = 0;
    double seg_Lp[TBC_MAX_SEGS], seg_php[TBC_MAX_SEGS]; float seg_Rp[TBC_MAX_SEGS];
    double seg_Ln[TBC_MAX_SEGS], seg_phn[TBC_MAX_SEGS]; float seg_Rn[TBC_MAX_SEGS];
    float Rp = -1.0f, Rn = -1.0f;

    if (d->force_std == CVBS_STD_PAL) {
        Rp = tbc_eval_segmented_R(edges, n_edges, L_pal_nom, seg_sp, seg_ep, &n_segp, seg_Lp, seg_php, seg_Rp);
    } else if (d->force_std == CVBS_STD_NTSC) {
        Rn = tbc_eval_segmented_R(edges, n_edges, L_ntsc_nom, seg_sn, seg_en, &n_segn, seg_Ln, seg_phn, seg_Rn);
    } else if (d->frames_completed >= 4u && d->detected_std == CVBS_STD_PAL) {
        Rp = tbc_eval_segmented_R(edges, n_edges, L_pal_nom, seg_sp, seg_ep, &n_segp, seg_Lp, seg_php, seg_Rp);
        if (Rp < 0.72f)
            Rn = tbc_eval_segmented_R(edges, n_edges, L_ntsc_nom, seg_sn, seg_en, &n_segn, seg_Ln, seg_phn, seg_Rn);
    } else if (d->frames_completed >= 4u && d->detected_std == CVBS_STD_NTSC) {
        Rn = tbc_eval_segmented_R(edges, n_edges, L_ntsc_nom, seg_sn, seg_en, &n_segn, seg_Ln, seg_phn, seg_Rn);
        if (Rn < 0.72f)
            Rp = tbc_eval_segmented_R(edges, n_edges, L_pal_nom, seg_sp, seg_ep, &n_segp, seg_Lp, seg_php, seg_Rp);
    } else {
        Rp = tbc_eval_segmented_R(edges, n_edges, L_pal_nom, seg_sp, seg_ep, &n_segp, seg_Lp, seg_php, seg_Rp);
        Rn = tbc_eval_segmented_R(edges, n_edges, L_ntsc_nom, seg_sn, seg_en, &n_segn, seg_Ln, seg_phn, seg_Rn);
    }

    int is_pal;
    float best_R;
    int *seg_s, *seg_e, n_raw_segs;
    double *seg_L_arr, *seg_ph_arr;
    float  *seg_R_arr;
    if (d->force_std == CVBS_STD_PAL) {
        is_pal = 1; best_R = Rp; seg_s = seg_sp; seg_e = seg_ep; n_raw_segs = n_segp;
        seg_L_arr = seg_Lp; seg_ph_arr = seg_php; seg_R_arr = seg_Rp;
    } else if (d->force_std == CVBS_STD_NTSC) {
        is_pal = 0; best_R = Rn; seg_s = seg_sn; seg_e = seg_en; n_raw_segs = n_segn;
        seg_L_arr = seg_Ln; seg_ph_arr = seg_phn; seg_R_arr = seg_Rn;
    } else {
        float tie = (d->detected_std == CVBS_STD_PAL) ? 0.015f : -0.015f;
        if (Rp + tie >= Rn) {
            is_pal = 1; best_R = Rp; seg_s = seg_sp; seg_e = seg_ep; n_raw_segs = n_segp;
            seg_L_arr = seg_Lp; seg_ph_arr = seg_php; seg_R_arr = seg_Rp;
        } else {
            is_pal = 0; best_R = Rn; seg_s = seg_sn; seg_e = seg_en; n_raw_segs = n_segn;
            seg_L_arr = seg_Ln; seg_ph_arr = seg_phn; seg_R_arr = seg_Rn;
        }
    }
    const float min_best_R = (d->frames_completed >= 4u) ? 0.28f : 0.36f;
    if (best_R < min_best_R) { d->tbc_last_err = 23; d->tbc_last_err_val = (int)(best_R * 1000.0f); return 0; }

    const double L_nom     = is_pal ? L_pal_nom : L_ntsc_nom;
    const int field_lines  = is_pal ? 312 : 262;
    const int active_h     = is_pal ? 288 : 240;

    /* 4. Per-segment 2-pass OLS flywheel fit & LM1881 broad V-sync scan */
    tbc_seg_t segs[TBC_MAX_SEGS];
    int n_vsegs = 0;
    const int act_off0 = (int)(14.0f * us_to_s);
    const int act_off1 = (int)(58.0f * us_to_s);

    for (int rs = 0; rs < n_raw_segs; rs++) {
        int s0 = seg_s[rs], s1 = seg_e[rs];
        int len = s1 - s0;
        if (len < 18) continue;

        float  br      = seg_R_arr[rs];
        double L_init  = seg_L_arr[rs];
        double ph_init = seg_ph_arr[rs];
        const float min_seg_R = (d->frames_completed >= 4u) ? 0.30f : 0.40f;
        if (br < min_seg_R) continue;

        double t_phase = (ph_init >= 0.0 ? ph_init : ph_init + TWO_PI_D) * L_init / TWO_PI_D;
        double t0 = t_phase;
        double L_exact = L_init;
        int n_inl = 0;

        for (int pass = 0; pass < 2; pass++) {
            double max_res = (pass == 0) ? (0.06 * L_init) : 18.0;
            double s_1 = 0.0, s_n = 0.0, s_nn = 0.0, s_e = 0.0, s_ne = 0.0;
            int cnt = 0;
            for (int k = s0; k < s1; k++) {
                double e = (double)edges[k];
                double nd = (e - t0) / L_exact;
                int ni = (nd >= 0.0) ? (int)(nd + 0.5) : (int)(nd - 0.5);
                double res = e - (t0 + (double)ni * L_exact);
                if (res < 0.0) res = -res;
                if (res < max_res) {
                    double nf = (double)ni;
                    s_1  += 1.0; s_n += nf; s_nn += nf * nf; s_e += e; s_ne += nf * e;
                    cnt++;
                }
            }
            double denom = s_1 * s_nn - s_n * s_n;
            if (cnt < 16 || denom <= 1e-6) {
                if (pass == 0) { n_inl = 0; break; }
                break;
            }
            L_exact = (s_1 * s_ne - s_n * s_e) / denom;
            t0      = (s_e - L_exact * s_n) / s_1;
            n_inl   = cnt;
        }
        if (n_inl < 16 || L_exact < L_nom * 0.985 || L_exact > L_nom * 1.015) continue;

        /* Strict segment sample bounds: NEVER straddle a hardware DMA pause!
         * Also prevent seg[rs] from swallowing a post-pause V-sync gap before edges[s1]. */
        double blo = 24.0;
        if (rs > 0) {
            double prev_end = (double)edges[s0 - 1] + 1.2 * L_exact;
            double cur_beg  = (double)edges[s0] - 16.0;
            /* If a V-sync gap (> 3 lines) sits right before edges[s0], let seg[rs] scan up to
             * 8 lines before edges[s0] (but never crossing prev_end) to catch that V-sync! */
            if (cur_beg - prev_end > 3.0 * L_exact) {
                double vs_look = (double)edges[s0] - 8.5 * L_exact;
                blo = (vs_look > prev_end) ? vs_look : prev_end;
            } else {
                blo = cur_beg;
            }
        }
        double bhi = (double)count - 24.0;
        if (rs < n_raw_segs - 1) {
            /* Stop strictly BEFORE the last pre-pause edge's active video so no rendered line
             * ever straddles the 6 ms hardware DMA pause boundary (eliminates chroma rainbow seam). */
            double lim_next = (double)edges[s1] - L_exact - 16.0;
            double lim_last = (double)edges[s1 - 1] - 16.0;
            bhi = (lim_next < lim_last) ? lim_next : lim_last;
            if (bhi < blo + 2.0 * L_exact) bhi = (double)edges[s1 - 1] + 16.0;
        }
        if (blo < 24.0) blo = 24.0;
        if (bhi > (double)count - 24.0) bhi = (double)count - 24.0;

        while (t0 < blo) t0 += L_exact;
        while (t0 - L_exact >= blo) t0 -= L_exact;
        int n_lines = (int)((bhi - t0) / L_exact);
        if (n_lines > TBC_MAX_LINES) n_lines = TBC_MAX_LINES;
        if (n_lines < 16) continue;

        tbc_seg_t *sg = &segs[n_vsegs++];
        sg->edge_s   = s0;
        sg->edge_e   = s1;
        sg->bound_lo = blo;
        sg->bound_hi = bhi;
        sg->t0       = t0;
        sg->L_exact  = L_exact;
        sg->n_lines  = n_lines;
        sg->best_R   = br;
        sg->vs_sum   = 0.0f;
        sg->vs_cent  = 0.0f;
        sg->has_vs   = 0;
        sg->has_orig = 0;
        sg->vs_orig  = 0;

        /* Fast stride-16/8 LM1881 broad-pulse duty scan stored in sg->duty[] (reused in render!).
         * Uses strict sync-tip threshold (p2 + 0.14*span) so 0 IRE black active video NEVER fools V-sync! */
        float *duty = sg->duty;
        const int iL = (int)(L_exact + 0.5);
        const int dstep = (fs < 12000000.0f) ? 8 : 16;
        const int32_t vs_thr4 = (int32_t)((p2 + 0.14f * span) * 4.0f);
        for (int m = 0; m < n_lines; m++) {
            int p0 = (int)(t0 + (double)m * L_exact + 0.5);
            int low_cnt = 0, tot_cnt = 0;
            for (int k = 0; k + 4 < iL && p0 + k + 4 < (int)count; k += dstep) {
                int p = p0 + k;
                int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
                if (v4 < vs_thr4) low_cnt++;
                tot_cnt++;
            }
            duty[m] = (tot_cnt > 0) ? ((float)low_cnt / (float)tot_cnt) : 0.0f;
        }

        float best_vsum = 0.0f, best_vcent = 0.0f, best_vpeak = 0.0f;
        int best_vlen = 0, best_m0 = -1;
        for (int m = 0; m < n_lines; m++) {
            if (duty[m] > 0.30f) {
                float vsum = 0.0f, wsum = 0.0f, vpk = 0.0f;
                int len_v = 0, j = m;
                while (j < n_lines) {
                    if (duty[j] > 0.30f) {
                        vsum += duty[j]; wsum += (float)j * duty[j];
                        if (duty[j] > vpk) vpk = duty[j];
                        len_v++; j++;
                    } else if (j + 1 < n_lines && duty[j + 1] > 0.30f && len_v < 5) {
                        len_v++; j++;
                    } else {
                        break;
                    }
                }
                if (len_v >= 2 && len_v <= 6 && vpk >= 0.55f &&
                    (best_vsum < 1.80f ? (vsum > best_vsum) : (vsum > best_vsum + 0.30f))) {
                    best_vsum  = vsum;
                    best_vcent = wsum / (vsum + 1e-6f);
                    best_vpeak = vpk;
                    best_vlen  = len_v;
                    best_m0    = m;
                }
                m = j;
            }
        }
        sg->vs_parity = -1;
        if (best_vsum >= 1.25f && best_vpeak >= 0.55f && best_vlen >= 2 && best_vlen <= 6) {
            int meas_par = tbc_measure_vsync_parity(bb, count, sign, t0, L_exact, n_lines,
                                                    best_m0, best_vlen, vs_thr4, dstep, is_pal);
            /* Parity-centered broad-pulse centroid puts even (0.0H) and odd (0.5H) fields at
             * exact 0.50-line rounding margin and exact +0.5 field-line interlaced offset! */
            /* PAL: row 0 = line 23/336 (BT.601). The old 3.80/3.20/3.50 put rows 0-1 on blanking lines 21-22 and cropped 309-310. */
            float vs_nom_cent = (meas_par == 0) ? (is_pal ? 1.80f : 5.00f)
                              : (meas_par == 1) ? (is_pal ? 1.20f : 4.50f)
                                                : (is_pal ? 1.50f : 4.50f);
            float orig_f = best_vcent - vs_nom_cent;
            sg->vs_sum    = best_vsum;
            sg->vs_cent   = best_vcent;
            sg->has_vs    = 1;
            sg->has_orig  = 1;
            sg->vs_orig   = (orig_f >= 0.0f) ? (int)(orig_f + 0.5f) : (int)(orig_f - 0.5f);
            sg->vs_parity = meas_par;
            sg->min_dark_sum = 0.0f;
            sg->dark_orig    = 0;
        } else {
            /* Dark-VBI fallback per segment (computed ONLY when broad V-sync was not seen!) */
            float act_mean[TBC_MAX_LINES];
            for (int m = 0; m < n_lines; m++) {
                int p0 = (int)(t0 + (double)m * L_exact + 0.5);
                int32_t asum = 0; int acnt = 0;
                for (int k = act_off0; k < act_off1 && k < iL && p0 + k < (int)count; k += 16) {
                    asum += (int)bb[p0 + k] * sign;
                    acnt++;
                }
                act_mean[m] = (acnt > 0) ? ((float)asum / (float)acnt) : 0.0f;
            }
            int span_m = (n_lines < field_lines) ? n_lines : field_lines;
            int dark_w = is_pal ? 22 : 19;
            if (dark_w > span_m) dark_w = span_m;
            float min_dark = 1e9f;
            int min_start = 0;
            for (int s = 0; s < span_m; s++) {
                float acc_d = 0.0f;
                for (int k = 0; k < dark_w; k++) acc_d += act_mean[(s + k) % span_m];
                if (acc_d < min_dark) { min_dark = acc_d; min_start = s; }
            }
            sg->min_dark_sum = min_dark;
            sg->dark_orig    = min_start;
        }
    }

    if (n_vsegs == 0) { d->tbc_last_err = 24; d->tbc_last_err_val = 0; return 0; }

    /* Anchor primary V-sync segment; if none had broad V-sync, fall back to longest segment's dark VBI */
    int primary_s = -1;
    float best_vsum_all = 0.0f;
    for (int s = 0; s < n_vsegs; s++) {
        if (segs[s].has_vs && segs[s].vs_sum > best_vsum_all) {
            best_vsum_all = segs[s].vs_sum;
            primary_s = s;
        }
    }
    int vs_found = 0;
    if (primary_s >= 0) {
        vs_found = 1;
        d->vsync_count++;
    } else {
        /* Once locked, NEVER guess vertical origin via dark-VBI when a pause swallowed V-sync:
         * returning 0 cleanly holds the previous crisp frame (~4-8 ms until real V-sync arrives)
         * and makes bottom-OSD vertical roll mathematically impossible! */
        if (d->frames_completed > 0u) {
            d->tbc_last_nsegs = n_vsegs;
            d->tbc_has_vsync  = 0;
            d->tbc_last_err = 25; d->tbc_last_err_val = n_vsegs; return 0;
        }
        int max_l = -1;
        for (int s = 0; s < n_vsegs; s++) {
            if (segs[s].n_lines > max_l) { max_l = segs[s].n_lines; primary_s = s; }
        }
        segs[primary_s].has_orig = 1;
        segs[primary_s].vs_orig  = segs[primary_s].dark_orig;
    }

    /* Propagate exact vertical origin across verified Sparrow2 DMA pauses:
     *   - 6.0000 ms (737,280 B @ dup2=0, tol +-0.025 line)
     *   - 3.0000 ms (737,280 B @ dup2=1, tol +-0.020 line)
     *   - 10.600/10.667 ms SHARERAM ring wrap (tol +-0.020 line)
     * All 3 are well separated mod L_exact on both NTSC and PAL (0% aliasing!). */
    const double pause_6ms  = fs_d * 0.006;
    const double pause_3ms  = fs_d * 0.003;
    const double pause_ring = fs_d * ((fs < 12000000.0f) ? (162816.0 / 15360000.0) : (163840.0 / 15360000.0));
    const double pauses[3]  = { pause_6ms, pause_3ms, pause_ring };
    const double ptols[3]   = { 0.025,     0.020,     0.020 };
    for (int s = primary_s + 1; s < n_vsegs; s++) {
        if (segs[s].has_orig || !segs[s - 1].has_orig) continue;
        double L_avg   = 0.5 * (segs[s - 1].L_exact + segs[s].L_exact);
        double t_end_a = segs[s - 1].t0 + (double)(segs[s - 1].n_lines - 1) * segs[s - 1].L_exact;
        double dt_buf  = segs[s].t0 - t_end_a;
        for (int pi = 0; pi < 3; pi++) {
            double dl_f = (dt_buf + pauses[pi]) / L_avg;
            int    dl_i = (dl_f >= 0.0) ? (int)(dl_f + 0.5) : (int)(dl_f - 0.5);
            double err  = dl_f - (double)dl_i;
            if (err < 0.0) err = -err;
            if (err < ptols[pi]) {
                int fl_b0 = (segs[s - 1].n_lines - 1 - segs[s - 1].vs_orig + dl_i) % field_lines;
                if (fl_b0 < 0) fl_b0 += field_lines;
                segs[s].vs_orig  = (-fl_b0) % field_lines;
                if (segs[s].vs_orig < 0) segs[s].vs_orig += field_lines;
                segs[s].has_orig = 1;
                break;
            }
        }
    }
    for (int s = primary_s - 1; s >= 0; s--) {
        if (segs[s].has_orig || !segs[s + 1].has_orig) continue;
        double L_avg   = 0.5 * (segs[s].L_exact + segs[s + 1].L_exact);
        double t_end_a = segs[s].t0 + (double)(segs[s].n_lines - 1) * segs[s].L_exact;
        double dt_buf  = segs[s + 1].t0 - t_end_a;
        for (int pi = 0; pi < 3; pi++) {
            double dl_f = (dt_buf + pauses[pi]) / L_avg;
            int    dl_i = (dl_f >= 0.0) ? (int)(dl_f + 0.5) : (int)(dl_f - 0.5);
            double err  = dl_f - (double)dl_i;
            if (err < 0.0) err = -err;
            if (err < ptols[pi]) {
                int fl_a_last = (0 - segs[s + 1].vs_orig - dl_i) % field_lines;
                if (fl_a_last < 0) fl_a_last += field_lines;
                segs[s].vs_orig  = (segs[s].n_lines - 1 - fl_a_last) % field_lines;
                if (segs[s].vs_orig < 0) segs[s].vs_orig += field_lines;
                segs[s].has_orig = 1;
                break;
            }
        }
    }

    /* Guard against half-stale checkerboard tears: if DMA overruns shattered this field into
     * multiple segments and verified segments cover < 50% of active video, return 0 cleanly BEFORE
     * touching d->fb[] instead of overwriting only half the screen with a new frame! */
    if (d->frames_completed >= 4u && n_vsegs > 1) {
        const int first_act_chk = is_pal ? 23 : 20;
        uint8_t cov[CVBS_OUT_H_MAX];
        for (int y = 0; y < active_h; y++) cov[y] = 0u;
        int cov_cnt = 0;
        for (int s = 0; s < n_vsegs; s++) {
            if (!segs[s].has_orig) continue;
            for (int m = 0; m < segs[s].n_lines; m++) {
                int fl = (m - segs[s].vs_orig) % field_lines;
                if (fl < 0) fl += field_lines;
                int y = fl - first_act_chk;
                if (y >= 0 && y < active_h && !cov[y]) { cov[y] = 1u; cov_cnt++; }
            }
        }
        if (cov_cnt < (active_h >> 1)) {
            d->tbc_last_nsegs = n_vsegs;
            d->tbc_has_vsync  = 0;
            d->tbc_last_err = 26; d->tbc_last_err_val = (int)cov_cnt; return 0;
        }
    }

    /* Snapshot previous completed field BEFORE overwriting d->fb and updating parity */
    deint_snapshot_before_write(d);
    tbc_update_field_parity(d, vs_found ? segs[primary_s].vs_parity : -1);

    /* Update demod metadata */
    d->detected_std      = is_pal ? CVBS_STD_PAL : CVBS_STD_NTSC;
    d->nom_line_samples  = (float)segs[primary_s].L_exact;
    d->meas_line_samples = (float)segs[primary_s].L_exact;
    d->out_h             = active_h;

    /* 5. Render primary V-sync segment FIRST, then any verified 6.000 ms-aligned sibling segments! */
    uint8_t row_written[CVBS_OUT_H_MAX];
    for (int y = 0; y < active_h; y++) row_written[y] = 0u;

    uint32_t total_locked = 0u;
    uint32_t total_color_lines = 0u;
    int      any_color_ok = 0;
    float    max_u_amp = 0.0f;
    float    prim_sh = span * 0.2857f, prim_blank = sync_thr + 0.5f * prim_sh;

    const int tbc_fly = (d->click_rate > 0.020f || best_R < 0.70f) ? 1 : 0;
    tbc_render_segment_band(d, bb, count, sign, is_pal, span_gate, sync_thr,
                            &segs[primary_s], segs[primary_s].duty,
                            0, active_h, 0, row_written,
                            &total_locked, &total_color_lines, &any_color_ok, &max_u_amp,
                            &prim_sh, &prim_blank, (double *)0, (double *)0, 12, (int *)0, tbc_fly);

    for (int s = 0; s < n_vsegs; s++) {
        if (s == primary_s || !segs[s].has_orig) continue;
        tbc_render_segment_band(d, bb, count, sign, is_pal, span_gate, sync_thr,
                                &segs[s], segs[s].duty,
                                0, active_h, 0, row_written,
                                &total_locked, &total_color_lines, &any_color_ok, &max_u_amp,
                                (float *)0, (float *)0, (double *)0, (double *)0, 12, (int *)0, 0);
    }

    if (total_locked < 20u) { d->tbc_last_err = 27; d->tbc_last_err_val = (int)total_locked; return 0; }

    /* Fill 1..3-row narrow missing gaps using causal 2D median from [top, left, bottom/top-left];
     * leave >= 4-row gaps retaining crisp previous-field pixels from d->fb[]. */
    if (d->video_mode == CVBS_VMODE_QUALITY) {
        int y = 0;
        while (y < active_h) {
            if (row_written[y]) { y++; continue; }
            int gap_s = y;
            while (y < active_h && !row_written[y]) y++;
            int gap_len = y - gap_s;
            if (gap_len <= 3) {
                const int has_top = (gap_s > 0) ? 1 : 0;
                const int has_bot = (y < active_h) ? 1 : 0;
                if (has_top || has_bot) {
                    const uint8_t *by = has_bot ? &s_pp_y[y][PP_PAD] : (const uint8_t *)0;
                    const uint8_t *bu = has_bot ? &s_pp_u[y][PP_PAD] : (const uint8_t *)0;
                    const uint8_t *bv = has_bot ? &s_pp_v[y][PP_PAD] : (const uint8_t *)0;
                    for (int gy = gap_s; gy < y; gy++) {
                        const uint8_t *ty = (gy > 0) ? &s_pp_y[gy - 1][PP_PAD] : by;
                        const uint8_t *tu = (gy > 0) ? &s_pp_u[gy - 1][PP_PAD] : bu;
                        const uint8_t *tv = (gy > 0) ? &s_pp_v[gy - 1][PP_PAD] : bv;
                        uint8_t *dy = &s_pp_y[gy][PP_PAD];
                        uint8_t *du = &s_pp_u[gy][PP_PAD];
                        uint8_t *dv = &s_pp_v[gy][PP_PAD];
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            int yt = ty[x], yl = (x > 0) ? dy[x - 1] : yt, y3 = has_bot ? by[x] : ((x > 0) ? ty[x - 1] : yt);
                            int ut = tu[x], ul = (x > 0) ? du[x - 1] : ut, u3 = has_bot ? bu[x] : ((x > 0) ? tu[x - 1] : ut);
                            int vt = tv[x], vl = (x > 0) ? dv[x - 1] : vt, v3 = has_bot ? bv[x] : ((x > 0) ? tv[x - 1] : vt);
                            dy[x] = (uint8_t)median3i(yt, yl, y3);
                            du[x] = (uint8_t)median3i(ut, ul, u3);
                            dv[x] = (uint8_t)median3i(vt, vl, v3);
                        }
                    }
                }
            } else {
                /* >= 4-row gap: unpack previous-field crisp pixels into planar Y/U/V */
                for (int gy = gap_s; gy < y; gy++) {
                    tbc_unpack_row_argb_to_yuv(&d->fb[gy * CVBS_OUT_W], gy);
                }
            }
        }
        tbc_quality_postprocess(d, active_h);
    } else {
        int y = 0;
        while (y < active_h) {
            if (row_written[y]) { y++; continue; }
            int gap_s = y;
            while (y < active_h && !row_written[y]) y++;
            int gap_len = y - gap_s;
            if (gap_len <= 3) {
                const int has_top = (gap_s > 0) ? 1 : 0;
                const int has_bot = (y < active_h) ? 1 : 0;
                if (has_top || has_bot) {
                    const uint32_t *bot_row = has_bot ? &d->fb[y * CVBS_OUT_W] : (const uint32_t *)0;
                    for (int gy = gap_s; gy < y; gy++) {
                        const uint32_t *top_row = (gy > 0) ? &d->fb[(gy - 1) * CVBS_OUT_W] : bot_row;
                        uint32_t *dst_row = &d->fb[gy * CVBS_OUT_W];
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            uint32_t pt  = top_row[x];
                            uint32_t pl  = (x > 0) ? dst_row[x - 1] : pt;
                            uint32_t p3  = has_bot ? bot_row[x] : ((x > 0) ? top_row[x - 1] : pt);
                            dst_row[x] = median3_argb(pt, pl, p3);
                        }
                    }
                }
            }
        }
    }

    d->hsync_count       += total_locked;
    d->color_lines_count += total_color_lines;
    d->color_locked       = any_color_ok;
    d->last_burst_amp     = max_u_amp * max_u_amp;
    d->frames_completed++;
    d->est_snr_db         = (float)vs_found * 10.0f + best_R * 20.0f;

    /* Export exact post-pause lock geometry from the LAST verified segment (closest to the live
     * stream edge!) so even fields straddling a 6.000 ms Sparrow2 TDD pause enter STRIP4 immediately!
     * If an unlocked pause landed AFTER last_ok near the tail, mark tbc_last_seg_lo = -1.0 so
     * STRIP4 never enters with a stale pre-pause phase. */
    int last_ok = primary_s;
    for (int s = n_vsegs - 1; s >= 0; s--) {
        if (segs[s].has_orig && segs[s].n_lines >= 8) {
            last_ok = s;
            break;
        }
    }
    int tail_clean = (last_ok == n_vsegs - 1 &&
                      ((double)count - segs[last_ok].bound_hi) <= 14.0 * segs[last_ok].L_exact) ? 1 : 0;
    d->tbc_L_exact        = segs[last_ok].L_exact;
    d->tbc_vsync_off      = segs[last_ok].t0 + (double)segs[last_ok].vs_orig * segs[last_ok].L_exact;
    d->tbc_last_seg_lo    = tail_clean ? segs[last_ok].bound_lo : -1.0;
    d->tbc_sync_thr       = sync_thr;
    d->tbc_span           = span_gate;
    d->tbc_frame_sync_h   = prim_sh;
    d->tbc_frame_blank    = prim_blank;
    d->tbc_best_R         = best_R;
    d->tbc_last_nsegs     = n_vsegs;
    d->tbc_has_vsync      = (vs_found && segs[last_ok].has_orig && best_R >= 0.55f) ? 1 : 0;
    return 1;
}

/* Quick half-line broad V-sync detector in [scan_lo .. count): returns 1 if >= 3 consecutive
 * 0.5H windows sit deep in sync-tip (< sync_thr - 0.04*span), proving a pause landed in VBI! */
static int tbc_has_broad_vsync(const int8_t *bb, int count_i, int sign, float fs,
                               int scan_lo, double L_exact, float sync_thr, float span)
{
    const int half_L = (int)(0.5 * L_exact + 0.5);
    if (half_L < 64 || count_i - scan_lo < half_L * 3) return 0;
    const int dstep = (fs < 12000000.0f) ? 8 : 16;
    const int32_t thr4 = (int32_t)((sync_thr - 0.04f * span) * 4.0f);
    int run = 0;
    for (int p0 = scan_lo; p0 + half_L <= count_i; p0 += half_L) {
        int lo = 0, tot = 0;
        for (int k = 0; k + 4 < half_L; k += dstep) {
            int p = p0 + k;
            int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
            if (v4 < thr4) lo++;
            tot++;
        }
        if (tot > 0 && lo * 2 > tot) {
            if (++run >= 3) return 1;
        } else {
            run = 0;
        }
    }
    return 0;
}

/* Fast (<0.20 ms) wide-aperture, jitter-immune pause phase tracker for streaming strip TBC.
 * Unlike a narrow +-15-sample fixed-offset search (which misses pauses with +-1.5..4 us hardware
 * DMA/L1C2 jitter), this extracts REAL post-pause H-sync edges directly via boxcar width gating,
 * locks circular consensus phase (R >= 0.78, >= 5 sync-height-verified edges) to +-0.1 sample,
 * and anchors vertical line origin via either:
 *   (A) Direct post-pause broad V-sync pulse with parity-centered vs_nom_cent (0-jitter!), or
 *   (B) Exact 6.0000 ms overrun snap (kp=1, +-24 samp) OR 10.6667 ms SHARERAM ring wrap (+-20 samp)! */
static int tbc_track_pause_exact(const int8_t *bb, uint32_t count, int sign, float fs,
                                 int is_pal, double L_exact, float sync_thr, float span,
                                 double v_rel_in, int scan_start_sample,
                                 double *out_v_rel, int *out_diag_err)
{
    const int count_i = (int)count;
    const float us_to_s = fs * 1e-6f;
    const int e_win = (fs < 9000000.0f) ? 8 : ((fs < 12000000.0f) ? 11 : 15);
    const int e_box = (fs < 12000000.0f) ? 2 : 4;
    const float e_inv = (fs < 12000000.0f) ? 0.25f : 0.125f;
    const float e_maxd = (float)e_win - 1.5f;
    const int st0 = (int)(0.9f * us_to_s);
    const int st1 = (int)(3.8f * us_to_s);
    const int bp0 = (int)(5.2f * us_to_s);
    const int bp1 = (int)(8.6f * us_to_s);
    const float inv_st = 1.0f / (float)(st1 - st0);
    const float inv_bp = 1.0f / (float)(bp1 - bp0);
    const float sh_lo = span * 0.12f, sh_hi = span * 0.52f;
    /* min_hw = 3.1 us strictly REJECTS 2.35 us 0.5H equalizing pulses while passing all 4.7 us H-syncs! */
    const int min_hw = (int)(3.1f * us_to_s);
    const int max_hw = (int)(7.6f * us_to_s);
    const double pause_6ms  = (double)fs * 0.006;
    const double pause_3ms  = (double)fs * 0.003;
    const double pause_ring = (double)fs * ((fs < 12000000.0f) ? (162816.0 / 15360000.0) : (163840.0 / 15360000.0));

    int scan_lo = scan_start_sample;
    if (scan_lo < 16) scan_lo = 16;
    scan_lo &= ~7;
    if (count_i - scan_lo < (int)(5.5 * L_exact)) {
        if (out_diag_err && tbc_has_broad_vsync(bb, count_i, sign, fs, scan_lo, L_exact, sync_thr, span)) {
            *out_diag_err = 999;
        }
        return 0;
    }

    /* Step 1: Extract real H-sync falling edges in [scan_lo .. count) via fast boxcar width gate */
    float pe[128];
    int n_pe = 0;
    if (fs >= 12000000.0f) {
        const int32_t thr16 = (int32_t)(sync_thr * 16.0f);
        int32_t b_cur = 0;
        for (int k = 0; k < 8; k++) b_cur += (int)bb[scan_lo + k] * sign;
        int32_t s16 = b_cur * 2;
        int in_low = (s16 < thr16) ? 1 : 0;
        int low_start = scan_lo;
        for (int i = scan_lo + 8; i + 8 <= count_i; i += 8) {
            int32_t b8 = ((int)bb[i]     + (int)bb[i + 1] + (int)bb[i + 2] + (int)bb[i + 3] +
                          (int)bb[i + 4] + (int)bb[i + 5] + (int)bb[i + 6] + (int)bb[i + 7]) * sign;
            s16 = b_cur + b8;
            b_cur = b8;
            int is_low = (s16 < thr16) ? 1 : 0;
            if (__builtin_expect(is_low != in_low, 0)) {
                in_low = is_low;
                if (is_low) {
                    low_start = i;
                } else {
                    int w = i - low_start;
                    if (w >= min_hw && w <= max_hw && n_pe < 128) {
                        pe[n_pe++] = (float)(low_start - 4);
                    }
                }
            }
        }
    } else {
        const int32_t thr8 = (int32_t)(sync_thr * 8.0f);
        int32_t b_cur = ((int)bb[scan_lo] + (int)bb[scan_lo + 1] +
                         (int)bb[scan_lo + 2] + (int)bb[scan_lo + 3]) * sign;
        int32_t s8 = b_cur * 2;
        int in_low = (s8 < thr8) ? 1 : 0;
        int low_start = scan_lo;
        for (int i = scan_lo + 4; i + 4 <= count_i; i += 4) {
            int32_t b4 = ((int)bb[i] + (int)bb[i + 1] + (int)bb[i + 2] + (int)bb[i + 3]) * sign;
            s8 = b_cur + b4;
            b_cur = b4;
            int is_low = (s8 < thr8) ? 1 : 0;
            if (__builtin_expect(is_low != in_low, 0)) {
                in_low = is_low;
                if (is_low) {
                    low_start = i;
                } else {
                    int w = i - low_start;
                    if (w >= min_hw && w <= max_hw && n_pe < 128) {
                        pe[n_pe++] = (float)(low_start - 2);
                    }
                }
            }
        }
    }
    if (n_pe < 5) {
        if (out_diag_err && tbc_has_broad_vsync(bb, count_i, sign, fs, scan_lo, L_exact, sync_thr, span)) {
            *out_diag_err = 999;
        }
        return 0;
    }

    /* Step 2: Take the LAST phase-contiguous post-pause segment and compute exact sub-sample phase */
    int seg_s[TBC_MAX_SEGS], seg_e[TBC_MAX_SEGS];
    int n_segs = tbc_segment_edges(pe, n_pe, L_exact, seg_s, seg_e);
    int use_s = -1;
    for (int s = n_segs - 1; s >= 0; s--) {
        if (seg_e[s] - seg_s[s] >= 5) { use_s = s; break; }
    }
    if (use_s < 0) {
        if (out_diag_err && tbc_has_broad_vsync(bb, count_i, sign, fs, scan_lo, L_exact, sync_thr, span)) {
            *out_diag_err = 999;
        }
        return 0;
    }
    const float *se = &pe[seg_s[use_s]];
    int slen = seg_e[use_s] - seg_s[use_s];

    double phi = 0.0;
    float R = tbc_eval_circ_R_strided(se, slen, L_exact, 1, &phi);
    if (R < 0.78f) {
        if (out_diag_err && tbc_has_broad_vsync(bb, count_i, sign, fs, scan_lo, L_exact, sync_thr, span)) {
            *out_diag_err = 999;
        }
        return 0;
    }

    double ph_off = phi * L_exact / TWO_PI_D;
    if (ph_off < 0.0) ph_off += L_exact;
    /* Anchor t_base near the first edge of the post-pause segment */
    double first_e = (double)se[0];
    int k0 = (int)((first_e - ph_off) / L_exact + 0.5);
    double t_base = ph_off + (double)k0 * L_exact;
    while (t_base < (double)(scan_lo + e_win + e_box + 4)) t_base += L_exact;

    int max_lines = (int)(((double)(count_i - bp1 - e_win - 6) - t_base) / L_exact) + 1;
    if (max_lines > 72) max_lines = 72;
    if (max_lines < 5) return 0;

    /* Sub-sample edge refinement & sync-tip/back-porch verification on post-pause grid */
    int locked = 0, run_cur = 0, run_max = 0;
    double err_sum = 0.0;
    for (int m = 0; m < max_lines; m++) {
        double t_pred = t_base + (double)m * L_exact;
        int center = (int)(t_pred + 0.5);
        if (center < e_win + e_box + 4 || center + bp1 + e_win + 4 >= count_i) continue;
        int p0 = center - e_win;
        int32_t acc = 0;
        for (int j = -e_box; j < e_box; j++) acc += (int)bb[p0 + j] * sign;
        float prev_b = (float)acc * e_inv;
        float best_dist = 1e9f, best_edge = (float)t_pred;
        int found = 0;
        for (int k = -e_win + 1; k <= e_win; k++) {
            int p = center + k;
            acc += ((int)bb[p + e_box - 1] - (int)bb[p - e_box - 1]) * sign;
            float cur_b = (float)acc * e_inv;
            if (prev_b >= sync_thr && cur_b < sync_thr) {
                float frac = (prev_b - sync_thr) / (prev_b - cur_b + 1e-6f);
                float cand = (float)(p - 1) + frac - 0.5f;
                float dist = cand - (float)t_pred;
                if (dist < 0.0f) dist = -dist;
                if (dist < best_dist && dist <= e_maxd) {
                    best_dist = dist;
                    best_edge = cand;
                    found = 1;
                }
            }
            prev_b = cur_b;
        }
        if (!found) { run_cur = 0; continue; }
        int e0 = (int)(best_edge + 0.5f);
        if (e0 < 4 || e0 + bp1 + 4 >= count_i) { run_cur = 0; continue; }
        int32_t ssum = 0, bsum = 0;
        for (int k = st0; k < st1; k++) ssum += (int)bb[e0 + k] * sign;
        for (int k = bp0; k < bp1; k++) bsum += (int)bb[e0 + k] * sign;
        float sh = (float)bsum * inv_bp - (float)ssum * inv_st;
        if (sh > sh_lo && sh < sh_hi) {
            locked++;
            run_cur++;
            if (run_cur > run_max) run_max = run_cur;
            err_sum += (double)best_edge - t_pred;
        } else {
            run_cur = 0;
        }
    }
    if (!((locked >= 5 && run_max >= 4) || locked >= 7)) {
        if (out_diag_err && tbc_has_broad_vsync(bb, count_i, sign, fs, scan_lo, L_exact, sync_thr, span)) {
            *out_diag_err = 999;
        }
        return 0;
    }

    double t_post0 = t_base + (err_sum / (double)locked);

    /* Anchor A: Direct broad V-sync pulse inside post-pause segment (strict LM1881 criteria:
     * >= 2..6 lines, peak duty >= 0.58, vsum >= 1.35 at deep sync-tip threshold + parity-centered
     * vs_nom_cent -> 0% false locks AND 0 +-1-line NTSC/PAL vertical bounce!). */
    {
        const int iL = (int)(L_exact + 0.5);
        const int dstep = (fs < 12000000.0f) ? 8 : 16;
        const int32_t thr4 = (int32_t)((sync_thr - 0.04f * span) * 4.0f);
        float pduty[72];
        int n_d = max_lines;
        if (n_d > 72) n_d = 72;
        for (int m = 0; m < n_d; m++) {
            int p0 = (int)(t_post0 + (double)m * L_exact + 0.5);
            int low_cnt = 0, tot_cnt = 0;
            for (int k = 0; k + 4 < iL && p0 + k + 4 < count_i; k += dstep) {
                int p = p0 + k;
                int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
                if (v4 < thr4) low_cnt++;
                tot_cnt++;
            }
            pduty[m] = (tot_cnt > 0) ? ((float)low_cnt / (float)tot_cnt) : 0.0f;
        }
        float best_vsum = 0.0f, best_vcent = 0.0f, best_vpeak = 0.0f;
        int best_vlen = 0, best_m0 = -1;
        for (int m = 0; m < n_d; m++) {
            if (pduty[m] > 0.30f) {
                float vsum = 0.0f, wsum = 0.0f, vpk = 0.0f;
                int len_v = 0, j = m;
                while (j < n_d) {
                    if (pduty[j] > 0.30f) {
                        vsum += pduty[j]; wsum += (float)j * pduty[j];
                        if (pduty[j] > vpk) vpk = pduty[j];
                        len_v++; j++;
                    } else if (j + 1 < n_d && pduty[j + 1] > 0.30f && len_v < 5) {
                        len_v++; j++;
                    } else {
                        break;
                    }
                }
                if (len_v >= 2 && len_v <= 6 && vpk >= 0.58f && vsum > best_vsum) {
                    best_vsum  = vsum;
                    best_vcent = wsum / (vsum + 1e-6f);
                    best_vpeak = vpk;
                    best_vlen  = len_v;
                    best_m0    = m;
                }
                m = j;
            }
        }
        if (best_vsum >= 1.35f && best_vpeak >= 0.58f && best_vlen >= 2 && best_vlen <= 6) {
            int meas_par = tbc_measure_vsync_parity(bb, count, sign, t_post0, L_exact, n_d,
                                                    best_m0, best_vlen, thr4, dstep, is_pal);
            /* PAL: row 0 = line 23/336 (BT.601). The old 3.80/3.20/3.50 put rows 0-1 on blanking lines 21-22 and cropped 309-310. */
            float vs_nom_cent = (meas_par == 0) ? (is_pal ? 1.80f : 5.00f)
                              : (meas_par == 1) ? (is_pal ? 1.20f : 4.50f)
                                                : (is_pal ? 1.50f : 4.50f);
            float orig_f = best_vcent - vs_nom_cent;
            int vs_m = (orig_f >= 0.0f) ? (int)(orig_f + 0.5f) : (int)(orig_f - 0.5f);
            if (out_v_rel) *out_v_rel = t_post0 + (double)vs_m * L_exact;
            s_last_pause_kind = CVBS_PAUSE_VSYNC;
            return 4; /* direct V-sync locked! */
        }
    }

    /* Reject kp=0 (no pause occurred — H-sync phase unchanged, vertical line was off!):
     * never mis-match kp=1 or ring-wrap when the real signal had zero pause jump. */
    {
        double rem0 = tbc_rem_sym(t_post0 - v_rel_in, L_exact);
        if (rem0 < 0.0) rem0 = -rem0;
        /* 1.2 us (12 samples @ 10.24 MS/s): steps above this are outside the per-line lock
         * window, so they must reach the H-step adoption below. The old fixed 24 samples left
         * 17-24 sample camera frame-restart steps in a dead zone (12 fps instead of 50). */
        if (rem0 < 1.2 * (double)us_to_s) {
            if (out_diag_err) *out_diag_err = 0;
            return 0;
        }
    }

    /* Anchor B: Exact Sparrow2 6.0000 ms overrun snap (kp=1, +-24 samp) OR 10.6667 ms full
     * SHARERAM ring wrap (163,840 samp @ 15.36M / 81,920 @ 7.68M, +-20 samp).
     * Neither aliases 0.0H, 0.5H equalizing pulses, or each other on NTSC or PAL! */
    {
        double dl_f = (t_post0 - v_rel_in + pause_6ms) / L_exact;
        int    dl_i = (dl_f >= 0.0) ? (int)(dl_f + 0.5) : (int)(dl_f - 0.5);
        double err  = dl_f - (double)dl_i;
        if (err < 0.0) err = -err;
        if (err < 0.025) {
            if (out_v_rel) *out_v_rel = t_post0 - (double)dl_i * L_exact;
            s_last_pause_kind = CVBS_PAUSE_6MS;
            return 1;
        }
        double dr_f = (t_post0 - v_rel_in + pause_ring) / L_exact;
        int    dr_i = (dr_f >= 0.0) ? (int)(dr_f + 0.5) : (int)(dr_f - 0.5);
        double err_r = dr_f - (double)dr_i;
        if (err_r < 0.0) err_r = -err_r;
        if (err_r < 0.020) {
            if (out_v_rel) *out_v_rel = t_post0 - (double)dr_i * L_exact;
            s_last_pause_kind = CVBS_PAUSE_RING;
            return 1;
        }
        double d3_f = (t_post0 - v_rel_in + pause_3ms) / L_exact;
        int    d3_i = (d3_f >= 0.0) ? (int)(d3_f + 0.5) : (int)(d3_f - 0.5);
        double err_3 = d3_f - (double)d3_i;
        if (err_3 < 0.0) err_3 = -err_3;
        if (err_3 < 0.020) {
            if (out_v_rel) *out_v_rel = t_post0 - (double)d3_i * L_exact;
            s_last_pause_kind = CVBS_PAUSE_3MS;
            return 1;
        }
        if (out_diag_err) *out_diag_err = (int)(err * L_exact + 0.5);
        /* No pause model matched, but a verified post-step H grid exists (>= 24 samples off):
         * keep the predicted vertical position and adopt the new H phase. Returning 0 here
         * (err=7) forced a whole-field re-acquire that lost 2-3 fields and published a torn
         * frame; the worker now re-anchors strip 0 on this and decodes the same field. */
        if (out_v_rel) *out_v_rel = v_rel_in + tbc_rem_sym(t_post0 - v_rel_in, L_exact);
        return 5;
    }
    return 0;
}

/* Streaming Rolling Multi-Strip Beam-Racing TBC decoder (AnalG3N v9.3):
 * Supports num_strips == 4 (~3.81 ms NTSC / ~4.61 ms PAL!), 6 (~2.54 ms / ~3.07 ms), and 2.
 * Returns:
 *   0 = unrecoverable strip failure (0 pixels touched in d->fb[]!)
 *   1 = strip decoded & rendered cleanly
 *   2 = Sparrow2 pause tracked cleanly (0 pixels touched; *io_vsync_rel updated to post-pause)
 *   3 = strip rendered cleanly BEFORE a tail pause AND *io_vsync_rel updated to post-pause! */
/* Active rows [y0, y1) of the field at origin v_rel that a gap-fill hole takes away */
static int tbc_hole_rows(const fm_cvbs_demod_t *d, double v_rel, double L, int first_active, int y0, int y1)
{
    int n = 0;
    if (d->hole_e <= d->hole_s) return 0;
    for (int y = y0; y < y1; y++) n += tbc_line_in_hole(d, v_rel + (double)(first_active + y) * L, L);
    return n;
}

int fm_cvbs_decode_strip_tbc_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                int strip_idx, int num_strips, double *io_vsync_rel)
{
    if (!d || !bb || !io_vsync_rel || count < 12288u) return 0;
    if ((num_strips != 2 && num_strips != 4 && num_strips != 6) ||
        strip_idx < 0 || strip_idx >= num_strips) return 0;
    if (d->tbc_L_exact < 200.0 || d->tbc_span < 18.0f) return 0;
    d->tbc_last_err = 0;
    d->tbc_last_err_val = 0;

    const float  fs           = (float)(d->sample_rate_hz ? d->sample_rate_hz : 15360000u);
    const int    sign         = d->invert_fm ? -1 : 1;
    const int    is_pal       = (d->detected_std == CVBS_STD_PAL) ? 1 : 0;
    const int    field_lines  = is_pal ? 312 : 262;
    const int    first_active = is_pal ? 23  : 20;
    const int    active_h     = is_pal ? 288 : 240;
    const int    strip_h      = active_h / num_strips; /* 72 PAL / 60 NTSC (4-strip), 144/120 (2-strip) */
    const int    strip_y0     = strip_idx * strip_h;
    const int    is_last      = (strip_idx == num_strips - 1) ? 1 : 0;
    const int    strip_y1     = is_last ? active_h : ((strip_idx + 1) * strip_h);
    const double L_exact      = d->tbc_L_exact;
    const int    iL           = (int)(L_exact + 0.5);
    const int    is_quality   = (d->video_mode == CVBS_VMODE_QUALITY) ? 1 : 0;

    /* Quick stride-16 strip histogram + click-rate estimate.
     * Anchors span & sync_thr to measured (tbc_frame_blank, tbc_frame_sync_h) so even
     * 100% solid black or white quarter-strips (night ground / flash latency tests) NEVER lose lock! */
    uint32_t hist[256];
    for (int i = 0; i < 256; i++) hist[i] = 0u;
    uint32_t h_total = 0u, click_hits = 0u, click_chk = 0u;
    for (uint32_t i = 4u; i + 4u < count; i += 16u) {
        if ((int)i >= d->hole_s - 4 && (int)i < d->hole_e + 4) continue;   /* gap fill: no RF data */
        int v = (int)bb[i] * sign;
        int b = v + 128;
        if (b < 0) b = 0; else if (b > 255) b = 255;
        hist[b]++;
        h_total++;
        int vp = (int)bb[i - 1u] * sign;
        int vn = (int)bb[i + 1u] * sign;
        int dm = v - ((vp + vn) >> 1);
        if (dm > 58 || dm < -58) click_hits++;
        click_chk++;
    }
    if (click_chk > 0u) {
        float cr = (float)click_hits / (float)click_chk;
        /* Rate-limited rise: one RF blip must not zero the color of a full 60-row strip;
         * sustained snow still kills color within ~5 strips. */
        if (cr > d->click_rate + 0.06f) cr = d->click_rate + 0.06f;
        d->click_rate = 0.78f * d->click_rate + 0.22f * cr;
    }
    uint32_t t2 = (h_total * 2u) / 100u, t98 = (h_total * 98u) / 100u, acc = 0u;
    float p2 = -64.0f, p98 = 64.0f;
    int got2 = 0, got98 = 0;
    for (int b = 0; b < 256; b++) {
        acc += hist[b];
        if (!got2  && acc >= t2)  { p2  = (float)(b - 128); got2  = 1; }
        if (!got98 && acc >= t98) { p98 = (float)(b - 128); got98 = 1; break; }
    }
    float sl_span = p98 - p2;
    const int has_hole = (d->hole_e > d->hole_s) ? 1 : 0;
    if (sl_span < 10.0f) { d->tbc_last_err = has_hole ? 9 : 1; d->tbc_last_err_val = (int)sl_span; return 0; } /* Dead/flatline RF */

    float est_span_sh = d->tbc_frame_sync_h * 3.5f;
    if (est_span_sh < 18.0f) est_span_sh = d->tbc_span;
    float eff_sl_span = (sl_span > est_span_sh * 0.75f) ? sl_span : (est_span_sh * 0.75f);
    float span = 0.85f * d->tbc_span + 0.15f * eff_sl_span;
    /* Sync tip = blank - sync_h, span = 3.5*sync_h => sync_tip + 0.18*span == blank - 0.37*sync_h */
    const int meas_ok = (d->tbc_frame_sync_h > 6.0f && d->click_rate < 0.015f);
    float sh_thr = (d->tbc_frame_sync_h > 6.0f)
                       ? (d->tbc_frame_blank - 0.37f * d->tbc_frame_sync_h)
                       : (p2 + 0.18f * span);
    float sync_thr = meas_ok ? (p2 + 0.18f * span) : (0.85f * d->tbc_sync_thr + 0.15f * sh_thr);

    double v_rel = *io_vsync_rel;
    tbc_seg_t seg;
    seg.edge_s = 0; seg.edge_e = 0;
    seg.bound_lo = 24.0; seg.bound_hi = (double)count - 24.0;
    seg.L_exact = L_exact;
    seg.best_R = d->tbc_best_R;
    seg.has_vs = 0; seg.has_orig = 1; seg.vs_sum = 0.0f; seg.vs_cent = 0.0f;
    seg.min_dark_sum = 0.0f; seg.dark_orig = 0;

    int ren_y0, ren_y1, y_min_valid, pp_y0, pp_y1, pp_lo, pp_hi;
    int need_active;
    int seg_start_y = 0;
    const float *use_duty = (const float *)0;

    if (strip_idx == 0) {
        /* Top Strip: scan lines [-9 .. +14] around predicted v_rel to verify & snap broad V-sync! */
        int pre_l = 9;
        double scan_t0 = v_rel - (double)pre_l * L_exact;
        while (scan_t0 < 24.0) { scan_t0 += L_exact; pre_l--; }
        int n_vscan = 23;
        if (scan_t0 + (double)n_vscan * L_exact > (double)count - 24.0) {
            d->tbc_last_err = 2; d->tbc_last_err_val = strip_idx;
            return 0;
        }

        const int dstep = (fs < 12000000.0f) ? 8 : 16;
        float vduty[28];
        float best_vsum = 0.0f, best_vcent = 0.0f, best_vpeak = 0.0f;
        int best_vlen = 0, best_m0 = -1;
        int32_t thr4 = 0;
        /* A gap-fill hole over the V-sync or the blanking lines after it: the origin cannot be measured
         * (and broad pulses cut short would move it by a line). The timeline is intact, so the caller's
         * prediction is good to a few samples: decode the lines outside the hole with it (djAI). */
        const int vs_hidden = (has_hole &&
                               (double)d->hole_e > v_rel - 6.0 * L_exact &&
                               (double)d->hole_s < v_rel + 20.0 * L_exact) ? 1 : 0;
        for (int vpass = 0; vpass < (vs_hidden ? 0 : 2); vpass++) {
        const float vs_thr_s = (d->tbc_frame_sync_h > 6.0f)
                                   ? (((vpass == 0) ? d->tbc_frame_blank : (p2 + d->tbc_frame_sync_h)) - 0.48f * d->tbc_frame_sync_h)
                                   : (sync_thr - 0.04f * span);
        thr4 = (int32_t)(vs_thr_s * 4.0f);
        for (int m = 0; m < n_vscan; m++) {
            int p0 = (int)(scan_t0 + (double)m * L_exact + 0.5);
            int low_cnt = 0, tot_cnt = 0;
            for (int k = 0; k + 4 < iL && p0 + k + 4 < (int)count; k += dstep) {
                int p = p0 + k;
                int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
                if (v4 < thr4) low_cnt++;
                tot_cnt++;
            }
            vduty[m] = (tot_cnt > 0) ? ((float)low_cnt / (float)tot_cnt) : 0.0f;
        }
        best_vsum = 0.0f; best_vcent = 0.0f; best_vpeak = 0.0f; best_vlen = 0; best_m0 = -1;
        for (int m = 0; m < n_vscan; m++) {
            if (vduty[m] > 0.30f) {
                float vsum = 0.0f, wsum = 0.0f, vpk = 0.0f;
                int len_v = 0, j = m;
                while (j < n_vscan) {
                    if (vduty[j] > 0.30f) {
                        vsum += vduty[j]; wsum += (float)j * vduty[j];
                        if (vduty[j] > vpk) vpk = vduty[j];
                        len_v++; j++;
                    } else if (j + 1 < n_vscan && vduty[j + 1] > 0.30f && len_v < 5) {
                        len_v++; j++;
                    } else {
                        break;
                    }
                }
                if (len_v >= 2 && len_v <= 6 && vpk >= 0.55f &&
                    (best_vsum < 1.80f ? (vsum > best_vsum) : (vsum > best_vsum + 0.30f))) {
                    best_vsum  = vsum;
                    best_vcent = wsum / (vsum + 1e-6f);
                    best_vpeak = vpk;
                    best_vlen  = len_v;
                    best_m0    = m;
                }
                m = j;
            }
        }
        if (!(best_vsum < 1.25f || best_vpeak < 0.55f || best_vlen < 2 || best_vlen > 6)) break;
        if (d->tbc_frame_sync_h <= 6.0f) break;
        }
        int vs_m = pre_l;
        int vs_flywheel = 0;
        int meas_par = -1;
        if (vs_hidden) {
            vs_flywheel = 1;   /* predicted origin, parity advances by itself */
        } else if (best_vsum < 1.25f || best_vpeak < 0.55f || best_vlen < 2 || best_vlen > 6) {
            /* Check if a Sparrow2 hardware pause skipped over V-sync! */
            double v_post = 0.0;
            int diag_err = 0;
            if (!has_hole && tbc_track_pause_exact(bb, count, sign, fs, is_pal, L_exact, sync_thr, span,
                                      v_rel, 16, &v_post, &diag_err)) {
                *io_vsync_rel = v_post;
                return 2;
            }
            if (diag_err != 0) {
                d->tbc_last_err = 7;
                d->tbc_last_err_val = diag_err;
                return 0;
            }
            /* RapidFIRE weak-signal V-sync flywheel: ONLY coast blindly without broad V-sync
             * when the signal is genuinely noisy/fringe (click_rate >= 0.015f or weak R < 0.72f).
             * On clean strong video, missing broad V-sync in [-9..+14] means vertical phase shifted:
             * return err=3 immediately so daemon snaps back via full-field TBC (zero shifted VBI bars!). */
            if (d->frames_completed >= 4u &&
                (d->click_rate >= 0.015f || d->tbc_best_R < 0.72f)) {
                vs_m = pre_l;
                vs_flywheel = 1;
            } else {
                d->tbc_last_err = 3;
                d->tbc_last_err_val = (int)(best_vsum * 100.0f);
                return 0;
            }
        } else {
            meas_par = tbc_measure_vsync_parity(bb, count, sign, scan_t0, L_exact, n_vscan,
                                                best_m0, best_vlen, thr4, dstep, is_pal);
            /* PAL: row 0 = line 23/336 (BT.601). The old 3.80/3.20/3.50 put rows 0-1 on blanking lines 21-22 and cropped 309-310. */
            float vs_nom_cent = (meas_par == 0) ? (is_pal ? 1.80f : 5.00f)
                              : (meas_par == 1) ? (is_pal ? 1.20f : 4.50f)
                                                : (is_pal ? 1.50f : 4.50f);
            float orig_f = best_vcent - vs_nom_cent;
            vs_m = (orig_f >= 0.0f) ? (int)(orig_f + 0.5f) : (int)(orig_f - 0.5f);
            /* Tight +-4 line vertical tolerance: guarantees rock-solid vertical lock on every field! */
            int d_orig = vs_m - pre_l;
            if (d_orig < -4 || d_orig > 4) {
                double v_post = 0.0;
                int diag_err = 0;
                if (!has_hole && tbc_track_pause_exact(bb, count, sign, fs, is_pal, L_exact, sync_thr, span,
                                          v_rel, 16, &v_post, &diag_err)) {
                    *io_vsync_rel = v_post;
                    return 2;
                }
                d->tbc_last_err = diag_err ? 7 : 4;
                d->tbc_last_err_val = diag_err ? diag_err : d_orig;
                return 0;
            }
        }
        (void)vs_flywheel;

        v_rel = scan_t0 + (double)vs_m * L_exact;
        /* Render active lines [0 .. strip_y1 + 2], clamping cleanly if d_orig > 0 shifts near count end */
        int last_y = is_quality ? (strip_y1 + 2) : strip_y1;
        if (last_y >= active_h) last_y = active_h - 1;
        double seg_t0 = v_rel + (double)first_active * L_exact;
        int max_n_l = (int)(((double)count - 24.0 - seg_t0) / L_exact);
        int n_l = last_y + 1;
        if (n_l > max_n_l) {
            n_l = max_n_l;
            last_y = n_l - 1;
        }
        if (seg_t0 < 24.0 || n_l < strip_y1 - 2) {
            d->tbc_last_err = 5; d->tbc_last_err_val = n_l;
            return 0;
        }

        /* Nothing left to decode outside a gap-fill hole: coast before touching parity/history */
        if (has_hole && strip_y1 - tbc_hole_rows(d, v_rel, L_exact, first_active, 0, strip_y1) < 6) {
            d->tbc_last_err = 9; d->tbc_last_err_val = strip_idx;
            return 0;
        }

        /* Snapshot previous completed field BEFORE strip 0 overwrites d->fb & updates parity */
        deint_snapshot_before_write(d);
        tbc_update_field_parity(d, meas_par);

        seg_start_y = 0;
        seg.t0      = seg_t0;
        seg.n_lines = n_l;
        seg.vs_orig = -first_active;
        seg.has_vs  = 1;

        ren_y0      = 0;
        ren_y1      = last_y + 1;
        y_min_valid = 0;
        pp_y0       = 0;
        pp_y1       = (strip_y1 <= ren_y1) ? strip_y1 : ren_y1; /* row strip_y1 belongs to strip 1 (one TNR pass) */
        pp_lo       = 0;
        pp_hi       = ren_y1;
        need_active = (strip_y1 <= n_l) ? strip_y1 : n_l;
    } else {
        /* Middle or Bottom Strip: 2-line top overlap (strip_y0 - 2) + 2-line bottom overlap (if not last)
         * so 2D PAL comb & 3-tap vertical post-processing are 100% seamless across every strip boundary! */
        int start_y = (strip_y0 >= 2) ? (strip_y0 - 2) : 0;
        int last_y  = is_last ? (active_h - 1) : (is_quality ? (strip_y1 + 2) : strip_y1);
        if (last_y >= active_h) last_y = active_h - 1;
        double seg_t0 = v_rel + (double)(first_active + start_y) * L_exact;
        int max_n_l = (int)(((double)count - 24.0 - seg_t0) / L_exact);
        int n_l = last_y - start_y + 1;
        if (n_l > max_n_l) {
            n_l = max_n_l;
            last_y = start_y + n_l - 1;
        }
        if (seg_t0 < 24.0 || n_l < (strip_y1 - strip_y0) - 2) {
            d->tbc_last_err = 5; d->tbc_last_err_val = (strip_idx << 8) | (n_l & 0xff);
            return 0;
        }

        /* Active-video VBI intrusion guard: a broad V-sync pulse (>= 4 consecutive 0.5H windows
         * deep below -20 IRE) MUST NEVER appear inside active strips 1..3! If detected, first try
         * zero-jitter pause tracking (Anchor A); otherwise abort with err=8 (0 pixels touched) so
         * a 21-line black VBI bar can NEVER be painted across the middle of the picture! */
        {
            const int half_L = (int)(0.5 * L_exact + 0.5);
            const int vbi_lo = (int)(seg_t0 + 0.5);
            const int vbi_lines = is_last ? (n_l > 1 ? n_l - 1 : 0) : n_l;
            int vbi_hi = (int)(seg_t0 + (double)vbi_lines * L_exact + 0.5);
            if (vbi_hi > (int)count) vbi_hi = (int)count;
            if (half_L >= 64 && vbi_lo >= 0 && vbi_hi - vbi_lo >= half_L * 4) {
                const int dstep_v = (fs < 12000000.0f) ? 8 : 16;
                const float vs_thr_a = (d->tbc_frame_sync_h > 6.0f)
                                           ? (((d->tbc_frame_blank < p2 + d->tbc_frame_sync_h) ? d->tbc_frame_blank : (p2 + d->tbc_frame_sync_h)) - 0.50f * d->tbc_frame_sync_h)
                                           : (sync_thr - 0.04f * span);
                const int32_t vthr4 = (int32_t)(vs_thr_a * 4.0f);
                int vrun = 0, vbi_hit = 0;
                for (int p0 = vbi_lo; p0 + half_L <= vbi_hi; p0 += half_L) {
                    int lo = 0, tot = 0;
                    for (int k = 0; k + 4 < half_L; k += dstep_v) {
                        int p = p0 + k;
                        int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
                        if (v4 < vthr4) lo++;
                        tot++;
                    }
                    if (tot > 0 && lo * 2 > tot) {
                        if (++vrun >= 4) { vbi_hit = 1; break; }
                    } else {
                        vrun = 0;
                    }
                }
                if (vbi_hit) {
                    double v_post = 0.0;
                    int diag_err = 0;
                    if (!has_hole && tbc_track_pause_exact(bb, count, sign, fs, is_pal, L_exact, sync_thr, span,
                                              v_rel, 16, &v_post, &diag_err)) {
                        *io_vsync_rel = v_post;
                        return 2;
                    }
                    d->tbc_last_err = 8;
                    d->tbc_last_err_val = strip_idx;
                    return 0;
                }
            }
        }

        seg_start_y = start_y;
        seg.t0      = seg_t0;
        seg.n_lines = n_l;
        seg.vs_orig = -(first_active + start_y);

        ren_y0      = is_quality ? start_y : strip_y0;
        ren_y1      = last_y + 1;
        y_min_valid = start_y;
        pp_y0       = strip_y0;
        pp_y1       = is_last ? ren_y1 : ((strip_y1 <= ren_y1) ? strip_y1 : ren_y1);
        pp_lo       = start_y;
        pp_hi       = ren_y1;
        need_active = (strip_y1 - strip_y0 <= n_l) ? (strip_y1 - strip_y0) : n_l;
    }
    if (has_hole) {
        /* lines inside a hole cannot lock: judge the strip on the lines that had RF data */
        need_active -= tbc_hole_rows(d, v_rel, L_exact, first_active, (strip_idx == 0) ? 0 : strip_y0, strip_y1);
        if (need_active < 6) { d->tbc_last_err = 9; d->tbc_last_err_val = strip_idx; return 0; }
    }

    uint8_t row_written[CVBS_OUT_H_MAX];
    for (int y = 0; y < active_h; y++) row_written[y] = 0u;
    uint32_t total_locked = 0u, total_color_lines = 0u;
    int any_color_ok = 0;
    float max_u_amp = 0.0f;
    float sl_sh = d->tbc_frame_sync_h, sl_blank = d->tbc_frame_blank;
    double ols_t0 = seg.t0, ols_L = L_exact;
    int min_req = (need_active * 68) / 100;
    if (min_req < (has_hole ? 6 : 16)) min_req = has_hole ? 6 : 16;
    int tail_break = -1;
    int weak_flywheel = 0;

    tbc_render_segment_band(d, bb, count, sign, is_pal, span, sync_thr,
                            &seg, use_duty,
                            ren_y0, ren_y1, y_min_valid, row_written,
                            &total_locked, &total_color_lines, &any_color_ok, &max_u_amp,
                            &sl_sh, &sl_blank, &ols_t0, &ols_L,
                            min_req, &tail_break, 1);

    /* If < 68% locked, ZERO pixels were modified in d->fb[]!
     * First ALWAYS check for a Sparrow2 6.000 ms pause / 10.667 ms ring wrap (return 2).
     * NEVER fall into weak_flywheel if a sharp pause cliff (tail_break >= 0) or post-pause
     * phase/VBI mismatch occurred (diag_err != 0) — that prevents black VBI bars in Strip 2! */
    if ((int)total_locked < min_req) {
        double v_post = 0.0;
        int diag_err = 0, diag_err2 = 0;
        int scan_s = (tail_break >= 0) ? (int)(seg.t0 + (double)tail_break * L_exact) : 16;
        if (!has_hole && tbc_track_pause_exact(bb, count, sign, fs, is_pal, L_exact, sync_thr, span,
                                  v_rel, scan_s, &v_post, &diag_err)) {
            *io_vsync_rel = v_post;
            return 2;
        }
        /* Retry full-strip scan if tail_break started too late, WITHOUT clobbering diag_err! */
        if (!has_hole && scan_s > 64 &&
            tbc_track_pause_exact(bb, count, sign, fs, is_pal, L_exact, sync_thr, span,
                                  v_rel, 16, &v_post, &diag_err2)) {
            *io_vsync_rel = v_post;
            return 2;
        }
        if (diag_err == 0) diag_err = diag_err2;

        /* Distinguish a sharp hardware pause cliff (>= 60% locked before break, ~0% after)
         * from uniform weak RF snow so a pause landing in VBI NEVER paints black bars! */
        int is_pause_cliff = (tail_break >= 0 && (seg.n_lines - tail_break) >= 6 &&
                              tail_break >= 4 && ((int)total_locked * 100 >= (tail_break + 1) * 60)) ? 1 : 0;
        int min_weak = (need_active * 25) / 100;
        if (min_weak < 8) min_weak = 8;
        if (diag_err == 0 && !is_pause_cliff && d->frames_completed >= 4u && (int)total_locked >= min_weak) {
            /* Confirmed pure weak-signal RF snow (no pause cliff / phase jump): render on flywheel! */
            uint32_t weak_lck = 0u;
            tail_break = -1;
            tbc_render_segment_band(d, bb, count, sign, is_pal, span, sync_thr,
                                    &seg, use_duty,
                                    ren_y0, ren_y1, y_min_valid, row_written,
                                    &weak_lck, &total_color_lines, &any_color_ok, &max_u_amp,
                                    &sl_sh, &sl_blank, (double *)0, (double *)0,
                                    min_weak, (int *)0, 1);
            total_locked = weak_lck;
            weak_flywheel = 1;
        } else {
            /* diag_err == 999 means post-pause VBI cutoff near strip end: return err=6 (coast)
             * with 0 pixels touched so the very next strip tracks post-pause active lines in 0.15 ms! */
            if (has_hole) {
                d->tbc_last_err = 9;   /* coast across the hole; rows are concealed */
                d->tbc_last_err_val = (strip_idx << 8) | ((int)total_locked & 0xff);
            } else if (diag_err > 0 && diag_err < 999) {
                d->tbc_last_err = 7;
                d->tbc_last_err_val = (strip_idx << 12) | (diag_err & 0xfff);
            } else {
                d->tbc_last_err = 6;
                d->tbc_last_err_val = (strip_idx << 8) | ((int)total_locked & 0xff);
            }
            return 0;
        }
    }

    /* If a pause landed cleanly near the bottom of this strip, limit post-process to clean rows only */
    if (tail_break >= 0) {
        int clean_end_y = seg_start_y + tail_break;
        if (clean_end_y < pp_y1) pp_y1 = clean_end_y;
        if (clean_end_y < pp_hi) pp_hi = clean_end_y;
    }

    /* Fill any 1..3-row isolated dropout gaps within the clean rendered rows of the strip */
    if (pp_y1 > pp_y0) {
        if (is_quality) {
            int y = pp_lo;
            while (y < pp_hi) {
                if (row_written[y]) { y++; continue; }
                int gap_s = y;
                while (y < pp_hi && !row_written[y]) y++;
                int gap_len = y - gap_s;
                if (gap_len <= 3) {
                    const int has_top = (gap_s > pp_lo) ? 1 : 0;
                    const int has_bot = (y < pp_hi) ? 1 : 0;
                    if (has_top || has_bot) {
                        const uint8_t *by = has_bot ? &s_pp_y[y][PP_PAD] : (const uint8_t *)0;
                        const uint8_t *bu = has_bot ? &s_pp_u[y][PP_PAD] : (const uint8_t *)0;
                        const uint8_t *bv = has_bot ? &s_pp_v[y][PP_PAD] : (const uint8_t *)0;
                        for (int gy = gap_s; gy < y; gy++) {
                            const uint8_t *ty = (gy > pp_lo) ? &s_pp_y[gy - 1][PP_PAD] : by;
                            const uint8_t *tu = (gy > pp_lo) ? &s_pp_u[gy - 1][PP_PAD] : bu;
                            const uint8_t *tv = (gy > pp_lo) ? &s_pp_v[gy - 1][PP_PAD] : bv;
                            uint8_t *dy = &s_pp_y[gy][PP_PAD];
                            uint8_t *du = &s_pp_u[gy][PP_PAD];
                            uint8_t *dv = &s_pp_v[gy][PP_PAD];
                            for (int x = 0; x < CVBS_OUT_W; x++) {
                                int yt = ty[x], yl = (x > 0) ? dy[x - 1] : yt, y3 = has_bot ? by[x] : ((x > 0) ? ty[x - 1] : yt);
                                int ut = tu[x], ul = (x > 0) ? du[x - 1] : ut, u3 = has_bot ? bu[x] : ((x > 0) ? tu[x - 1] : ut);
                                int vt = tv[x], vl = (x > 0) ? dv[x - 1] : vt, v3 = has_bot ? bv[x] : ((x > 0) ? tv[x - 1] : vt);
                                dy[x] = (uint8_t)median3i(yt, yl, y3);
                                du[x] = (uint8_t)median3i(ut, ul, u3);
                                dv[x] = (uint8_t)median3i(vt, vl, v3);
                            }
                        }
                    }
                } else {
                    for (int gy = gap_s; gy < y; gy++) tbc_unpack_row_argb_to_yuv(&d->fb[gy * CVBS_OUT_W], gy);
                }
            }
            CPROF_BEGIN(cp_pp);
            tbc_quality_postprocess_band(d, active_h, pp_y0, pp_y1, pp_lo, pp_hi);
            CPROF_END(cp_pp, 3);
        } else {
            int y = pp_y0;
            while (y < pp_y1) {
                if (row_written[y]) { y++; continue; }
                int gap_s = y;
                while (y < pp_y1 && !row_written[y]) y++;
                if (y - gap_s <= 3) {
                    const int has_top = (gap_s > pp_y0) ? 1 : 0;
                    const int has_bot = (y < pp_y1) ? 1 : 0;
                    if (has_top || has_bot) {
                        const uint32_t *bot_row = has_bot ? &d->fb[y * CVBS_OUT_W] : (const uint32_t *)0;
                        for (int gy = gap_s; gy < y; gy++) {
                            const uint32_t *top_row = (gy > pp_y0) ? &d->fb[(gy - 1) * CVBS_OUT_W] : bot_row;
                            uint32_t *dst_row = &d->fb[gy * CVBS_OUT_W];
                            for (int x = 0; x < CVBS_OUT_W; x++) {
                                uint32_t pt = top_row[x];
                                uint32_t pl = (x > 0) ? dst_row[x - 1] : pt;
                                uint32_t p3 = has_bot ? bot_row[x] : ((x > 0) ? top_row[x - 1] : pt);
                                dst_row[x] = median3_argb(pt, pl, p3);
                            }
                        }
                    }
                }
            }
        }
    }

    /* Record which active rows of THIS field were rendered (row_ok), plus blanking-line guard:
     * a run of >= 3 solid-black rows where the previous field was bright is concealed instead
     * (adapted from HaloG3N). */
    {
        if (strip_idx == 0) {
            for (int y = 0; y < CVBS_OUT_H_MAX; y++) d->row_ok[y] = 0u;
            d->strip0_seen = 1;
        }
        int m0 = (strip_idx == 0) ? 0 : strip_y0;
        int m1 = is_last ? active_h : strip_y1;
        if (tail_break >= 0) {
            int ce = seg_start_y + tail_break;
            if (ce < m1) m1 = ce;
        }
        int y = m0;
        while (y < m1) {
            if (row_written[y]) { d->row_ok[y] = 1u; y++; continue; }
            int gs = y;
            while (y < m1 && !row_written[y]) y++;
            uint8_t okv = ((y - gs) <= 3 && (gs > m0 || y < m1)) ? 1u : 0u;
            for (int g = gs; g < y; g++) d->row_ok[g] = okv;
        }
        if (s_cc_owner == d && s_cc_valid && s_cc_h == active_h && m1 > m0) {
            uint8_t blk[CVBS_OUT_H_MAX];
            int n_blk = 0, n_ok = 0;
            for (int r = m0; r < m1; r++) {
                blk[r] = 0u;
                if (!d->row_ok[r]) continue;
                n_ok++;
                const uint32_t *cr = &d->fb[r * CVBS_OUT_W];
                const uint32_t *pr = &s_cc_prev[r * CVBS_OUT_W];
                uint32_t cs = 0u, cmax = 0u, ps = 0u;
                for (int x = 8; x < CVBS_OUT_W - 8; x += 4) {
                    uint32_t g = (cr[x] >> 8) & 0xffu;
                    cs += g;
                    if (g > cmax) cmax = g;
                    ps += (pr[x] >> 8) & 0xffu;
                }
                /* 156 samples: current mean < 10 and max < 40, last shown mean > 48 */
                if (cs < 1560u && cmax < 40u && ps > 7488u && s_cc_age[r] < 3u) { blk[r] = 1u; n_blk++; }
            }
            /* Most of the strip black = real scene change (lens covered, flash test): keep it */
            if (n_blk > 0 && n_blk * 2 <= n_ok) {
                int r = m0;
                while (r < m1) {
                    if (!blk[r]) { r++; continue; }
                    int rs = r;
                    while (r < m1 && blk[r]) r++;
                    if (r - rs >= 3) {
                        for (int k = rs; k < r; k++) d->row_ok[k] = 0u;
                        d->cc_black += (uint32_t)(r - rs);
                    }
                }
            }
        }
    }

    /* Gentle crystal L_exact EMA + sub-sample phase anchor on clean strips;
     * on weak_flywheel strips, hold crystal L_exact & v_rel steady so snow never pulls phase! */
    double new_L = L_exact;
    double new_v_rel = v_rel;
    if (!weak_flywheel) {
        double l_alpha = 0.06;
        new_L = (1.0 - l_alpha) * L_exact + l_alpha * ols_L;
        double mid_m = 0.5 * (double)((tail_break >= 0) ? tail_break : seg.n_lines);
        double t_mid = ols_t0 + mid_m * ols_L;
        new_v_rel = t_mid - ((double)(first_active + seg_start_y) + mid_m) * new_L;
        d->tbc_L_exact        = new_L;
        d->nom_line_samples   = (float)new_L;
        d->meas_line_samples  = (float)new_L;
        d->tbc_sync_thr       = sync_thr;
        d->tbc_span           = span;
        d->tbc_frame_sync_h   = 0.88f * d->tbc_frame_sync_h + 0.12f * sl_sh;
        d->tbc_frame_blank    = 0.88f * d->tbc_frame_blank  + 0.12f * sl_blank;
    }
    d->out_h              = active_h;

    if (strip_idx == 0) {
        d->vsync_count++;
    } else if (is_last) {
        d->frames_completed++;
    }
    d->hsync_count       += total_locked;
    d->color_lines_count += total_color_lines;
    d->color_locked       = any_color_ok;
    if (max_u_amp > 0.0f) d->last_burst_amp = max_u_amp * max_u_amp;
    (void)field_lines;

    /* If a pause landed cleanly at the tail of this strip, try to lock post-pause phase immediately! */
    if (tail_break >= 0) {
        double v_post = 0.0;
        int scan_s = (int)(seg.t0 + (double)tail_break * new_L);
        if (!has_hole && tbc_track_pause_exact(bb, count, sign, fs, is_pal, new_L, sync_thr, span,
                                  new_v_rel, scan_s, &v_post, (int *)0)) {
            *io_vsync_rel = v_post;
            return 3; /* clean strip rendered + post-pause phase locked! */
        }
    }
    *io_vsync_rel = new_v_rel;
    return 1;
}

/* ---- Strip-path motion-compensated gap concealment (adapted from HaloG3N) ---- */

int fm_cvbs_rows_ok(const fm_cvbs_demod_t *d)
{
    if (!d || d->out_h <= 0 || d->out_h > CVBS_OUT_H_MAX) return 0;
    int n = 0;
    for (int y = 0; y < d->out_h; y++) n += d->row_ok[y] ? 1 : 0;
    return n;
}

int fm_cvbs_rows_ok_prefix(const fm_cvbs_demod_t *d)
{
    if (!d || d->out_h <= 0 || d->out_h > CVBS_OUT_H_MAX) return 0;
    for (int y = 0; y < d->out_h; y++) {
        if (!d->row_ok[y]) return y;
    }
    return d->out_h;
}

void fm_cvbs_field_finish(fm_cvbs_demod_t *d)
{
    if (!d) return;
    if (!d->strip0_seen && d->field_parity_valid && d->interlaced_score >= 2) d->field_parity ^= 1;
}

void fm_cvbs_conceal_note_shown(fm_cvbs_demod_t *d)
{
    if (!d || d->out_h <= 0 || d->out_h > CVBS_OUT_H_MAX) return;
    const uint64_t *__restrict__ src64 = (const uint64_t *)d->fb;
    uint64_t       *__restrict__ dst64 = (uint64_t *)s_cc_prev;
    int n64 = (d->out_h * CVBS_OUT_W) >> 1;
    for (int i = 0; i < n64; i++) dst64[i] = src64[i];
    if (s_cc_owner != d || s_cc_h != d->out_h) {
        for (int y = 0; y < CVBS_OUT_H_MAX; y++) s_cc_age[y] = 0u;
    }
    s_cc_owner = d;
    s_cc_h     = d->out_h;
    s_cc_valid = 1;
}

void fm_cvbs_field_end(fm_cvbs_demod_t *d, int presented)
{
    if (!d) return;
    if (presented) {
        fm_cvbs_conceal_note_shown(d);
        deint_snapshot_field_end(d);
    }
    d->strip0_seen = 0;
    for (int y = 0; y < CVBS_OUT_H_MAX; y++) d->row_ok[y] = 0u;
}

static inline uint32_t cc_row_g(const uint32_t *r)
{
    uint32_t s = 0u;
    for (int x = 8; x < CVBS_OUT_W - 8; x += 4) s += (r[x] >> 8) & 0xffu;
    return s;
}

static inline uint32_t cc_avg_px(uint32_t a, uint32_t b)
{
    return (a | b) - (((a ^ b) & 0xfefefefeu) >> 1);
}

int fm_cvbs_conceal_field(fm_cvbs_demod_t *d)
{
    if (!d) return 0;
    const int h = d->out_h;
    const int W = CVBS_OUT_W;
    if (h <= 0 || h > CVBS_OUT_H_MAX) return 0;
    int n_bad = 0;
    for (int y = 0; y < h; y++) n_bad += d->row_ok[y] ? 0 : 1;
    if (n_bad == 0) {
        for (int y = 0; y < h; y++) s_cc_age[y] = 0u;
        return 0;
    }
    if (!(s_cc_owner == d && s_cc_valid && s_cc_h == h)) {
        d->cc_fields++;
        d->cc_rows += (uint32_t)n_bad;
        return n_bad;
    }
    const uint32_t *prev = s_cc_prev;
    /* On interlaced WEAVE/ADAPTIVE streams, prefer the same-parity history field
     * (2 fields ago, exact vertical scanline match) over opposite-parity s_cc_prev
     * so concealed strips never inject half-line-shifted rows into deinterlace. */
    if (d->interlaced_score >= 2 && d->deinterlace_mode >= CVBS_DEINT_WEAVE && s_deint_owner == d) {
        int want_p = d->field_parity & 1;
        int h1 = (s_deint_head + 2) % 3;
        if (s_deint_valid[h1] && s_deint_h[h1] == h && s_deint_parity[h1] == want_p) {
            prev = s_deint_fb[h1];
        }
    }
    const int n_ok = h - n_bad;

    int dy2 = 0, dx = 0;
    if (n_ok >= 24) {
        static uint32_t rc[CVBS_OUT_H_MAX], rp[CVBS_OUT_H_MAX];
        for (int y = 0; y < h; y++) {
            rc[y] = d->row_ok[y] ? cc_row_g(&d->fb[y * W]) : 0u;
            rp[y] = cc_row_g(&prev[y * W]);
        }
        uint32_t sads[65];
        int nsad = 0;
        uint32_t best = 0xffffffffu;
        for (int c = -32; c <= 32; c++) {
            uint64_t sad = 0u;
            int n = 0;
            for (int y = 0; y < h; y++) {
                if (!d->row_ok[y]) continue;
                int k2 = 2 * y - c;
                if (k2 < 0 || k2 > 2 * (h - 1)) continue;
                int k = k2 >> 1;
                uint32_t pv = (k2 & 1) ? ((rp[k] + rp[k + 1] + 1u) >> 1) : rp[k];
                uint32_t cv = rc[y];
                sad += (cv > pv) ? (cv - pv) : (pv - cv);
                n++;
            }
            uint32_t v = (n >= 16) ? (uint32_t)(sad / (uint64_t)n) : 0xffffffffu;
            sads[nsad++] = v;
            if (v < best) { best = v; dy2 = c; }
        }
        uint32_t srt[65];
        for (int i = 0; i < nsad; i++) srt[i] = sads[i];
        for (int i = 1; i < nsad; i++) {
            uint32_t v = srt[i];
            int j = i - 1;
            while (j >= 0 && srt[j] > v) { srt[j + 1] = srt[j]; j--; }
            srt[j + 1] = v;
        }
        uint32_t med = srt[nsad / 2];
        if (best == 0xffffffffu || med == 0xffffffffu || (uint64_t)best * 100u > (uint64_t)med * 85u) dy2 = 0;

        static uint32_t cc[CVBS_OUT_W], cp[CVBS_OUT_W];
        for (int x = 0; x < W; x++) { cc[x] = 0u; cp[x] = 0u; }
        int used = 0;
        for (int y = 0; y < h; y += 2) {
            if (!d->row_ok[y]) continue;
            int k2 = 2 * y - dy2;
            if (k2 < 0 || k2 > 2 * (h - 1)) continue;
            const uint32_t *cr = &d->fb[y * W];
            const uint32_t *pr = &prev[(k2 >> 1) * W];
            for (int x = 0; x < W; x++) {
                cc[x] += (cr[x] >> 8) & 0xffu;
                cp[x] += (pr[x] >> 8) & 0xffu;
            }
            used++;
        }
        if (used >= 8) {
            uint64_t bestx = ~0ULL, s0 = 0ULL;
            uint64_t sx[65];
            for (int c = -32; c <= 32; c++) {
                uint64_t sad = 0u;
                for (int x = 40; x < W - 40; x++) {
                    uint32_t a = cc[x], b = cp[x - c];
                    sad += (a > b) ? (a - b) : (b - a);
                }
                sx[c + 32] = sad;
                if (sad < bestx) { bestx = sad; dx = c; }
                if (c == 0) s0 = sad;
            }
            uint64_t srx[65];
            for (int i = 0; i < 65; i++) srx[i] = sx[i];
            for (int i = 1; i < 65; i++) {
                uint64_t v = srx[i];
                int j = i - 1;
                while (j >= 0 && srx[j] > v) { srx[j + 1] = srx[j]; j--; }
                srx[j + 1] = v;
            }
            if (bestx * 100u > srx[32] * 85u || bestx * 100u > s0 * 97u) dx = 0;
        } else {
            dx = 0;
        }
    }

    uint8_t was_ok[CVBS_OUT_H_MAX];
    for (int y = 0; y < h; y++) was_ok[y] = d->row_ok[y];
    for (int y = 0; y < h; y++) {
        if (was_ok[y]) { s_cc_age[y] = 0u; continue; }
        if (s_cc_age[y] < 255u) s_cc_age[y]++;
        int k2 = 2 * y - dy2;
        if (k2 < 0) k2 = 0;
        if (k2 > 2 * (h - 1)) k2 = 2 * (h - 1);
        const int k = k2 >> 1;
        const uint32_t *a = &prev[k * W];
        const uint32_t *b = &prev[((k + 1 < h) ? k + 1 : k) * W];
        uint32_t *dst = &d->fb[y * W];
        const int odd = k2 & 1;
        for (int x = 0; x < W; x++) {
            int sx = x - dx;
            if (sx < 0) sx = 0;
            if (sx > W - 1) sx = W - 1;
            dst[x] = odd ? cc_avg_px(a[sx], b[sx]) : a[sx];
        }
        const uint32_t *nb = (y > 0 && was_ok[y - 1]) ? &d->fb[(y - 1) * W]
                           : ((y + 1 < h && was_ok[y + 1]) ? &d->fb[(y + 1) * W] : (const uint32_t *)0);
        if (nb) {
            for (int x = 0; x < W; x++) dst[x] = cc_avg_px(dst[x], cc_avg_px(dst[x], nb[x]));
        }
    }
    d->cc_dx  = dx;
    d->cc_dy2 = dy2;
    d->cc_fields++;
    d->cc_rows += (uint32_t)n_bad;
    return n_bad;
}

int fm_cvbs_decode_slice_tbc_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                int slice_idx, double *io_vsync_rel)
{
    return fm_cvbs_decode_strip_tbc_i8(d, bb, count, slice_idx, 2, io_vsync_rel);
}

static inline uint32_t blend_argb_q8(uint32_t a, uint32_t b, uint32_t f)
{
    uint32_t ia = 256u - f;
    uint32_t rb = (((a & 0x00ff00ffu) * ia + (b & 0x00ff00ffu) * f + 0x00800080u) >> 8) & 0x00ff00ffu;
    uint32_t g  = (((a & 0x0000ff00u) * ia + (b & 0x0000ff00u) * f + 0x00008000u) >> 8) & 0x0000ff00u;
    return 0xff000000u | rb | g;
}

#if !CVBS_HAS_NEON
static inline uint32_t blend_argb_q4(uint32_t a, uint32_t b, uint32_t f4)
{
    uint32_t ia = 16u - f4;
    uint32_t rb = (((a & 0x00ff00ffu) * ia + (b & 0x00ff00ffu) * f4 + 0x00080008u) >> 4) & 0x00ff00ffu;
    uint32_t g  = (((a & 0x0000ff00u) * ia + (b & 0x0000ff00u) * f4 + 0x00000800u) >> 4) & 0x0000ff00u;
    return 0xff000000u | rb | g;
}

static inline uint8_t argb_luma_u8(uint32_t c)
{
    uint32_t b = c & 0xffu;
    uint32_t g = (c >> 8) & 0xffu;
    uint32_t r = (c >> 16) & 0xffu;
    return (uint8_t)((g + ((r + b) >> 1)) >> 1);
}
#endif

typedef struct {
    const fm_cvbs_demod_t *d;
    uint32_t *dst_argb;
    int dst_stride_px;
    int aspect_16_9;
    int src_h;
    int use_bilinear;
    int y_base;
    int deint_mode;
    int cur_parity;
    int interlaced;
    const uint32_t *prev_fb;
    const uint32_t *prev2_fb;
    const uint32_t *prev3_fb;
} blit_ctx_t;

#if CVBS_HAS_NEON
static inline uint32x4_t neon_blend_u32x4(uint32x4_t a32, uint32x4_t b32, uint8x8_t v_ia, uint8x8_t v_f)
{
    uint8x16_t a16 = vreinterpretq_u8_u32(a32);
    uint8x16_t b16 = vreinterpretq_u8_u32(b32);
    uint16x8_t lo  = vmlal_u8(vmull_u8(vget_low_u8(a16),  v_ia), vget_low_u8(b16),  v_f);
    uint16x8_t hi  = vmlal_u8(vmull_u8(vget_high_u8(a16), v_ia), vget_high_u8(b16), v_f);
    return vreinterpretq_u32_u8(vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8)));
}

static inline uint8x16_t neon_blend_ch_q4(uint8x16_t a, uint8x16_t b, uint8x16_t v_ia, uint8x16_t v_f)
{
    uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(a),  vget_low_u8(v_ia)),  vget_low_u8(b),  vget_low_u8(v_f));
    uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(a), vget_high_u8(v_ia)), vget_high_u8(b), vget_high_u8(v_f));
    return vcombine_u8(vrshrn_n_u16(lo, 4), vrshrn_n_u16(hi, 4));
}
#endif

static void blit_pack_row_aspect(const uint32_t *__restrict__ src, uint32_t *__restrict__ dst, int aspect_16_9)
{
    if (aspect_16_9) {
        if (dst != src) {
            for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = src[x];
        }
    } else {
        const int draw_w = 480;
        const int x0     = (CVBS_OUT_W - draw_w) / 2;
        for (int x = 0; x < x0; x++) dst[x] = 0xff000000u;
        uint32_t *__restrict__ mid = dst + x0;
        /* 640 -> 480: sample at the 480-px centres 4k+1/6, 4k+3/2, 4k+17/6 (linear taps 5:1, 1:1, 1:5)
         * instead of dropping every 4th column (uneven 0/-1/3/-2/3 px steps, aliasing). */
#if CVBS_HAS_NEON
        const uint8x8_t v_43 = vdup_n_u8(43), v_128 = vdup_n_u8(128), v_213 = vdup_n_u8(213);
        for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 16, dx += 12) {
            uint32x4x4_t a = vld4q_u32(src + sx);
            uint32x4x3_t o = {{ neon_blend_u32x4(a.val[0], a.val[1], v_213, v_43),
                                neon_blend_u32x4(a.val[1], a.val[2], v_128, v_128),
                                neon_blend_u32x4(a.val[2], a.val[3], v_43, v_213) }};
            vst3q_u32(mid + dx, o);
        }
#else
        for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 4, dx += 3) {
            mid[dx + 0] = blend_argb_q8(src[sx + 0], src[sx + 1], 43u);
            mid[dx + 1] = blend_argb_q8(src[sx + 1], src[sx + 2], 128u);
            mid[dx + 2] = blend_argb_q8(src[sx + 2], src[sx + 3], 213u);
        }
#endif
        for (int x = x0 + draw_w; x < CVBS_OUT_W; x++) dst[x] = 0xff000000u;
    }
}

static void blit_blend_rows_aspect(const uint32_t *__restrict__ s0, const uint32_t *__restrict__ s1,
                                   uint32_t frac, uint32_t *__restrict__ dst, int aspect_16_9)
{
    if (frac == 0u || s0 == s1) {
        blit_pack_row_aspect(s0, dst, aspect_16_9);
        return;
    }
    if (aspect_16_9) {
#if CVBS_HAS_NEON
        uint8x8_t v_f  = vdup_n_u8((uint8_t)frac);
        uint8x8_t v_ia = vdup_n_u8((uint8_t)(256u - frac));
        const uint8_t *p0 = (const uint8_t *)s0;
        const uint8_t *p1 = (const uint8_t *)s1;
        uint8_t *pd = (uint8_t *)dst;
        for (int b = 0; b < CVBS_OUT_W * 4; b += 16) {
            uint8x16_t a16 = vld1q_u8(p0 + b);
            uint8x16_t b16 = vld1q_u8(p1 + b);
            uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(a16),  v_ia), vget_low_u8(b16),  v_f);
            uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(a16), v_ia), vget_high_u8(b16), v_f);
            vst1q_u8(pd + b, vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8)));
        }
#else
        for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = blend_argb_q8(s0[x], s1[x], frac);
#endif
    } else {
        const int draw_w = 480;
        const int x0     = (CVBS_OUT_W - draw_w) / 2;
        for (int x = 0; x < x0; x++) dst[x] = 0xff000000u;
        uint32_t *__restrict__ mid = dst + x0;
#if CVBS_HAS_NEON
        uint8x8_t v_f  = vdup_n_u8((uint8_t)frac);
        uint8x8_t v_ia = vdup_n_u8((uint8_t)(256u - frac));
        const uint8x8_t v_43 = vdup_n_u8(43), v_128 = vdup_n_u8(128), v_213 = vdup_n_u8(213);
        for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 16, dx += 12) {
            uint32x4x4_t a = vld4q_u32(s0 + sx);
            uint32x4x4_t b = vld4q_u32(s1 + sx);
            uint32x4_t c0 = neon_blend_u32x4(a.val[0], b.val[0], v_ia, v_f);
            uint32x4_t c1 = neon_blend_u32x4(a.val[1], b.val[1], v_ia, v_f);
            uint32x4_t c2 = neon_blend_u32x4(a.val[2], b.val[2], v_ia, v_f);
            uint32x4_t c3 = neon_blend_u32x4(a.val[3], b.val[3], v_ia, v_f);
            uint32x4x3_t o = {{ neon_blend_u32x4(c0, c1, v_213, v_43),
                                neon_blend_u32x4(c1, c2, v_128, v_128),
                                neon_blend_u32x4(c2, c3, v_43, v_213) }};
            vst3q_u32(mid + dx, o);
        }
#else
        for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 4, dx += 3) {
            uint32_t c0 = blend_argb_q8(s0[sx + 0], s1[sx + 0], frac), c1 = blend_argb_q8(s0[sx + 1], s1[sx + 1], frac);
            uint32_t c2 = blend_argb_q8(s0[sx + 2], s1[sx + 2], frac), c3 = blend_argb_q8(s0[sx + 3], s1[sx + 3], frac);
            mid[dx + 0] = blend_argb_q8(c0, c1, 43u);
            mid[dx + 1] = blend_argb_q8(c1, c2, 128u);
            mid[dx + 2] = blend_argb_q8(c2, c3, 213u);
        }
#endif
        for (int x = x0 + draw_w; x < CVBS_OUT_W; x++) dst[x] = 0xff000000u;
    }
}

#if CVBS_HAS_NEON
static inline uint8x16_t neon_max_ch16(uint8x16_t d0, uint8x16_t d1, uint8x16_t d2, uint8x16_t d3)
{
#if defined(__aarch64__)
    uint8x16_t p01 = vpmaxq_u8(d0, d1);
    uint8x16_t p23 = vpmaxq_u8(d2, d3);
    return vpmaxq_u8(p01, p23);
#else
    uint8x8_t p0 = vpmax_u8(vget_low_u8(d0), vget_high_u8(d0));
    uint8x8_t p1 = vpmax_u8(vget_low_u8(d1), vget_high_u8(d1));
    uint8x8_t p2 = vpmax_u8(vget_low_u8(d2), vget_high_u8(d2));
    uint8x8_t p3 = vpmax_u8(vget_low_u8(d3), vget_high_u8(d3));
    return vcombine_u8(vpmax_u8(p0, p1), vpmax_u8(p2, p3));
#endif
}
#endif

/* 3-Direction Modified Edge-Directed Line Average (MELA, exact 0.5-line midpoint, NEON-accelerated).
 * Single-pass sliding-window NEON kernel: loads each input row ONCE via vld4q_u8 (4x less memory
 * traffic than 3-pass/6-load MELA, zero stack buffers!), using vextq_u8 for x+-1 / x+-2 neighbors. */
static void deint_ela_row(const uint32_t *__restrict__ s0, const uint32_t *__restrict__ s1,
                          uint32_t *__restrict__ out)
{
    if (s0 == s1) {
        const uint64_t *__restrict__ src64 = (const uint64_t *)s0;
        uint64_t       *__restrict__ dst64 = (uint64_t *)out;
        for (int i = 0; i < (CVBS_OUT_W >> 1); i++) dst64[i] = src64[i];
        return;
    }

#if CVBS_HAS_NEON
    const uint8x16_t v_bias  = vdupq_n_u8(10);
    const uint8x16_t v_dmax  = vdupq_n_u8(48);
    const uint8x16_t v_alpha = vdupq_n_u8(255);
    uint8x16x4_t s0_c = vld4q_u8((const uint8_t *)&s0[0]);
    uint8x16x4_t s1_c = vld4q_u8((const uint8_t *)&s1[0]);
    uint8x16_t   y0_c = vhaddq_u8(s0_c.val[1], vhaddq_u8(s0_c.val[2], s0_c.val[0]));
    uint8x16_t   y1_c = vhaddq_u8(s1_c.val[1], vhaddq_u8(s1_c.val[2], s1_c.val[0]));
    uint8x16x4_t s0_p = s0_c;
    uint8x16x4_t s1_p = s1_c;
    uint8x16_t   y0_p = vdupq_n_u8(vgetq_lane_u8(y0_c, 0));
    uint8x16_t   y1_p = vdupq_n_u8(vgetq_lane_u8(y1_c, 0));

    for (int x = 0; x < CVBS_OUT_W; x += 16) {
        uint8x16x4_t s0_n, s1_n;
        uint8x16_t   y0_n, y1_n;
        if (x + 16 < CVBS_OUT_W) {
            s0_n = vld4q_u8((const uint8_t *)&s0[x + 16]);
            s1_n = vld4q_u8((const uint8_t *)&s1[x + 16]);
            y0_n = vhaddq_u8(s0_n.val[1], vhaddq_u8(s0_n.val[2], s0_n.val[0]));
            y1_n = vhaddq_u8(s1_n.val[1], vhaddq_u8(s1_n.val[2], s1_n.val[0]));
        } else {
            s0_n = s0_c;
            s1_n = s1_c;
            y0_n = vdupq_n_u8(vgetq_lane_u8(y0_c, 15));
            y1_n = vdupq_n_u8(vgetq_lane_u8(y1_c, 15));
        }

        uint8x16_t y0_m2 = vextq_u8(y0_p, y0_c, 14);
        uint8x16_t y0_m1 = vextq_u8(y0_p, y0_c, 15);
        uint8x16_t y0_p1 = vextq_u8(y0_c, y0_n, 1);
        uint8x16_t y0_p2 = vextq_u8(y0_c, y0_n, 2);

        uint8x16_t y1_m2 = vextq_u8(y1_p, y1_c, 14);
        uint8x16_t y1_m1 = vextq_u8(y1_p, y1_c, 15);
        uint8x16_t y1_p1 = vextq_u8(y1_c, y1_n, 1);
        uint8x16_t y1_p2 = vextq_u8(y1_c, y1_n, 2);

        uint8x16_t c0 = vrhaddq_u8(vabdq_u8(y0_c,  y1_c),
                                   vrhaddq_u8(vabdq_u8(y0_m1, y1_m1), vabdq_u8(y0_p1, y1_p1)));
        uint8x16_t cL = vrhaddq_u8(vabdq_u8(y0_m1, y1_p1),
                                   vrhaddq_u8(vabdq_u8(y0_m2, y1_c),  vabdq_u8(y0_c,  y1_p2)));
        uint8x16_t cR = vrhaddq_u8(vabdq_u8(y0_p1, y1_m1),
                                   vrhaddq_u8(vabdq_u8(y0_c,  y1_m2), vabdq_u8(y0_p2, y1_c)));
        uint8x16_t mL = vandq_u8(vandq_u8(vcltq_u8(vqaddq_u8(cL, v_bias), c0), vcleq_u8(cL, cR)),
                                 vcltq_u8(cL, v_dmax));
        uint8x16_t mR = vandq_u8(vandq_u8(vcltq_u8(vqaddq_u8(cR, v_bias), c0), vcltq_u8(cR, cL)),
                                 vcltq_u8(cR, v_dmax));

        uint8x16x4_t res;
        for (int ch = 0; ch < 3; ch++) {
            uint8x16_t s0l  = vextq_u8(s0_p.val[ch], s0_c.val[ch], 15);
            uint8x16_t s0r  = vextq_u8(s0_c.val[ch], s0_n.val[ch], 1);
            uint8x16_t s1l  = vextq_u8(s1_p.val[ch], s1_c.val[ch], 15);
            uint8x16_t s1r  = vextq_u8(s1_c.val[ch], s1_n.val[ch], 1);
            uint8x16_t a_ch = vbslq_u8(mR, s0r, vbslq_u8(mL, s0l, s0_c.val[ch]));
            uint8x16_t b_ch = vbslq_u8(mR, s1l, vbslq_u8(mL, s1r, s1_c.val[ch]));
            res.val[ch]     = vrhaddq_u8(a_ch, b_ch);
        }
        res.val[3] = v_alpha;
        vst4q_u8((uint8_t *)&out[x], res);

        s0_p = s0_c; s0_c = s0_n; y0_p = y0_c; y0_c = y0_n;
        s1_p = s1_c; s1_c = s1_n; y1_p = y1_c; y1_c = y1_n;
    }
    out[0]              = blend_argb_q8(s0[0], s1[0], 128u);
    out[CVBS_OUT_W - 1] = blend_argb_q8(s0[CVBS_OUT_W - 1], s1[CVBS_OUT_W - 1], 128u);
#else
    uint8_t y0[CVBS_OUT_W + 4];
    uint8_t y1[CVBS_OUT_W + 4];
    uint8_t d0[CVBS_OUT_W + 2];
    uint8_t dL[CVBS_OUT_W + 2];
    uint8_t dR[CVBS_OUT_W + 2];

    for (int x = 0; x < CVBS_OUT_W; x++) {
        y0[x + 2] = argb_luma_u8(s0[x]);
        y1[x + 2] = argb_luma_u8(s1[x]);
    }
    y0[0] = y0[1] = y0[2]; y0[CVBS_OUT_W + 2] = y0[CVBS_OUT_W + 3] = y0[CVBS_OUT_W + 1];
    y1[0] = y1[1] = y1[2]; y1[CVBS_OUT_W + 2] = y1[CVBS_OUT_W + 3] = y1[CVBS_OUT_W + 1];

    for (int x = 0; x < CVBS_OUT_W; x++) {
        int v0 = (int)y0[x + 2] - (int)y1[x + 2]; if (v0 < 0) v0 = -v0;
        int vL = (int)y0[x + 1] - (int)y1[x + 3]; if (vL < 0) vL = -vL;
        int vR = (int)y0[x + 3] - (int)y1[x + 1]; if (vR < 0) vR = -vR;
        d0[x + 1] = (uint8_t)v0;
        dL[x + 1] = (uint8_t)vL;
        dR[x + 1] = (uint8_t)vR;
    }
    d0[0] = d0[1]; d0[CVBS_OUT_W + 1] = d0[CVBS_OUT_W];
    dL[0] = dL[1]; dL[CVBS_OUT_W + 1] = dL[CVBS_OUT_W];
    dR[0] = dR[1]; dR[CVBS_OUT_W + 1] = dR[CVBS_OUT_W];

    out[0]              = blend_argb_q8(s0[0], s1[0], 128u);
    out[CVBS_OUT_W - 1] = blend_argb_q8(s0[CVBS_OUT_W - 1], s1[CVBS_OUT_W - 1], 128u);
    for (int x = 1; x < CVBS_OUT_W - 1; x++) {
        int c0 = ((int)d0[x] + 2 * (int)d0[x + 1] + (int)d0[x + 2] + 2) >> 2;
        int cL = ((int)dL[x] + 2 * (int)dL[x + 1] + (int)dL[x + 2] + 2) >> 2;
        int cR = ((int)dR[x] + 2 * (int)dR[x + 1] + (int)dR[x + 2] + 2) >> 2;
        uint32_t a = s0[x], b = s1[x];
        if (cL + 10 < c0 && cL <= cR && cL < 48) {
            a = s0[x - 1]; b = s1[x + 1];
        } else if (cR + 10 < c0 && cR < cL && cR < 48) {
            a = s0[x + 1]; b = s1[x - 1];
        }
        out[x] = blend_argb_q8(a, b, 128u);
    }
#endif
}

/* Motion-Adaptive YADIF-Lite missing-line reconstructor (0 ms extra latency):
 *   - Computes packed byte-wise motion map FIRST using fast vld1q_u8 + vpmaxq_u8 (ZERO vld4q_u8!),
 *     bypassing MELA completely on static rows & skipping blends on pure-static/pure-motion blocks!
 *   - Compares BOTH same-parity pairs: |F_cur - F_prev2| AND |F_prev - F_prev3| (with 3-px dilation),
 *     so static 1-px Betaflight OSD stays 100% WEAVE sharp while fast 1-field moving objects/bars/props
 *     trigger 100% ELA with ZERO ghosting or combing!
 *   - Before F_prev3 arrives (fields #2/#3), adds YADIF vertical-envelope guard for zero startup combing. */
static void deint_adaptive_row(const uint32_t *__restrict__ up, const uint32_t *__restrict__ dn,
                               const uint32_t *__restrict__ prev_w,
                               const uint32_t *__restrict__ prev2_up, const uint32_t *__restrict__ prev2_dn,
                               const uint32_t *__restrict__ prev3_w,
                               uint32_t *__restrict__ out)
{
    uint8_t m_raw[CVBS_OUT_W + 2] __attribute__((aligned(16)));
    const int has_prev2 = (prev2_up && prev2_dn) ? 1 : 0;
    const int has_prev3 = (has_prev2 && prev3_w) ? 1 : 0;
    const uint8_t t_lo  = has_prev3 ? 14u : 16u;

#if CVBS_HAS_NEON
    const uint8_t *__restrict__ p_up = (const uint8_t *)up;
    const uint8_t *__restrict__ p_dn = (const uint8_t *)dn;
    const uint8_t *__restrict__ p_w1 = (const uint8_t *)prev_w;
    uint8x16_t row_max = vdupq_n_u8(0);
    /* Weight G (primary luma) at 1.0x and B/R (higher PAL/NTSC chroma-subcarrier noise) at 0.5x
     * so static RF color noise never triggers false WEAVE<->ELA shimmer while real luma &
     * saturated color motion still switches cleanly to 100% MELA. */
    const uint8x16_t v_br_mask = vreinterpretq_u8_u32(vdupq_n_u32(0x00ff00ffu));

    if (has_prev3) {
        const uint8_t *__restrict__ p_u2 = (const uint8_t *)prev2_up;
        const uint8_t *__restrict__ p_d2 = (const uint8_t *)prev2_dn;
        const uint8_t *__restrict__ p_w3 = (const uint8_t *)prev3_w;
        for (int x = 0; x < CVBS_OUT_W; x += 16) {
            int b = x << 2;
            uint8x16_t md[4];
            for (int k = 0; k < 4; k++, b += 16) {
                uint8x16_t du = vabdq_u8(vld1q_u8(p_up + b), vld1q_u8(p_u2 + b));
                uint8x16_t dd = vabdq_u8(vld1q_u8(p_dn + b), vld1q_u8(p_d2 + b));
                uint8x16_t dw = vabdq_u8(vld1q_u8(p_w1 + b), vld1q_u8(p_w3 + b));
                uint8x16_t mx = vmaxq_u8(dw, vmaxq_u8(du, dd));
                md[k] = vorrq_u8(vbicq_u8(mx, v_br_mask), vshrq_n_u8(vandq_u8(mx, v_br_mask), 1));
            }
            uint8x16_t m16 = neon_max_ch16(md[0], md[1], md[2], md[3]);
            row_max = vmaxq_u8(row_max, m16);
            vst1q_u8(&m_raw[x + 1], m16);
        }
    } else {
        const uint8_t *__restrict__ p_u2 = has_prev2 ? (const uint8_t *)prev2_up : (const uint8_t *)0;
        const uint8_t *__restrict__ p_d2 = has_prev2 ? (const uint8_t *)prev2_dn : (const uint8_t *)0;
        for (int x = 0; x < CVBS_OUT_W; x += 16) {
            int b = x << 2;
            uint8x16_t md[4];
            for (int k = 0; k < 4; k++, b += 16) {
                uint8x16_t u0 = vld1q_u8(p_up + b);
                uint8x16_t d0 = vld1q_u8(p_dn + b);
                uint8x16_t w0 = vld1q_u8(p_w1 + b);
                uint8x16_t lo = vminq_u8(u0, d0);
                uint8x16_t hi = vmaxq_u8(u0, d0);
                uint8x16_t ov = vmaxq_u8(vqsubq_u8(lo, w0), vqsubq_u8(w0, hi));
                if (has_prev2) {
                    uint8x16_t du = vabdq_u8(u0, vld1q_u8(p_u2 + b));
                    uint8x16_t dd = vabdq_u8(d0, vld1q_u8(p_d2 + b));
                    ov = vmaxq_u8(ov, vmaxq_u8(du, dd));
                }
                md[k] = vorrq_u8(vbicq_u8(ov, v_br_mask), vshrq_n_u8(vandq_u8(ov, v_br_mask), 1));
            }
            uint8x16_t m16 = neon_max_ch16(md[0], md[1], md[2], md[3]);
            row_max = vmaxq_u8(row_max, m16);
            vst1q_u8(&m_raw[x + 1], m16);
        }
    }

#if defined(__aarch64__)
    if (vmaxvq_u8(row_max) <= t_lo) {
        /* 100% static row (e.g. OSD / horizon): pure WEAVE copy, skips MELA completely! */
        uint8_t *__restrict__ p_out = (uint8_t *)out;
        for (int b = 0; b < CVBS_OUT_W * 4; b += 64) {
            vst1q_u8(p_out + b +  0, vld1q_u8(p_w1 + b +  0));
            vst1q_u8(p_out + b + 16, vld1q_u8(p_w1 + b + 16));
            vst1q_u8(p_out + b + 32, vld1q_u8(p_w1 + b + 32));
            vst1q_u8(p_out + b + 48, vld1q_u8(p_w1 + b + 48));
        }
        return;
    }
#endif
    (void)row_max;
    m_raw[0] = m_raw[1];
    m_raw[CVBS_OUT_W + 1] = m_raw[CVBS_OUT_W];

    deint_ela_row(up, dn, out);

    const uint8x16_t v_tlo   = vdupq_n_u8(t_lo);
    const uint8x16_t v_16    = vdupq_n_u8(16);
    const uint8x16_t v_alpha = vdupq_n_u8(255);
    uint8_t *__restrict__ p_out = (uint8_t *)out;
    for (int x = 0; x < CVBS_OUT_W; x += 16) {
        uint8x16_t m = vmaxq_u8(vld1q_u8(&m_raw[x + 1]),
                                vmaxq_u8(vld1q_u8(&m_raw[x]), vld1q_u8(&m_raw[x + 2])));
#if defined(__aarch64__)
        if (vmaxvq_u8(m) <= t_lo) {
            int b = x << 2;
            vst1q_u8(p_out + b +  0, vld1q_u8(p_w1 + b +  0));
            vst1q_u8(p_out + b + 16, vld1q_u8(p_w1 + b + 16));
            vst1q_u8(p_out + b + 32, vld1q_u8(p_w1 + b + 32));
            vst1q_u8(p_out + b + 48, vld1q_u8(p_w1 + b + 48));
            continue;
        }
        if (vminvq_u8(m) >= (uint8_t)(t_lo + 16u)) {
            continue; /* out[x..x+15] already holds pure MELA! */
        }
#endif
        uint8x16_t a  = vminq_u8(vqsubq_u8(m, v_tlo), v_16);
        uint8x16_t ia = vsubq_u8(v_16, a);
        uint8x16x4_t w   = vld4q_u8(p_w1  + (x << 2));
        uint8x16x4_t ela = vld4q_u8(p_out + (x << 2));
        uint8x16x4_t res;
        res.val[0] = neon_blend_ch_q4(w.val[0], ela.val[0], ia, a);
        res.val[1] = neon_blend_ch_q4(w.val[1], ela.val[1], ia, a);
        res.val[2] = neon_blend_ch_q4(w.val[2], ela.val[2], ia, a);
        res.val[3] = v_alpha;
        vst4q_u8(p_out + (x << 2), res);
    }
#else
    uint8_t row_max_s = 0u;
    if (has_prev3) {
        for (int x = 0; x < CVBS_OUT_W; x++) {
            uint32_t u0 = up[x], d0 = dn[x], u2 = prev2_up[x], d2 = prev2_dn[x];
            uint32_t w1 = prev_w[x], w3 = prev3_w[x];
            int md = 0;
            for (int s = 0; s <= 16; s += 8) {
                int sh = (s == 8) ? 0 : 1; /* full G luma weight, half B/R chroma weight */
                int du = (int)((u0 >> s) & 0xffu) - (int)((u2 >> s) & 0xffu); if (du < 0) du = -du;
                int dd = (int)((d0 >> s) & 0xffu) - (int)((d2 >> s) & 0xffu); if (dd < 0) dd = -dd;
                int dw = (int)((w1 >> s) & 0xffu) - (int)((w3 >> s) & 0xffu); if (dw < 0) dw = -dw;
                du >>= sh; dd >>= sh; dw >>= sh;
                if (du > md) md = du;
                if (dd > md) md = dd;
                if (dw > md) md = dw;
            }
            m_raw[x + 1] = (uint8_t)md;
            if ((uint8_t)md > row_max_s) row_max_s = (uint8_t)md;
        }
    } else {
        for (int x = 0; x < CVBS_OUT_W; x++) {
            uint32_t u0 = up[x], d0 = dn[x], w0 = prev_w[x];
            int md = 0;
            for (int s = 0; s <= 16; s += 8) {
                int sh = (s == 8) ? 0 : 1;
                int uc = (int)((u0 >> s) & 0xffu);
                int dc = (int)((d0 >> s) & 0xffu);
                int wc = (int)((w0 >> s) & 0xffu);
                int lo = uc < dc ? uc : dc;
                int hi = uc > dc ? uc : dc;
                int ov = ((wc < lo) ? (lo - wc) : ((wc > hi) ? (wc - hi) : 0)) >> sh;
                if (ov > md) md = ov;
                if (has_prev2) {
                    int du = uc - (int)((prev2_up[x] >> s) & 0xffu); if (du < 0) du = -du;
                    int dd = dc - (int)((prev2_dn[x] >> s) & 0xffu); if (dd < 0) dd = -dd;
                    du >>= sh; dd >>= sh;
                    if (du > md) md = du;
                    if (dd > md) md = dd;
                }
            }
            m_raw[x + 1] = (uint8_t)md;
            if ((uint8_t)md > row_max_s) row_max_s = (uint8_t)md;
        }
    }
    if (row_max_s <= t_lo) {
        for (int x = 0; x < CVBS_OUT_W; x++) out[x] = prev_w[x];
        return;
    }
    m_raw[0] = m_raw[1];
    m_raw[CVBS_OUT_W + 1] = m_raw[CVBS_OUT_W];

    deint_ela_row(up, dn, out);
    for (int x = 0; x < CVBS_OUT_W; x++) {
        uint8_t m = m_raw[x + 1];
        if (m_raw[x] > m) m = m_raw[x];
        if (m_raw[x + 2] > m) m = m_raw[x + 2];
        uint32_t a = (m > t_lo) ? (uint32_t)(m - t_lo) : 0u;
        if (a > 16u) a = 16u;
        out[x] = (a == 0u) ? prev_w[x] : ((a == 16u) ? out[x] : blend_argb_q4(prev_w[x], out[x], a));
    }
#endif
}

static void blit_640x360_slice(int rel_y0, int rel_y1, int slice_id, void *vctx)
{
    (void)slice_id;
    const blit_ctx_t *c = (const blit_ctx_t *)vctx;
    const fm_cvbs_demod_t *d = c->d;
    const int src_h = c->src_h;
    const int use_bilinear = c->use_bilinear;
    const int y0 = c->y_base + rel_y0;
    const int y1 = c->y_base + rel_y1;
    const int dmode = c->deint_mode;

    /* Unified Full-Frame Interlaced Raster Pipeline (480p NTSC / 576p PAL -> 640x360, 0 ms latency!):
     *   - Mode 1 (ELA):      missing lines reconstructed at exact 0.50 midpoint via 3-dir MELA (zero phase shift!)
     *   - Mode 2 (WEAVE):    missing lines taken directly from opposite-parity prev_fb (interlaced only; else BOB)
     *   - Mode 3 (ADAPTIVE): static = WEAVE, moving = MELA via YADIF-lite (interlaced only; 240p uses clean MELA!) */
    const int is_il = c->interlaced;
    const int use_full_frame = (dmode == CVBS_DEINT_ELA) ||
                               (dmode == CVBS_DEINT_ADAPTIVE) ||
                               (is_il && dmode == CVBS_DEINT_WEAVE && c->prev_fb != (const uint32_t *)0);
    if (use_full_frame) {
        const int full_h = src_h * 2;
        const int cur_p  = (!is_il) ? 0 : (c->cur_parity & 1);
        const int do_weave = (is_il && dmode == CVBS_DEINT_WEAVE && c->prev_fb != (const uint32_t *)0) ? 1 : 0;
        const int do_adapt = (is_il && dmode == CVBS_DEINT_ADAPTIVE && c->prev_fb != (const uint32_t *)0) ? 1 : 0;
        uint32_t miss_cache[CVBS_OUT_W];
        int cached_fy = -1;

        for (int y = y0; y < y1; y++) {
            uint32_t *__restrict__ dst = &c->dst_argb[y * c->dst_stride_px];
            uint32_t fy_q8 = (uint32_t)((y * (full_h - 1) * 256) / 359);
            int fy0 = (int)(fy_q8 >> 8);
            int fy1 = (fy0 + 1 < full_h) ? (fy0 + 1) : fy0;
            uint32_t frac = fy_q8 & 0xffu;

            const uint32_t *r0;
            const uint32_t *r1;
            if ((fy0 & 1) == cur_p) {
                r0 = &d->fb[(fy0 >> 1) * CVBS_OUT_W];
            } else if (do_weave) {
                r0 = &c->prev_fb[(fy0 >> 1) * CVBS_OUT_W];
            } else {
                if (fy0 != cached_fy) {
                    int up_i, dn_i;
                    if (cur_p == 0) {
                        up_i = fy0 >> 1;
                        dn_i = (up_i + 1 < src_h) ? (up_i + 1) : up_i;
                    } else {
                        dn_i = fy0 >> 1;
                        up_i = (dn_i > 0) ? (dn_i - 1) : 0;
                    }
                    if (do_adapt) {
                        deint_adaptive_row(&d->fb[up_i * CVBS_OUT_W], &d->fb[dn_i * CVBS_OUT_W],
                                           &c->prev_fb[(fy0 >> 1) * CVBS_OUT_W],
                                           c->prev2_fb ? &c->prev2_fb[up_i * CVBS_OUT_W] : (const uint32_t *)0,
                                           c->prev2_fb ? &c->prev2_fb[dn_i * CVBS_OUT_W] : (const uint32_t *)0,
                                           c->prev3_fb ? &c->prev3_fb[(fy0 >> 1) * CVBS_OUT_W] : (const uint32_t *)0,
                                           miss_cache);
                    } else {
                        deint_ela_row(&d->fb[up_i * CVBS_OUT_W], &d->fb[dn_i * CVBS_OUT_W], miss_cache);
                    }
                    cached_fy = fy0;
                }
                r0 = miss_cache;
            }

            if (frac == 0u || fy1 == fy0) {
                blit_pack_row_aspect(r0, dst, c->aspect_16_9);
            } else {
                if ((fy1 & 1) == cur_p) {
                    r1 = &d->fb[(fy1 >> 1) * CVBS_OUT_W];
                } else if (do_weave) {
                    r1 = &c->prev_fb[(fy1 >> 1) * CVBS_OUT_W];
                } else {
                    if (fy1 != cached_fy) {
                        int up_i, dn_i;
                        if (cur_p == 0) {
                            up_i = fy1 >> 1;
                            dn_i = (up_i + 1 < src_h) ? (up_i + 1) : up_i;
                        } else {
                            dn_i = fy1 >> 1;
                            up_i = (dn_i > 0) ? (dn_i - 1) : 0;
                        }
                        if (do_adapt) {
                            deint_adaptive_row(&d->fb[up_i * CVBS_OUT_W], &d->fb[dn_i * CVBS_OUT_W],
                                               &c->prev_fb[(fy1 >> 1) * CVBS_OUT_W],
                                               c->prev2_fb ? &c->prev2_fb[up_i * CVBS_OUT_W] : (const uint32_t *)0,
                                               c->prev2_fb ? &c->prev2_fb[dn_i * CVBS_OUT_W] : (const uint32_t *)0,
                                               c->prev3_fb ? &c->prev3_fb[(fy1 >> 1) * CVBS_OUT_W] : (const uint32_t *)0,
                                               miss_cache);
                        } else {
                            deint_ela_row(&d->fb[up_i * CVBS_OUT_W], &d->fb[dn_i * CVBS_OUT_W], miss_cache);
                        }
                        cached_fy = fy1;
                    }
                    r1 = miss_cache;
                }
                blit_blend_rows_aspect(r0, r1, frac, dst, c->aspect_16_9);
            }
        }
        return;
    }

    /* Mode 0 (BOB, default) OR WEAVE fallback when prev_fb is unavailable:
     * Ultra-fast single-field bilinear bob (or nearest-neighbor in RAW CLR mode). */
    for (int y = y0; y < y1; y++) {
        uint32_t *__restrict__ dst = &c->dst_argb[y * c->dst_stride_px];
        if (use_bilinear) {
            uint32_t sy_q8 = (uint32_t)((y * (src_h - 1) * 256) / 359);
            int sy0 = (int)(sy_q8 >> 8);
            int sy1 = (sy0 + 1 < src_h) ? (sy0 + 1) : sy0;
            uint32_t frac = sy_q8 & 0xffu;
            blit_blend_rows_aspect(&d->fb[sy0 * CVBS_OUT_W], &d->fb[sy1 * CVBS_OUT_W],
                                   frac, dst, c->aspect_16_9);
        } else {
            int sy = (y * src_h) / 360;
            if (sy >= src_h) sy = src_h - 1;
            blit_pack_row_aspect(&d->fb[sy * CVBS_OUT_W], dst, c->aspect_16_9);
        }
    }
}

/* Pick the opposite/same-parity history fields (WEAVE / ADAPTIVE) for the current field. */
static void blit_ctx_history(const fm_cvbs_demod_t *d, blit_ctx_t *b)
{
    b->prev_fb  = (const uint32_t *)0;
    b->prev2_fb = (const uint32_t *)0;
    b->prev3_fb = (const uint32_t *)0;
    if (b->deint_mode >= (int)CVBS_DEINT_WEAVE && s_deint_owner == d) {
        int h0 = s_deint_head;
        int h1 = (h0 + 2) % 3; /* 2 fields ago (same parity as cur) */
        int h2 = (h0 + 1) % 3; /* 3 fields ago (same parity as prev) */
        if (s_deint_valid[h0] && s_deint_h[h0] == b->src_h &&
            s_deint_parity[h0] != b->cur_parity) {
            b->prev_fb = s_deint_fb[h0];
            if (s_deint_valid[h1] && s_deint_h[h1] == b->src_h &&
                s_deint_parity[h1] == b->cur_parity) {
                b->prev2_fb = s_deint_fb[h1];
                if (s_deint_valid[h2] && s_deint_h[h2] == b->src_h &&
                    s_deint_parity[h2] != b->cur_parity) {
                    b->prev3_fb = s_deint_fb[h2];
                }
            }
        }
    }
}

static void blit_ctx_init(const fm_cvbs_demod_t *d, blit_ctx_t *b)
{
    b->d             = d;
    b->dst_argb      = (uint32_t *)0;
    b->dst_stride_px = CVBS_OUT_W;
    b->aspect_16_9   = 1;
    b->src_h         = d->out_h > 0 ? d->out_h : 240;
    b->use_bilinear  = (d->video_mode != CVBS_VMODE_RAW_CLR) ? 1 : 0;
    b->y_base        = 0;
    b->deint_mode    = (int)d->deinterlace_mode;
    b->cur_parity    = d->field_parity & 1;
    b->interlaced    = (d->interlaced_score >= 2) ? 1 : 0;
    blit_ctx_history(d, b);
}

static inline int blit_ctx_full_frame(const blit_ctx_t *c)
{
    return (c->deint_mode == CVBS_DEINT_ELA) ||
           (c->deint_mode == CVBS_DEINT_ADAPTIVE) ||
           (c->interlaced && c->deint_mode == CVBS_DEINT_WEAVE && c->prev_fb != (const uint32_t *)0);
}

static inline void native_copy_row(uint32_t *__restrict__ dst, const uint32_t *__restrict__ src)
{
    uint64_t *d64 = (uint64_t *)dst;
    const uint64_t *s64 = (const uint64_t *)src;
    for (int i = 0; i < CVBS_OUT_W / 2; i++) d64[i] = s64[i];
}

void fm_cvbs_native_geometry(const fm_cvbs_demod_t *d, int *out_rows, int *out_frame_h,
                             unsigned *out_fmt)
{
    blit_ctx_t b;
    blit_ctx_init(d, &b);
    unsigned fmt = (d->video_mode == CVBS_VMODE_RAW_CLR) ? FM_NATIVE_NEAREST : 0u;
    int rows;
    if (blit_ctx_full_frame(&b)) {
        rows = b.src_h * 2;
    } else {
        rows = b.src_h;
        fmt |= FM_NATIVE_FIELD;
        if (b.interlaced && b.cur_parity) fmt |= FM_NATIVE_PARITY;
    }
    if (out_rows) *out_rows = rows;
    if (out_frame_h) *out_frame_h = b.src_h * 2;
    if (out_fmt) *out_fmt = fmt;
}

int fm_cvbs_native_rows_ready(const fm_cvbs_demod_t *d, int field_rows_done)
{
    blit_ctx_t b;
    blit_ctx_init(d, &b);
    if (field_rows_done >= b.src_h) return blit_ctx_full_frame(&b) ? b.src_h * 2 : b.src_h;
    if (field_rows_done <= 0) return 0;
    if (!blit_ctx_full_frame(&b)) return field_rows_done;
    int r = 2 * field_rows_done - 1;
    return (r > 0) ? r : 0;
}

static void native_rows_slice(int rel_y0, int rel_y1, int slice_id, void *vctx)
{
    (void)slice_id;
    const blit_ctx_t *c = (const blit_ctx_t *)vctx;
    const fm_cvbs_demod_t *d = c->d;
    const int src_h = c->src_h;
    const int y0 = c->y_base + rel_y0;
    const int y1 = c->y_base + rel_y1;

    if (!blit_ctx_full_frame(c)) {
        for (int y = y0; y < y1; y++)
            native_copy_row(&c->dst_argb[y * c->dst_stride_px], &d->fb[y * CVBS_OUT_W]);
        return;
    }
    const int dmode    = c->deint_mode;
    const int is_il    = c->interlaced;
    const int cur_p    = (!is_il) ? 0 : (c->cur_parity & 1);
    const int do_weave = (is_il && dmode == CVBS_DEINT_WEAVE && c->prev_fb != (const uint32_t *)0) ? 1 : 0;
    const int do_adapt = (is_il && dmode == CVBS_DEINT_ADAPTIVE && c->prev_fb != (const uint32_t *)0) ? 1 : 0;
    for (int fy = y0; fy < y1; fy++) {
        uint32_t *__restrict__ dst = &c->dst_argb[fy * c->dst_stride_px];
        if ((fy & 1) == cur_p) {
            native_copy_row(dst, &d->fb[(fy >> 1) * CVBS_OUT_W]);
        } else if (do_weave) {
            native_copy_row(dst, &c->prev_fb[(fy >> 1) * CVBS_OUT_W]);
        } else {
            int up_i, dn_i;
            if (cur_p == 0) {
                up_i = fy >> 1;
                dn_i = (up_i + 1 < src_h) ? (up_i + 1) : up_i;
            } else {
                dn_i = fy >> 1;
                up_i = (dn_i > 0) ? (dn_i - 1) : 0;
            }
            if (do_adapt) {
                deint_adaptive_row(&d->fb[up_i * CVBS_OUT_W], &d->fb[dn_i * CVBS_OUT_W],
                                   &c->prev_fb[(fy >> 1) * CVBS_OUT_W],
                                   c->prev2_fb ? &c->prev2_fb[up_i * CVBS_OUT_W] : (const uint32_t *)0,
                                   c->prev2_fb ? &c->prev2_fb[dn_i * CVBS_OUT_W] : (const uint32_t *)0,
                                   c->prev3_fb ? &c->prev3_fb[(fy >> 1) * CVBS_OUT_W] : (const uint32_t *)0,
                                   dst);
            } else {
                deint_ela_row(&d->fb[up_i * CVBS_OUT_W], &d->fb[dn_i * CVBS_OUT_W], dst);
            }
        }
    }
}

void fm_cvbs_render_native_rows(const fm_cvbs_demod_t *d, uint32_t *dst, int dst_stride_px,
                                int r0, int r1)
{
    blit_ctx_t b;
    blit_ctx_init(d, &b);
    int rows = blit_ctx_full_frame(&b) ? b.src_h * 2 : b.src_h;
    if (r0 < 0) r0 = 0;
    if (r1 > rows) r1 = rows;
    if (r1 <= r0) return;
    b.dst_argb      = dst;
    b.dst_stride_px = dst_stride_px;
    b.y_base        = r0;
    int span = r1 - r0;
    if (d->parfor && span >= 48) {
        d->parfor(span, native_rows_slice, &b);
    } else {
        native_rows_slice(0, span, 0, &b);
    }
}

void fm_cvbs_blit_band_640x360_aspect(const fm_cvbs_demod_t *d, uint32_t *dst_argb,
                                      int dst_stride_px, int aspect_16_9,
                                      int dst_y0, int dst_y1)
{
    if (dst_y0 < 0) dst_y0 = 0;
    if (dst_y1 > 360) dst_y1 = 360;
    if (dst_y1 <= dst_y0) return;
    blit_ctx_t bctx;
    bctx.d             = d;
    bctx.dst_argb      = dst_argb;
    bctx.dst_stride_px = dst_stride_px;
    bctx.aspect_16_9   = aspect_16_9;
    bctx.src_h         = d->out_h > 0 ? d->out_h : 240;
    bctx.use_bilinear  = (d->video_mode != CVBS_VMODE_RAW_CLR) ? 1 : 0;
    bctx.y_base        = dst_y0;
    bctx.deint_mode    = (int)d->deinterlace_mode;
    bctx.cur_parity    = d->field_parity & 1;
    bctx.interlaced    = (d->interlaced_score >= 2) ? 1 : 0;
    blit_ctx_history(d, &bctx);

    int span = dst_y1 - dst_y0;
    if (d->parfor && span >= 24) {
        d->parfor(span, blit_640x360_slice, &bctx);
    } else {
        blit_640x360_slice(0, span, 0, &bctx);
    }
}

void fm_cvbs_blit_640x360_aspect(const fm_cvbs_demod_t *d, uint32_t *dst_argb,
                                 int dst_stride_px, int aspect_16_9)
{
    fm_cvbs_blit_band_640x360_aspect(d, dst_argb, dst_stride_px, aspect_16_9, 0, 360);
}

void fm_cvbs_blit_640x360(const fm_cvbs_demod_t *d, uint32_t *dst_argb, int dst_stride_px)
{
    fm_cvbs_blit_640x360_aspect(d, dst_argb, dst_stride_px, 1);
}

/* Upstream AP FM-S8 route compatibility alias (127 codes == pi rad/sample). */
int fm_cvbs_process_phase_i8(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count)
{
    return fm_cvbs_process_bb_i8(d, phase, count);
}
