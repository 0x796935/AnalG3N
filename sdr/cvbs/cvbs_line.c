/* cvbs_line.c - one line: despike, low-pass interpolate straight onto the 640-px output grid (line-locked: the
 * same offset from the H edge on every line), burst, adaptive comb, band-pass, demodulation by the carrier
 * table, chroma low-pass, ARGB.
 *
 * Pixels sit at the same place on all lines of a field, and NTSC lines differ by 180 deg of carrier (PAL: lines
 * two apart), so comb lines line up pixel for pixel. The carrier phase is the line's own (from the line count)
 * plus a per-pixel table; the line part is folded into the burst reference, so demodulation is one table
 * multiply per pixel. Loading and rendering touch only their line and per-slice scratch (parallel); the burst
 * PLL is sequential. */
#include "cvbs_int.h"
#include "cvbs_math.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define FC_HZ 5.0e6                  /* input low-pass: video to 4.2 MHz, FM noise (rising with f) above */

static double sincd(double x)
{
    if (m_fabs(x) < 1e-9) return 1.0;
    double s, c;
    m_sincos(CVBS_PI * x, &s, &c);
    return s / (CVBS_PI * x);
}

void cvbs_line_init(cvbs_t *d)
{
    const cvbs_std_t *S = d->std;
    const double fc2 = 2.0 * FC_HZ / (double)d->cfg.fs;
    for (int p = 0; p < SP; p++) {
        double f = (double)p / SP, sum = 0.0, w[ST];
        for (int j = 0; j < ST; j++) {                   /* windowed sinc (Lanczos-4): tap j at offset (j - 3) - f */
            double x = (double)(j - 3) - f;
            w[j] = m_fabs(x) < 4.0 ? sincd(fc2 * x) * sincd(x / 4.0) : 0.0;
            sum += w[j];
        }
        for (int j = 0; j < ST; j++) d->sinc[p][j] = (float)(w[j] / sum);
#if defined(__aarch64__)
        for (int j = 0; j < ST; j++) { union { __fp16 h; uint16_t u; } cv; cv.h = (__fp16)d->sinc[p][j]; d->sinch[p][j] = cv.u; }
#endif
    }
    /* chroma band-pass, 5 taps on the pixel grid: 0 at DC, 1 and flat at fsc */
    double wc = CVBS_2PI * S->fsc * S->act_us * 1e-6 / CVBS_W, s1, c1, s2, c2;
    m_sincos(wc, &s1, &c1);
    m_sincos(2.0 * wc, &s2, &c2);
    /* a0 + 2 a1 + 2 a2 = 0;  a0 + 2 a1 c1 + 2 a2 c2 = 1;  a1 s1 + 2 a2 s2 = 0 */
    double a2 = 1.0 / (2.0 * (c2 - 1.0) - 4.0 * (c1 - 1.0) * s2 / s1), a1 = -2.0 * a2 * s2 / s1;
    d->bp[0] = (float)(-2.0 * a1 - 2.0 * a2);
    d->bp[1] = (float)a1;
    d->bp[2] = (float)a2;
    const double nt[5] = { -a2, -a1, 1.0 - (-2.0 * a1 - 2.0 * a2), -a1, -a2 };   /* notch = 1 - band-pass */
    for (int i = 0; i < 4; i++) {                    /* (notch * [1 1 1] / 3), tap i from the centre */
        double t = 0.0;
        for (int k = -1; k <= 1; k++) { int j = i + k + 2; if (j >= 0 && j < 5) t += nt[j]; }
        d->mk[i] = (float)(t / 3.0);
    }
    d->pp = S->act_us * d->spu / CVBS_W;
    d->lo_gb = 0.0;
}

/* carrier tables for the current line length (sequential, before a strip's lines are loaded) */
void cvbs_line_grid(cvbs_t *d)
{
    if (d->lo_gb == d->gb) return;
    const cvbs_std_t *S = d->std;
    const double wsc = CVBS_2PI * (S->fsc / S->fh) / d->gb;       /* carrier, rad per input sample */
    d->dth = wsc * d->pp;
    d->th0 = wsc * (S->act_us0 * d->spu + 0.5 * d->pp);
    for (int j = 0; j < PX_N; j++) {
        double s, c;
        m_sincos(d->dth * (double)(j - PXO), &s, &c);
        d->lo_c[j] = (float)c;
        d->lo_s[j] = (float)s;
    }
    d->lo_gb = d->gb;
}

/* carrier phase at the H edge of line lam, with fsc locked to fh (slow drift is tracked by the burst PLL) */
static double line_phase(const cvbs_std_t *S, int64_t lam)
{
    double ratio = S->fsc / S->fh, fr = ratio - m_floor(ratio);
    double x = (double)(lam % 1000000) * fr;
    return CVBS_2PI * (x - m_floor(x));
}

#if defined(__aarch64__)
/* cvbs_line_load's input stage in half precision (cfg.fp16): clamp, FM click removal and the 8-tap interpolation,
 * 8 output pixels per pass (one 8-lane multiply each, then a pairwise-add tree). Returns the click count. */
__attribute__((target("fullfp16")))
static int load_px_f16(const cvbs_t *d, const int8_t *b1, int n1, const int8_t *b2, int nin, float lo, float hi, float sg,
                       float spk, float agree, uint64_t P, uint64_t Q, cvbs_scr_t *sc, float *px)
{
    _Float16 *x = (_Float16 *)sc->hraw, *x2 = (_Float16 *)sc->hraw2;
    const _Float16 hlo = (_Float16)lo, hhi = (_Float16)hi, hsg = (_Float16)sg, hspk = (_Float16)spk, hag = (_Float16)agree;
    int nclk = 0;
    const _Float16 h05 = (_Float16)0.5f, z = (_Float16)0;
    if (d->yuv) {   /* HYBRID: clamp + click removal in one pass from the ring bytes (see despike_fused) */
        const int8_t *b = b1;
        if (n1 < nin) {
            int8_t *t = (int8_t *)sc->raw;
            for (int i = 0; i < n1; i++) t[i] = b1[i];
            for (int i = n1; i < nin; i++) t[i] = b2[i - n1];
            b = t;
        }
#define HCL(v) ({ _Float16 _t = hsg * (_Float16)(v); _t < hlo ? hlo : (_t > hhi ? hhi : _t); })
        x2[0] = HCL(b[0]);
        x2[nin - 1] = HCL(b[nin - 1]);
        const float16x8_t vlo = vdupq_n_f16(hlo), vhi = vdupq_n_f16(hhi), vsg = vdupq_n_f16(hsg);
        const float16x8_t vspk = vdupq_n_f16(hspk), vag = vdupq_n_f16(hag), vh = vdupq_n_f16(h05);
        uint16x8_t cnt = vdupq_n_u16(0);
        int i = 1;
        for (; i + 15 <= nin; i += 8) {             /* 8 outputs per pass, window b[i-1 .. i+14] */
            int8x16_t r = vld1q_s8(b + i - 1);
            float16x8_t v0 = vcvtq_f16_s16(vmovl_s8(vget_low_s8(r))), v1 = vcvtq_f16_s16(vmovl_high_s8(r));
            v0 = vminq_f16(vmaxq_f16(vmulq_f16(vsg, v0), vlo), vhi);
            v1 = vminq_f16(vmaxq_f16(vmulq_f16(vsg, v1), vlo), vhi);
            float16x8_t pv = v0, cv = vextq_f16(v0, v1, 1), nv = vextq_f16(v0, v1, 2);
            float16x8_t m = vmulq_f16(vh, vaddq_f16(pv, nv));
            uint16x8_t click = vandq_u16(vcgtq_f16(vabdq_f16(cv, m), vspk), vcltq_f16(vabdq_f16(pv, nv), vag));
            vst1q_f16((float16_t *)(x2 + i), vbslq_f16(click, m, cv));
            cnt = vsubq_u16(cnt, click);
        }
        nclk = (int)vaddvq_u16(cnt);
        for (; i < nin - 1; i++) {
            _Float16 pv = HCL(b[i - 1]), cv = HCL(b[i]), nv = HCL(b[i + 1]);
            _Float16 m = h05 * (pv + nv), e = cv - m, g = pv - nv;
            int click = (int)((e < z ? -e : e) > hspk) & (int)((g < z ? -g : g) < hag);
            x2[i] = click ? m : cv;
            nclk += click;
        }
#undef HCL
    } else {
    for (int i = 0; i < n1; i++) { _Float16 t = hsg * (_Float16)b1[i]; x[i] = t < hlo ? hlo : (t > hhi ? hhi : t); }
    for (int i = n1; i < nin; i++) { _Float16 t = hsg * (_Float16)b2[i - n1]; x[i] = t < hlo ? hlo : (t > hhi ? hhi : t); }
    x2[0] = x[0];
    x2[nin - 1] = x[nin - 1];
    for (int i = 1; i < nin - 1; i++) {
        _Float16 m = h05 * (x[i - 1] + x[i + 1]), e = x[i] - m, g = x[i - 1] - x[i + 1];
        int click = (int)((e < z ? -e : e) > hspk) & (int)((g < z ? -g : g) < hag);
        x2[i] = click ? m : x[i];
        nclk += click;
    }
    }
    const float16_t *tab = (const float16_t *)&d->sinch[0][0];
    const float16_t *xs = (const float16_t *)x2;
    int j = 0;
    for (; j + 8 <= PX_N; j += 8) {
        float16x8_t t[8];
        for (int k = 0; k < 8; k++, P += Q)
            t[k] = vmulq_f16(vld1q_f16(tab + ((P >> 26) & (SP - 1)) * ST), vld1q_f16(xs + (P >> 32) - 3));
        float16x8_t r = vpaddq_f16(vpaddq_f16(vpaddq_f16(t[0], t[1]), vpaddq_f16(t[2], t[3])),
                                   vpaddq_f16(vpaddq_f16(t[4], t[5]), vpaddq_f16(t[6], t[7])));
        vst1q_f32(px + j, vcvt_f32_f16(vget_low_f16(r)));
        vst1q_f32(px + j + 4, vcvt_high_f32_f16(r));
    }
    for (; j < PX_N; j++, P += Q) {
        const float16_t *h = tab + ((P >> 26) & (SP - 1)) * ST, *xx = xs + (P >> 32) - 3;
        float acc = 0.0f;
        for (int k = 0; k < ST; k++) acc += (float)h[k] * (float)xx[k];
        px[j] = acc;
    }
    return nclk;
}
#endif

/* HYBRID input stage in one pass over the baseband: clamp + FM click removal straight from the int8 ring bytes into
 * sc->raw2 (the same values as the two-pass Quality code: no float copy of the line in between). A line across the
 * ring end is first made contiguous in sc->hraw. Returns the click count. */
static int despike_fused(const int8_t *b1, int n1, const int8_t *b2, int nin, float lo, float hi, float sg, float spk,
                         float agree, cvbs_scr_t *sc)
{
    const int8_t *b = b1;
    if (n1 < nin) {
        int8_t *t = (int8_t *)sc->hraw;              /* LRAW + 8 uint16 >= LRAW bytes */
        for (int i = 0; i < n1; i++) t[i] = b1[i];
        for (int i = n1; i < nin; i++) t[i] = b2[i - n1];
        b = t;
    }
    float *x2 = sc->raw2;
    x2[0] = clampf(sg * (float)b[0], lo, hi);
    x2[nin - 1] = clampf(sg * (float)b[nin - 1], lo, hi);
    int nclk = 0, i = 1;
#if defined(__aarch64__)
    /* 4 outputs per pass from one 8-byte load: window x[i-1 .. i+4] in two vectors, neighbours by vext */
    const float32x4_t vlo = vdupq_n_f32(lo), vhi = vdupq_n_f32(hi), vsg = vdupq_n_f32(sg);
    const float32x4_t vspk = vdupq_n_f32(spk), vag = vdupq_n_f32(agree), h = vdupq_n_f32(0.5f);
    uint32x4_t cnt = vdupq_n_u32(0);
    for (; i + 7 <= nin; i += 4) {                   /* reads b[i-1 .. i+6] */
        int16x8_t w = vmovl_s8(vld1_s8(b + i - 1));
        float32x4_t v0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(w))), v1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(w)));
        v0 = vminq_f32(vmaxq_f32(vmulq_f32(vsg, v0), vlo), vhi);
        v1 = vminq_f32(vmaxq_f32(vmulq_f32(vsg, v1), vlo), vhi);
        float32x4_t p = v0, c = vextq_f32(v0, v1, 1), n = vextq_f32(v0, v1, 2);
        float32x4_t m = vmulq_f32(h, vaddq_f32(p, n));
        uint32x4_t click = vandq_u32(vcgtq_f32(vabdq_f32(c, m), vspk), vcltq_f32(vabdq_f32(p, n), vag));
        vst1q_f32(x2 + i, vbslq_f32(click, m, c));
        cnt = vsubq_u32(cnt, click);                 /* click lanes are all-ones = -1 */
    }
    nclk = (int)vaddvq_u32(cnt);
#endif
    for (; i < nin - 1; i++) {
        float p = clampf(sg * (float)b[i - 1], lo, hi), c = clampf(sg * (float)b[i], lo, hi), n = clampf(sg * (float)b[i + 1], lo, hi);
        float m = 0.5f * (p + n);
        int click = (int)(m_fabsf(c - m) > spk) & (int)(m_fabsf(p - n) < agree);
        x2[i] = click ? m : c;
        nclk += click;
    }
    return nclk;
}

/* low-pass interpolation of x2 onto the pixel grid (32.32 fixed-point position): the Quality f32 loop */
static void interp_f32(const cvbs_t *d, const float *x2, uint64_t P, uint64_t Q, float *px)
{
    int j = 0;
#if defined(__aarch64__)
    for (; j + 4 <= PX_N; j += 4) {
        float32x4_t t[4];
        for (int i = 0; i < 4; i++, P += Q) {
            const float *h = d->sinc[(P >> 26) & (SP - 1)], *xx = x2 + (P >> 32) - 3;
            t[i] = vfmaq_f32(vmulq_f32(vld1q_f32(h), vld1q_f32(xx)), vld1q_f32(h + 4), vld1q_f32(xx + 4));
        }
        vst1q_f32(px + j, vpaddq_f32(vpaddq_f32(t[0], t[1]), vpaddq_f32(t[2], t[3])));
    }
#endif
    for (; j < PX_N; j++, P += Q) {
        const float *h = d->sinc[(P >> 26) & (SP - 1)], *xx = x2 + (P >> 32) - 3;
        px[j] = h[0] * xx[0] + h[1] * xx[1] + h[2] * xx[2] + h[3] * xx[3] + h[4] * xx[4] + h[5] * xx[5] + h[6] * xx[6] + h[7] * xx[7];
    }
}

void cvbs_line_load(cvbs_t *d, const cvbs_view_t *v, int64_t lam, cvbs_scr_t *sc)
{
    cvbs_aline_t *a = &d->al[lam & (NAL - 1)];
    if (a->lam == lam) return;
    a->lam = lam;
    a->ok = 0;
    const cvbs_std_t *S = d->std;
    const double pp = d->pp;
    const double pos0 = cvbs_gt(d, lam) + S->act_us0 * d->spu + (0.5 - PXO) * pp, pend = pos0 + (PX_N - 1) * pp;
    if (pos0 - 4.0 < (double)v->floor || pend + 8.0 > (double)v->wr) return;
    if (cvbs_in_hole(v, pos0 - 4.0, pend + 5.0)) return;

    /* input: clamp to the plausible range, then remove lone FM clicks (spike far off two agreeing neighbours) */
    const int64_t i0 = (int64_t)m_floor(pos0) - 3;
    int nin = (int)(pend - (double)i0) + 6;
    if (nin > LRAW) nin = LRAW;
    const float span = (float)S->span_ratio * d->sync_h;
    const float lo = d->tip - 0.6f * d->sync_h, hi = d->blank + 2.2f * span;
    const float sg = d->cfg.invert ? -1.0f : 1.0f;
    const uint64_t mask = v->mask, rs = (uint64_t)i0 & mask;
    int n1 = (int)(mask + 1 - rs) < nin ? (int)(mask + 1 - rs) : nin;     /* split at the ring wrap */
    const int8_t *b1 = (const int8_t *)v->buf + rs, *b2 = (const int8_t *)v->buf;
    const float spk = 0.5f * span, agree = 0.25f * span;
    uint64_t P = (uint64_t)((pos0 - (double)i0) * 4294967296.0), Q = (uint64_t)(pp * 4294967296.0);
    float *px = a->px;
    a->nin = nin;
#if defined(__aarch64__)
    if (d->cfg.fp16)
        a->nclk = load_px_f16(d, b1, n1, b2, nin, lo, hi, sg, spk, agree, P, Q, sc, px);
    else
#endif
    if (d->yuv) {
        a->nclk = despike_fused(b1, n1, b2, nin, lo, hi, sg, spk, agree, sc);
        interp_f32(d, sc->raw2, P, Q, px);
    } else
    {
        float *x = sc->raw, *x2 = sc->raw2;
        for (int i = 0; i < n1; i++) x[i] = clampf(sg * (float)b1[i], lo, hi);
        for (int i = n1; i < nin; i++) x[i] = clampf(sg * (float)b2[i - n1], lo, hi);
        x2[0] = x[0];
        x2[nin - 1] = x[nin - 1];
        int nclk = 0;
        for (int i = 1; i < nin - 1; i++) {
            float m = 0.5f * (x[i - 1] + x[i + 1]);
            int click = (int)(m_fabsf(x[i] - m) > spk) & (int)(m_fabsf(x[i - 1] - x[i + 1]) < agree);
            x2[i] = click ? m : x[i];
            nclk += click;
        }
        a->nclk = nclk;

        /* low-pass interpolation onto the pixel grid (32.32 fixed-point position) */
        int j = 0;
#if defined(__aarch64__)
        /* 4 outputs per pass: independent chains, one pairwise-add tree for all 4 sums (in-order A55) */
        for (; j + 4 <= PX_N; j += 4) {
            float32x4_t t[4];
            for (int i = 0; i < 4; i++, P += Q) {
                const float *h = d->sinc[(P >> 26) & (SP - 1)], *xx = x2 + (P >> 32) - 3;
                t[i] = vfmaq_f32(vmulq_f32(vld1q_f32(h), vld1q_f32(xx)), vld1q_f32(h + 4), vld1q_f32(xx + 4));
            }
            vst1q_f32(px + j, vpaddq_f32(vpaddq_f32(t[0], t[1]), vpaddq_f32(t[2], t[3])));
        }
#endif
        for (; j < PX_N; j++, P += Q) {
            const float *h = d->sinc[(P >> 26) & (SP - 1)], *xx = x2 + (P >> 32) - 3;
            px[j] = h[0] * xx[0] + h[1] * xx[1] + h[2] * xx[2] + h[3] * xx[3] + h[4] * xx[4] + h[5] * xx[5] + h[6] * xx[6] + h[7] * xx[7];
        }
    }

    /* burst phasor, absolute carrier phase: sum y exp(-j (TH + dth x)), TH = the line's phase at pixel 0 */
    const int k0 = PXO + (int)((S->burst_us0 - S->act_us0) * d->spu / pp), k1 = PXO + (int)((S->burst_us1 - S->act_us0) * d->spu / pp);
    float mean = 0.0f, zr = 0.0f, zi = 0.0f;
    for (int k = k0; k < k1; k++) mean += px[k];
    mean /= (float)(k1 - k0);
    for (int k = k0; k < k1; k++) {
        float y = px[k] - mean;
        zr += y * d->lo_c[k];
        zi -= y * d->lo_s[k];
    }
    double sn, cs;
    m_sincos(line_phase(S, lam) + d->th0, &sn, &cs);
    a->cth = (float)cs;
    a->sth = (float)sn;
    a->bre = 2.0f * (zr * a->cth + zi * a->sth) / (float)(k1 - k0);
    a->bim = 2.0f * (zi * a->cth - zr * a->sth) / (float)(k1 - k0);
    a->ok = 1;
}

static const cvbs_aline_t *slot(const cvbs_t *d, int64_t lam)
{
    const cvbs_aline_t *a = &d->al[lam & (NAL - 1)];
    return (a->lam == lam && a->ok) ? a : 0;
}

/* Burst PLL (EMA over lines), ACC and colour killer for one row; sequential over the rows of a strip.
 * Demod: burst at +90 deg (-U axis): U = -Re(z conj r), V = -Im(z conj r); PAL V switch from the line's own
 * burst swing; ACC brings the burst to its standard amplitude (gain capped at 4). */
/* burst of line lam on the reference axis: PAL bursts swing +-45 deg about -U with the V switch, undone with the
 * learned switch polarity. 0 if the line has no burst. */
static int burst_axis(const cvbs_t *d, int64_t lam, float *re, float *im, float *sw)
{
    const cvbs_aline_t *a = slot(d, lam);
    if (!a) return 0;
    *re = a->bre; *im = a->bim; *sw = 1.0f;
    if (d->std->id == CVBS_PAL) {
        *sw = (d->pal_pol >= 0.0f ? 1.0f : -1.0f) * ((lam & 1) ? -1.0f : 1.0f);
        const float h = 0.70710678f, ci = *sw < 0.0f ? -h : h;        /* rotate by -+45 deg */
        float nr = a->bre * h - a->bim * ci, ni = a->bre * ci + a->bim * h;
        *re = nr; *im = ni;
    }
    return 1;
}

static inline float cosang(float ar, float ai, float br, float bi)
{
    return (ar * br + ai * bi) / (m_sqrtf((ar * ar + ai * ai) * (br * br + bi * bi)) + 1e-12f);
}

/* Burst reference for one row; sequential over a strip, whose lines (and the comb lines after it) are loaded.
 * EMA over lines against burst noise, but the burst also steps (the camera's line timing jumps across a hole and
 * wanders, by up to ~1 sample = 84 deg NTSC): a burst > 30 deg off the reference whose next two lines agree with
 * it is a step, taken at once (an EMA would smear it into a fading hue streak); off alone, an outlier, skipped.
 * After 8 skipped in a row, plain EMA again, so a burst that turned to noise still reaches the colour killer. */
void cvbs_line_chroma_ref(cvbs_t *d, int64_t lam, cvbs_rowc_t *rc)
{
    const cvbs_std_t *S = d->std;
    const cvbs_aline_t *a = slot(d, lam);
    const float span = (float)S->span_ratio * d->sync_h;
    float sw = 1.0f, br, bi;
    if (a) {
        float bmag = m_sqrtf(a->bre * a->bre + a->bim * a->bim);
        float rm = m_sqrtf(d->ref_re * d->ref_re + d->ref_im * d->ref_im);
        if (S->id == CVBS_PAL && rm > 0.05f * bmag) {  /* learn the V-switch polarity against the line number */
            float side = a->bim * d->ref_re - a->bre * d->ref_im;   /* > 0: +45 side, switch -1 */
            float alt = (lam & 1) ? -1.0f : 1.0f;
            d->pal_pol = 0.9f * d->pal_pol + 0.1f * (side > 0.0f ? -alt : alt);
        }
        burst_axis(d, lam, &br, &bi, &sw);
        if (d->yuv) {   /* HYBRID: same phase as the burst comb_d lines before (NTSC every line, PAL every second) */
            float pr, pi, ps;
            if (burst_axis(d, lam - S->comb_d, &pr, &pi, &ps))
                d->agree = 0.9f * d->agree + (cosang(br, bi, pr, pi) > 0.7f ? 0.1f : 0.0f);
        }
        int ema = 1;
        if (rm > 0.05f * bmag && cosang(br, bi, d->ref_re, d->ref_im) < 0.866f && d->burst_rej < 8) {
            float r1, i1, r2, i2, s1, s2;
            ema = 0;
            if (burst_axis(d, lam + 1, &r1, &i1, &s1) && burst_axis(d, lam + 2, &r2, &i2, &s2) &&
                cosang(br, bi, r1, i1) > 0.94f && cosang(br, bi, r2, i2) > 0.94f) {
                float sr = br + r1 + r2, si = bi + i1 + i2, k = rm / (m_sqrtf(sr * sr + si * si) + 1e-12f);
                d->ref_re = sr * k; d->ref_im = si * k;          /* step: new direction, same magnitude */
                d->burst_rej = 0;
            } else {
                d->burst_rej++;
            }
        }
        if (ema) {
            d->ref_re = 0.85f * d->ref_re + 0.15f * br;
            d->ref_im = 0.85f * d->ref_im + 0.15f * bi;
            d->burst_rej = 0;
        }
        d->ref_mag = 0.85f * d->ref_mag + 0.15f * bmag;
    }
    float rmag = m_sqrtf(d->ref_re * d->ref_re + d->ref_im * d->ref_im);
    float norm = rmag / ((float)S->burst_amp * span), coh = d->ref_mag > 0.0f ? rmag / d->ref_mag : 0.0f;
    if (!d->color_on && norm > 0.30f && coh > 0.70f) d->color_on = 1;
    /* HYBRID: bursts that keep agreeing line to line are a weak real burst, not noise (random phases agree ~25 %
     * of the time): hold the colour down to 0.08 of the standard level before the killer */
    const int hold = d->yuv && d->agree > 0.6f && norm > 0.08f;
    if (d->color_on && (norm < 0.18f || coh < 0.45f) && !hold) d->color_on = 0;
    d->st.burst = norm;
    d->st.color = d->color_on;
    rc->color = a && d->cfg.mode == CVBS_MODE_COLOR && d->color_on && S->fsc + 0.6e6 < 0.5 * (double)d->cfg.fs;
    if (!rc->color) return;
    rc->rre = d->ref_re / rmag;
    rc->rim = d->ref_im / rmag;
    float g = (float)S->burst_amp * span / rmag;
    if (g > 4.0f) g = 4.0f;
    g *= (float)(d->cfg.sat_pct > 0 ? d->cfg.sat_pct : 60) * 0.01f;   /* standard level looks garish on FPV cameras */
    if (S->id != CVBS_PAL && d->cfg.ntsc_vsign < 0) sw = -1.0f;
    rc->gu = -2.0f * g / span;
    rc->gv = rc->gu * sw;
}

/* One row, in chunks of CH pixels through every stage, so the intermediates stay in L1 (the A55's 32 KB L1 does
 * not hold whole-row arrays for all stages, and it has no L2 here: whole-row passes ran at a third of the speed). */
#define CH 64                                               /* CVBS_W % CH == 0 */
#ifndef LUMA_C
#define LUMA_C 4.0f                                         /* luma [1 C 1] / (C + 2) */
#endif
#define CORE2 (0.03f * 0.03f)
/* HYBRID: decoded (y, u, v) -> BT.709 Y'CbCr, through R = y + 1.1403 v, G = y - 0.3947 u - 0.5806 v, B = y + 2.0325 u */
#define K709_YU (0.0722f * 2.0325f - 0.7152f * 0.3947f)
#define K709_YV (0.2126f * 1.1403f - 0.7152f * 0.5806f)
#define K709_BU ((2.0325f - K709_YU) / 1.8556f)
#define K709_BV (-K709_YV / 1.8556f)
#define K709_RU (-K709_YU / 1.5748f)
#define K709_RV ((1.1403f - K709_YV) / 1.5748f)

/* single precision: any CPU */
#if defined(__aarch64__)
#define recip(v) ({ float32x4_t _v = (v), _r = vrecpeq_f32(_v); vmulq_f32(_r, vrecpsq_f32(_v, _r)); })   /* ~1e-5 rel. */
#define RENDER_YUV_NEON \
        {\
            const float32x4_t vbl = vdupq_n_f32(bl), vinv = vdupq_n_f32(inv), z = vdupq_n_f32(0.0f), one = vdupq_n_f32(1.0f);\
            const float32x4_t k255 = vdupq_n_f32(255.0f), half = vdupq_n_f32(0.5f);\
            for (; i + 4 <= CH; i += 4) {\
                float32x4_t y = vmulq_f32(vsubq_f32(vld1q_f32(Y + i), vbl), vinv);\
                float32x4_t sat = vmulq_f32(vminq_f32(vmaxq_f32(vmulq_n_f32(vsubq_f32(vdupq_n_f32(1.04f), y), 1.0f / 0.12f), z), one),\
                                            vminq_f32(vmaxq_f32(vmulq_n_f32(y, 1.0f / 0.05f), z), one));\
                float32x4_t r0 = vld1q_f32(U + i), i0 = vld1q_f32(V + i);\
                float32x4_t uu = vmulq_f32(vmulq_n_f32(sat, gu), vfmaq_n_f32(vmulq_n_f32(r0, rre), i0, rim));\
                float32x4_t vv = vmulq_f32(vmulq_n_f32(sat, gv), vfmsq_n_f32(vmulq_n_f32(i0, rre), r0, rim));\
                float32x4_t m2v = vfmaq_f32(vmulq_f32(uu, uu), vv, vv), cr = vmulq_f32(m2v, recip(vaddq_f32(m2v, vdupq_n_f32(CORE2))));\
                uu = vmulq_f32(uu, cr);\
                vv = vmulq_f32(vv, cr);\
                float32x4_t R = vfmaq_n_f32(y, vv, 1.1403f), B = vfmaq_n_f32(y, uu, 2.0325f);\
                float32x4_t G = vfmsq_n_f32(vfmsq_n_f32(y, uu, 0.3947f), vv, 0.5806f);\
                uint32x4_t ri = vcvtq_u32_f32(vfmaq_f32(half, vminq_f32(vmaxq_f32(R, z), one), k255));\
                uint32x4_t gi = vcvtq_u32_f32(vfmaq_f32(half, vminq_f32(vmaxq_f32(G, z), one), k255));\
                uint32x4_t bi = vcvtq_u32_f32(vfmaq_f32(half, vminq_f32(vmaxq_f32(B, z), one), k255));\
                uint32x4_t px = vorrq_u32(vorrq_u32(vshlq_n_u32(ri, 16), vshlq_n_u32(gi, 8)), vorrq_u32(bi, vdupq_n_u32(0xff000000u)));\
                vst1q_u32(o + i, px);\
            }\
        }
#else
#define RENDER_YUV_NEON
#endif
#define CF float
#define RNAME render_f32
#define RSUF _f32
#define RATTR
#include "cvbs_render.inc"
#undef CF
#undef RNAME
#undef RSUF
#undef RATTR
#undef RENDER_YUV_NEON

/* HYBRID: the same renderer writing YUV rows, 8 pixels per pass */
#if defined(__aarch64__)
#define RENDER_OUT_YUV_NEON \
        {\
            const float32x4_t vbl = vdupq_n_f32(bl), vinv = vdupq_n_f32(inv), z = vdupq_n_f32(0.0f), one = vdupq_n_f32(1.0f);\
            const float32x4_t c255 = vdupq_n_f32(255.0f), cy0 = vdupq_n_f32(16.5f), cc0 = vdupq_n_f32(128.5f);\
            for (; i + 8 <= CH; i += 8) {\
                float32x4_t yo[2], cb[2], cr[2];\
                for (int h = 0; h < 2; h++) {\
                    float32x4_t y = vmulq_f32(vsubq_f32(vld1q_f32(Y + i + 4 * h), vbl), vinv);\
                    float32x4_t sat = vmulq_f32(vminq_f32(vmaxq_f32(vmulq_n_f32(vsubq_f32(vdupq_n_f32(1.04f), y), 1.0f / 0.12f), z), one),\
                                                vminq_f32(vmaxq_f32(vmulq_n_f32(y, 1.0f / 0.05f), z), one));\
                    float32x4_t r0 = vld1q_f32(U + i + 4 * h), i0 = vld1q_f32(V + i + 4 * h);\
                    float32x4_t uu = vmulq_f32(vmulq_n_f32(sat, gu), vfmaq_n_f32(vmulq_n_f32(r0, rre), i0, rim));\
                    float32x4_t vv = vmulq_f32(vmulq_n_f32(sat, gv), vfmsq_n_f32(vmulq_n_f32(i0, rre), r0, rim));\
                    float32x4_t m2v = vfmaq_f32(vmulq_f32(uu, uu), vv, vv), cr2 = vmulq_f32(m2v, recip(vaddq_f32(m2v, vdupq_n_f32(CORE2))));\
                    uu = vmulq_f32(uu, cr2);\
                    vv = vmulq_f32(vv, cr2);\
                    yo[h] = vfmaq_n_f32(vfmaq_n_f32(y, uu, K709_YU), vv, K709_YV);\
                    cb[h] = vfmaq_n_f32(vmulq_n_f32(uu, K709_BU), vv, K709_BV);\
                    cr[h] = vfmaq_n_f32(vmulq_n_f32(uu, K709_RU), vv, K709_RV);\
                }\
                uint32x4_t y0 = vcvtq_u32_f32(vminq_f32(vmaxq_f32(vfmaq_n_f32(cy0, yo[0], 219.0f), z), c255));\
                uint32x4_t y1 = vcvtq_u32_f32(vminq_f32(vmaxq_f32(vfmaq_n_f32(cy0, yo[1], 219.0f), z), c255));\
                vst1_u8(oy + i, vmovn_u16(vcombine_u16(vmovn_u32(y0), vmovn_u32(y1))));\
                uint32x4_t b4 = vcvtq_u32_f32(vminq_f32(vmaxq_f32(vfmaq_n_f32(cc0, vpaddq_f32(cb[0], cb[1]), 112.0f), z), c255));\
                uint32x4_t r4 = vcvtq_u32_f32(vminq_f32(vmaxq_f32(vfmaq_n_f32(cc0, vpaddq_f32(cr[0], cr[1]), 112.0f), z), c255));\
                uint32x2_t br = vreinterpret_u32_u8(vmovn_u16(vcombine_u16(vmovn_u32(b4), vmovn_u32(r4))));\
                vst1_lane_u32((uint32_t *)(ocb + i / 2), br, 0);\
                vst1_lane_u32((uint32_t *)(ocr + i / 2), br, 1);\
            }\
        }
#else
#define RENDER_OUT_YUV_NEON
#endif
#define RYUV
#define CF float
#define RNAME render_yuv_f32
#define RSUF _yf32
#define RATTR
#include "cvbs_render.inc"
#undef CF
#undef RNAME
#undef RSUF
#undef RATTR
#undef RENDER_OUT_YUV_NEON
#undef RYUV

/* half precision: AArch64 with FEAT_FP16 (cfg.fp16, set by the caller from HWCAP_ASIMDHP) */
#if defined(__aarch64__)
#define recip16(v) ({ float16x8_t _v = (v), _r = vrecpeq_f16(_v); vmulq_f16(_r, vrecpsq_f16(_v, _r)); })
#define RENDER_YUV_NEON \
        { \
            const float16x8_t vbl = vdupq_n_f16(bl), vinv = vdupq_n_f16(inv), z = vdupq_n_f16(0), one = vdupq_n_f16(1); \
            const float16x8_t k255 = vdupq_n_f16(255), half = vdupq_n_f16(0.5f), core = vdupq_n_f16(CORE2); \
            const float16_t hgu = (float16_t)gu, hgv = (float16_t)gv, hre = (float16_t)rre, him = (float16_t)rim; \
            for (; i + 8 <= CH; i += 8) { \
                float16x8_t y = vmulq_f16(vsubq_f16(vld1q_f16((const float16_t *)(Y + i)), vbl), vinv); \
                float16x8_t sat = vmulq_f16(vminq_f16(vmaxq_f16(vmulq_n_f16(vsubq_f16(vdupq_n_f16(1.04f), y), (float16_t)(1.0f / 0.12f)), z), one), \
                                            vminq_f16(vmaxq_f16(vmulq_n_f16(y, (float16_t)(1.0f / 0.05f)), z), one)); \
                float16x8_t r0 = vld1q_f16((const float16_t *)(U + i)), i0 = vld1q_f16((const float16_t *)(V + i)); \
                float16x8_t uu = vmulq_f16(vmulq_n_f16(sat, hgu), vfmaq_n_f16(vmulq_n_f16(r0, hre), i0, him)); \
                float16x8_t vv = vmulq_f16(vmulq_n_f16(sat, hgv), vfmsq_n_f16(vmulq_n_f16(i0, hre), r0, him)); \
                float16x8_t m2v = vfmaq_f16(vmulq_f16(uu, uu), vv, vv), cr = vmulq_f16(m2v, recip16(vaddq_f16(m2v, core))); \
                uu = vmulq_f16(uu, cr); \
                vv = vmulq_f16(vv, cr); \
                float16x8_t R = vfmaq_n_f16(y, vv, (float16_t)1.1403f), B = vfmaq_n_f16(y, uu, (float16_t)2.0325f); \
                float16x8_t G = vfmsq_n_f16(vfmsq_n_f16(y, uu, (float16_t)0.3947f), vv, (float16_t)0.5806f); \
                uint16x8_t ri = vcvtq_u16_f16(vfmaq_f16(half, vminq_f16(vmaxq_f16(R, z), one), k255)); \
                uint16x8_t gi = vcvtq_u16_f16(vfmaq_f16(half, vminq_f16(vmaxq_f16(G, z), one), k255)); \
                uint16x8_t bi = vcvtq_u16_f16(vfmaq_f16(half, vminq_f16(vmaxq_f16(B, z), one), k255)); \
                const uint32x4_t aa = vdupq_n_u32(0xff000000u); \
                vst1q_u32(o + i, vorrq_u32(vorrq_u32(vshlq_n_u32(vmovl_u16(vget_low_u16(ri)), 16), vshlq_n_u32(vmovl_u16(vget_low_u16(gi)), 8)), \
                                           vorrq_u32(vmovl_u16(vget_low_u16(bi)), aa))); \
                vst1q_u32(o + i + 4, vorrq_u32(vorrq_u32(vshlq_n_u32(vmovl_u16(vget_high_u16(ri)), 16), vshlq_n_u32(vmovl_u16(vget_high_u16(gi)), 8)), \
                                               vorrq_u32(vmovl_u16(vget_high_u16(bi)), aa))); \
            } \
        }
#define CF _Float16
#define RNAME render_f16
#define RSUF _f16
#define RATTR __attribute__((target("fullfp16")))
#include "cvbs_render.inc"
#undef CF
#undef RNAME
#undef RSUF
#undef RATTR
#undef RENDER_YUV_NEON

#define RENDER_OUT_YUV_NEON \
        { \
            const float16x8_t vbl = vdupq_n_f16(bl), vinv = vdupq_n_f16(inv), z = vdupq_n_f16(0), one = vdupq_n_f16(1); \
            const float16x8_t core = vdupq_n_f16(CORE2), c255 = vdupq_n_f16(255), cy0 = vdupq_n_f16(16.5f), cc0 = vdupq_n_f16(128.5f); \
            const float16_t hgu = (float16_t)gu, hgv = (float16_t)gv, hre = (float16_t)rre, him = (float16_t)rim; \
            for (; i + 8 <= CH; i += 8) { \
                float16x8_t y = vmulq_f16(vsubq_f16(vld1q_f16((const float16_t *)(Y + i)), vbl), vinv); \
                float16x8_t sat = vmulq_f16(vminq_f16(vmaxq_f16(vmulq_n_f16(vsubq_f16(vdupq_n_f16(1.04f), y), (float16_t)(1.0f / 0.12f)), z), one), \
                                            vminq_f16(vmaxq_f16(vmulq_n_f16(y, (float16_t)(1.0f / 0.05f)), z), one)); \
                float16x8_t r0 = vld1q_f16((const float16_t *)(U + i)), i0 = vld1q_f16((const float16_t *)(V + i)); \
                float16x8_t uu = vmulq_f16(vmulq_n_f16(sat, hgu), vfmaq_n_f16(vmulq_n_f16(r0, hre), i0, him)); \
                float16x8_t vv = vmulq_f16(vmulq_n_f16(sat, hgv), vfmsq_n_f16(vmulq_n_f16(i0, hre), r0, him)); \
                float16x8_t m2v = vfmaq_f16(vmulq_f16(uu, uu), vv, vv), cr2 = vmulq_f16(m2v, recip16(vaddq_f16(m2v, core))); \
                uu = vmulq_f16(uu, cr2); \
                vv = vmulq_f16(vv, cr2); \
                float16x8_t yo = vfmaq_n_f16(vfmaq_n_f16(y, uu, (float16_t)K709_YU), vv, (float16_t)K709_YV); \
                float16x8_t cb = vfmaq_n_f16(vmulq_n_f16(uu, (float16_t)K709_BU), vv, (float16_t)K709_BV); \
                float16x8_t cr = vfmaq_n_f16(vmulq_n_f16(uu, (float16_t)K709_RU), vv, (float16_t)K709_RV); \
                uint16x8_t y8 = vcvtq_u16_f16(vminq_f16(vmaxq_f16(vfmaq_n_f16(cy0, yo, (float16_t)219), z), c255)); \
                vst1_u8(oy + i, vmovn_u16(y8)); \
                uint16x8_t c8 = vcvtq_u16_f16(vminq_f16(vmaxq_f16(vfmaq_n_f16(cc0, vpaddq_f16(cb, cr), (float16_t)112), z), c255)); \
                uint32x2_t br = vreinterpret_u32_u8(vmovn_u16(c8)); \
                vst1_lane_u32((uint32_t *)(ocb + i / 2), br, 0); \
                vst1_lane_u32((uint32_t *)(ocr + i / 2), br, 1); \
            } \
        }
#define RYUV
#define CF _Float16
#define RNAME render_yuv_f16
#define RSUF _yf16
#define RATTR __attribute__((target("fullfp16")))
#include "cvbs_render.inc"
#undef CF
#undef RNAME
#undef RSUF
#undef RATTR
#undef RENDER_OUT_YUV_NEON
#undef RYUV
#endif

void cvbs_line_render(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, cvbs_scr_t *sc, uint32_t *dst,
                      uint8_t *yh, int tnr)
{
    (void)sc;
#if defined(__aarch64__)
    if (d->cfg.fp16) { render_f16(d, lam, rc, dst, yh, tnr); return; }
#endif
    render_f32(d, lam, rc, dst, yh, tnr);
}

void cvbs_line_render_yuv(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, uint8_t *dst)
{
#if defined(__aarch64__)
    if (d->cfg.fp16) { render_yuv_f16(d, lam, rc, dst); return; }
#endif
    render_yuv_f32(d, lam, rc, dst);
}
