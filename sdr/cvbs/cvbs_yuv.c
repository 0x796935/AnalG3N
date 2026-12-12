/* cvbs_yuv.c - HYBRID preset: fields as YUV rows (cvbs.h CVBS_YUV_ROW: Y[640], Cb[320], Cr[320], BT.709 video
 * range). Temporal grain filter, concealment, native (deinterlaced) rows and the 640x360 ARGB DVR canvas. */
#include "cvbs_int.h"
#include "cvbs_math.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define W  CVBS_W
#define C2 (CVBS_W / 2)
#define RB CVBS_YUV_ROW

static inline const uint8_t *frow(const uint32_t *f, int y) { return (const uint8_t *)f + y * RB; }
static inline uint8_t *crow(const cvbs_t *d, int y) { return (uint8_t *)d->fb + y * RB; }
static inline int blend(int c, int p, int w) { return c + (((p - c) * w + 64) >> 7); }   /* w / 128 of p */

/* ---------------------------------------------------------------- temporal grain filter
 * Per Y pixel: signed difference to the last field of this parity (already filtered: a recursive IIR), summed over
 * 5 px. FM grain is zero-mean and cancels in the sum, motion does not. |sum| <= 15 (static) -> 80/128 = 62.5 % of
 * the previous field; ramps to 0 at |sum| >= 40 (moving). Chroma takes the smaller weight of its pixel pair and of
 * its own change (Cb and Cr each summed over 3 samples: <= 9 still, >= 24 moving): colour can change at the same
 * brightness (a screen, a light), and blending it then leaves coloured trails. */
static inline int grain_w(int s)
{
    s = s < 0 ? -s : s;
    s = ((40 - s) * 13) >> 2;
    return s < 0 ? 0 : s > 80 ? 80 : s;
}

static inline int grain_wc(int s)
{
    s = s < 0 ? -s : s;
    s = ((24 - s) * 43) >> 3;
    return s < 0 ? 0 : s > 80 ? 80 : s;
}

void cvbs_grain_row_ref(uint8_t *cur, const uint8_t *prev)
{
    int16_t db[C2 + 2], dr[C2 + 2];
    for (int i = 0; i < C2; i++) {
        db[i + 1] = (int16_t)(cur[W + i] - prev[W + i]);
        dr[i + 1] = (int16_t)(cur[W + C2 + i] - prev[W + C2 + i]);
    }
    db[0] = db[1]; db[C2 + 1] = db[C2];
    dr[0] = dr[1]; dr[C2 + 1] = dr[C2];
    int16_t dd[W + 4];
    uint8_t wv[W];
    for (int x = 0; x < W; x++) dd[x + 2] = (int16_t)(cur[x] - prev[x]);
    dd[0] = dd[1] = dd[2];
    dd[W + 2] = dd[W + 3] = dd[W + 1];
    for (int x = 0; x < W; x++) wv[x] = (uint8_t)grain_w(dd[x] + dd[x + 1] + dd[x + 2] + dd[x + 3] + dd[x + 4]);
    for (int x = 0; x < W; x++) cur[x] = (uint8_t)blend(cur[x], prev[x], wv[x]);
    for (int i = 0; i < C2; i++) {
        int w = wv[2 * i] < wv[2 * i + 1] ? wv[2 * i] : wv[2 * i + 1];
        int wb = grain_wc(db[i] + db[i + 1] + db[i + 2]), wr = grain_wc(dr[i] + dr[i + 1] + dr[i + 2]);
        w = w < wb ? w : wb;
        w = w < wr ? w : wr;
        cur[W + i] = (uint8_t)blend(cur[W + i], prev[W + i], w);
        cur[W + C2 + i] = (uint8_t)blend(cur[W + C2 + i], prev[W + C2 + i], w);
    }
}

#if defined(__aarch64__)
static inline uint8x8_t blend8(uint8x8_t c8, uint8x8_t p8, int16x8_t w)
{
    int16x8_t c = vreinterpretq_s16_u16(vmovl_u8(c8)), p = vreinterpretq_s16_u16(vmovl_u8(p8));
    return vqmovun_s16(vaddq_s16(c, vrshrq_n_s16(vmulq_s16(vsubq_s16(p, c), w), 7)));
}

void cvbs_grain_row(uint8_t *cur, const uint8_t *prev)   /* bit-identical to cvbs_grain_row_ref */
{
    int16_t dd[W + 8], wv[W];
    for (int x = 0; x < W; x += 16) {
        uint8x16_t c = vld1q_u8(cur + x), p = vld1q_u8(prev + x);
        vst1q_s16(dd + x + 2, vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(c), vget_low_u8(p))));
        vst1q_s16(dd + x + 10, vreinterpretq_s16_u16(vsubl_high_u8(c, p)));
    }
    dd[0] = dd[1] = dd[2];
    dd[W + 2] = dd[W + 3] = dd[W + 1];
    const int16x8_t k40 = vdupq_n_s16(40), z = vdupq_n_s16(0), k80 = vdupq_n_s16(80);
    for (int x = 0; x < W; x += 8) {
        int16x8_t s = vaddq_s16(vaddq_s16(vld1q_s16(dd + x), vld1q_s16(dd + x + 1)),
                                vaddq_s16(vaddq_s16(vld1q_s16(dd + x + 2), vld1q_s16(dd + x + 3)), vld1q_s16(dd + x + 4)));
        int16x8_t w = vshrq_n_s16(vmulq_n_s16(vsubq_s16(k40, vabsq_s16(s)), 13), 2);
        w = vminq_s16(vmaxq_s16(w, z), k80);
        vst1q_s16(wv + x, w);
        vst1_u8(cur + x, blend8(vld1_u8(cur + x), vld1_u8(prev + x), w));
    }
    int16_t db[C2 + 8], dr[C2 + 8];
    for (int i = 0; i < C2; i += 16) {
        uint8x16_t cb = vld1q_u8(cur + W + i), pb = vld1q_u8(prev + W + i);
        uint8x16_t cr = vld1q_u8(cur + W + C2 + i), pr = vld1q_u8(prev + W + C2 + i);
        vst1q_s16(db + i + 1, vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(cb), vget_low_u8(pb))));
        vst1q_s16(db + i + 9, vreinterpretq_s16_u16(vsubl_high_u8(cb, pb)));
        vst1q_s16(dr + i + 1, vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(cr), vget_low_u8(pr))));
        vst1q_s16(dr + i + 9, vreinterpretq_s16_u16(vsubl_high_u8(cr, pr)));
    }
    db[0] = db[1]; db[C2 + 1] = db[C2];
    dr[0] = dr[1]; dr[C2 + 1] = dr[C2];
    const int16x8_t k24 = vdupq_n_s16(24);
    for (int i = 0; i < C2; i += 8) {
        int16x8x2_t pr = vld2q_s16(wv + 2 * i);
        int16x8_t w = vminq_s16(pr.val[0], pr.val[1]);
        int16x8_t sb = vaddq_s16(vaddq_s16(vld1q_s16(db + i), vld1q_s16(db + i + 1)), vld1q_s16(db + i + 2));
        int16x8_t sr = vaddq_s16(vaddq_s16(vld1q_s16(dr + i), vld1q_s16(dr + i + 1)), vld1q_s16(dr + i + 2));
        int16x8_t wb = vminq_s16(vmaxq_s16(vshrq_n_s16(vmulq_n_s16(vsubq_s16(k24, vabsq_s16(sb)), 43), 3), z), k80);
        int16x8_t wr = vminq_s16(vmaxq_s16(vshrq_n_s16(vmulq_n_s16(vsubq_s16(k24, vabsq_s16(sr)), 43), 3), z), k80);
        w = vminq_s16(w, vminq_s16(wb, wr));
        vst1_u8(cur + W + i, blend8(vld1_u8(cur + W + i), vld1_u8(prev + W + i), w));
        vst1_u8(cur + W + C2 + i, blend8(vld1_u8(cur + W + C2 + i), vld1_u8(prev + W + C2 + i), w));
    }
}
#else
void cvbs_grain_row(uint8_t *cur, const uint8_t *prev) { cvbs_grain_row_ref(cur, prev); }
#endif

/* ---------------------------------------------------------------- concealment
 * Rows [a, b) not decoded (Wi-Fi burst, radio seize), held at most 2 fields in a row per row:
 *  - the newest field, half-line interpolated when its parity differs (moving content one field stale, never torn);
 *  - per pixel where the same-parity fields show no change (blend_still): the same-parity field itself, exact
 *    raster (full vertical detail, thin OSD strokes).
 * After 2 held fields, on a scene cut (the held picture matches neither decoded neighbour) or with no history:
 * vertical interpolation between the decoded rows around the gap. */
static const uint32_t *same_parity(const cvbs_t *d)
{
    for (int k = 1; k <= 2; k++) {
        int p = 0;
        const uint32_t *f = cvbs_hist_k(d, k, &p);
        if (f && (d->il_score < 2 || p == d->par)) return f;
    }
    return 0;
}

/* row y of the current raster from the newest field (half-line interpolated when the parity differs) */
static void newest_row(const cvbs_t *d, const uint32_t *H1, int p1, int y, uint8_t *o)
{
    const int h = d->rows;
    if (d->il_score < 2 || p1 == d->par) { m_copy32((uint32_t *)o, (const uint32_t *)frow(H1, clampi(y, 0, h - 1)), RB / 4); return; }
    const int ya = d->par ? y : y - 1;
    const uint8_t *A = frow(H1, clampi(ya, 0, h - 1)), *B = frow(H1, clampi(ya + 1, 0, h - 1));
    for (int x = 0; x < RB; x++) o[x] = (uint8_t)((A[x] + B[x] + 1) >> 1);
}

/* still pixels of a held row -> the same-parity field H2 (exact raster). Motion: signed luma change, summed over
 * 5 px, between same-parity fields only (H1/H3 on the rows around, H2/H4 on this row): an interpolated row against
 * a same-parity row would read one-line vertical detail as motion. 0 still .. 256 moving, as the QUALITY fill. */
static void blend_still(const cvbs_t *d, const uint32_t *H1, const uint32_t *H2, const uint32_t *H3, const uint32_t *H4,
                        int y, uint8_t *row)
{
    const int h = d->rows, ya = d->par ? y : y - 1;
    const uint8_t *A1 = frow(H1, clampi(ya, 0, h - 1)), *B1 = frow(H1, clampi(ya + 1, 0, h - 1));
    const uint8_t *A3 = frow(H3, clampi(ya, 0, h - 1)), *B3 = frow(H3, clampi(ya + 1, 0, h - 1));
    const uint8_t *S2 = frow(H2, y), *S4 = frow(H4, y);
    int16_t dA[W + 4], dB[W + 4], dS[W + 4];
    uint16_t wv[W];
    for (int x = 0; x < W; x++) {
        dA[x + 2] = (int16_t)(A1[x] - A3[x]);
        dB[x + 2] = (int16_t)(B1[x] - B3[x]);
        dS[x + 2] = (int16_t)(S2[x] - S4[x]);
    }
    dA[0] = dA[1] = dA[2]; dB[0] = dB[1] = dB[2]; dS[0] = dS[1] = dS[2];
    dA[W + 2] = dA[W + 3] = dA[W + 1]; dB[W + 2] = dB[W + 3] = dB[W + 1]; dS[W + 2] = dS[W + 3] = dS[W + 1];
    for (int x = 0; x < W; x++) {
        int sa = dA[x] + dA[x + 1] + dA[x + 2] + dA[x + 3] + dA[x + 4];
        int sb = dB[x] + dB[x + 1] + dB[x + 2] + dB[x + 3] + dB[x + 4];
        int ss = dS[x] + dS[x + 1] + dS[x + 2] + dS[x + 3] + dS[x + 4];
        sa = sa < 0 ? -sa : sa; sb = sb < 0 ? -sb : sb; ss = ss < 0 ? -ss : ss;
        int m = sa > sb ? sa : sb;
        m = m > ss ? m : ss;
        wv[x] = (uint16_t)clampi((m * 205 >> 10) * 32 - 192, 0, 256);
        row[x] = (uint8_t)(S2[x] + (((row[x] - S2[x]) * (int)wv[x]) >> 8));
    }
    for (int i = 0; i < C2; i++) {
        int w = wv[2 * i] > wv[2 * i + 1] ? wv[2 * i] : wv[2 * i + 1];
        for (int c = W + i; c < RB; c += C2) row[c] = (uint8_t)(S2[c] + (((row[c] - S2[c]) * w) >> 8));
    }
}

void cvbs_conceal_yuv(cvbs_t *d, int a, int b)
{
    const int h = d->rows;
    const int ua = (a > 0 && d->row_ok[a - 1] == 1) ? a - 1 : -1;
    const int lb = (b < h && d->row_ok[b] == 1) ? b : -1;
    int p1 = 0, p2 = 0, p3 = 0, p4 = 0;
    const uint32_t *H1 = cvbs_hist_k(d, 1, &p1), *H2 = cvbs_hist_k(d, 2, &p2), *H3 = cvbs_hist_k(d, 3, &p3);
    const uint32_t *H4 = cvbs_hist_k(d, 4, &p4), *Hs = same_parity(d);
    const int adapt = d->il_score >= 2 && H4 && p1 != d->par && p2 == d->par && p3 == p1 && p4 == p2;
    const int cont = a > 0 && d->row_ok[a - 1] == 2;
    uint8_t tmp[RB];
    if (!cont) {                                     /* else: the gap continues from the previous strip */
        int s = 0, n = 0;
        const int rr[2] = { ua, lb };
        for (int i = 0; i < 2 && H1; i++) {
            if (rr[i] < 0) continue;
            const uint8_t *c = crow(d, rr[i]), *o2 = Hs ? frow(Hs, rr[i]) : 0;
            newest_row(d, H1, p1, rr[i], tmp);
            for (int x = 0; x < W; x += 2) {
                int e = __builtin_abs(c[x] - tmp[x]);
                if (o2) { int e2 = __builtin_abs(c[x] - o2[x]); e = e2 < e ? e2 : e; }
                s += e; n++;
            }
        }
        d->gap_cut = n && s > 22 * n;
    }
    const int cut = d->gap_cut;
    for (int y = a; y < b; y++) {
        uint8_t *row = crow(d, y);
        if (H1 && !cut && d->held[y] < 2) {
            newest_row(d, H1, p1, y, row);
            if (adapt) blend_still(d, H1, H2, H3, H4, y, row);
            d->held[y]++;
        } else if (ua >= 0 && lb >= 0) {
            const int wy = (y - ua) * 256 / (lb - ua);
            const uint8_t *A = crow(d, ua), *B = crow(d, lb);
            for (int x = 0; x < RB; x++) row[x] = (uint8_t)(A[x] + (((B[x] - A[x]) * wy) >> 8));
            d->held[y] = 0;
        } else if (y > 0 || lb >= 0) {               /* repeat the row above (decoded or just filled), else below */
            m_copy32((uint32_t *)row, (const uint32_t *)crow(d, y > 0 ? y - 1 : lb), RB / 4);
            d->held[y] = 0;
        } else {
            for (int x = 0; x < W; x++) row[x] = 16;
            for (int x = W; x < RB; x++) row[x] = 128;
        }
        d->row_ok[y] = 2;
    }
    d->st.rows_concealed += (uint32_t)(b - a);
    d->st.cuts += (uint32_t)(cut && !cont);
}

/* ---------------------------------------------------------------- native rows (deinterlacers on YUV) */
static int full_frame(const cvbs_t *d) { return d->cfg.deint != CVBS_DEINT_BOB; }

/* missing frame row between YUV rows A (above) and B: edge-directed on Y (+-2 px), chroma averaged */
static void ela_yuv(const uint8_t *A, const uint8_t *B, uint8_t *o)
{
    for (int x = 0; x < W; x++) {
        int bd = 0, be = 1 << 30;
        for (int k = -2; k <= 2; k++) {
            int xa = x + k, xb = x - k;
            if (xa < 0 || xb < 0 || xa >= W || xb >= W) continue;
            int e = __builtin_abs(A[xa] - B[xb]) + (k < 0 ? -k : k) * 2;
            if (e < be) { be = e; bd = k; }
        }
        o[x] = (uint8_t)((A[x + bd] + B[x - bd] + 1) >> 1);
    }
    for (int x = W; x < RB; x++) o[x] = (uint8_t)((A[x] + B[x] + 1) >> 1);
}

/* Same contract as cvbs_render_native_rows (cvbs_field.c), dst rows pitch bytes apart. ADAPTIVE: per pixel, the
 * other field's row where still (signed luma change of the rows above/below vs the same-parity field before,
 * summed over 5 px), ELA where moving; chroma follows the pair's stronger motion. */
void cvbs_render_native_rows_yuv(const cvbs_t *d, uint8_t *dst, int pitch, int r0, int r1)
{
    const int h = d->rows, il = d->il_score >= 2, p = il ? d->par : 0;
    int pp = 0, pp2 = 0;
    const int k0 = d->pushed;
    const uint32_t *prev = cvbs_hist_k(d, 1 + k0, &pp), *p2 = cvbs_hist_k(d, 2 + k0, &pp2);
    const int prev_ok = prev && il && pp != d->par, p2_ok = p2 && pp2 == d->par;
    for (int y = r0; y < r1; y++) {
        uint8_t *o = dst + (long)y * pitch;
        if (!full_frame(d)) { m_copy32((uint32_t *)o, (const uint32_t *)crow(d, clampi(y, 0, h - 1)), RB / 4); continue; }
        if ((y & 1) == p) { m_copy32((uint32_t *)o, (const uint32_t *)crow(d, clampi((y - p) >> 1, 0, h - 1)), RB / 4); continue; }
        const int ra = clampi((y - 1 - p) >> 1, 0, h - 1), rb = clampi(((y - 1 - p) >> 1) + 1, 0, h - 1);
        const uint8_t *A = crow(d, ra), *B = crow(d, rb);
        const uint8_t *pr = prev ? frow(prev, clampi((y - (1 - p)) >> 1, 0, h - 1)) : 0;
        if (d->cfg.deint == CVBS_DEINT_WEAVE && prev_ok) {
            m_copy32((uint32_t *)o, (const uint32_t *)pr, RB / 4);
            continue;
        }
        ela_yuv(A, B, o);
        if (d->cfg.deint != CVBS_DEINT_ADAPTIVE || !prev_ok || !p2_ok) continue;
        const uint8_t *A2 = frow(p2, ra), *B2 = frow(p2, rb);
        int16_t dA[W + 4], dB[W + 4];
        uint16_t wv[W];
        for (int x = 0; x < W; x++) { dA[x + 2] = (int16_t)(A[x] - A2[x]); dB[x + 2] = (int16_t)(B[x] - B2[x]); }
        dA[0] = dA[1] = dA[2]; dB[0] = dB[1] = dB[2];
        dA[W + 2] = dA[W + 3] = dA[W + 1]; dB[W + 2] = dB[W + 3] = dB[W + 1];
        for (int x = 0; x < W; x++) {
            int sa = dA[x] + dA[x + 1] + dA[x + 2] + dA[x + 3] + dA[x + 4];
            int sb = dB[x] + dB[x + 1] + dB[x + 2] + dB[x + 3] + dB[x + 4];
            int m = (__builtin_abs(sa) + __builtin_abs(sb)) / 5;
            wv[x] = (uint16_t)clampi((m - 6) * 32, 0, 256);           /* 0 still (woven) .. 256 moving (ELA) */
            o[x] = (uint8_t)(pr[x] + (((o[x] - pr[x]) * (int)wv[x]) >> 8));
        }
        for (int i = 0; i < C2; i++) {
            int w = wv[2 * i] > wv[2 * i + 1] ? wv[2 * i] : wv[2 * i + 1];
            for (int c = W + i; c < RB; c += C2) o[c] = (uint8_t)(pr[c] + (((o[c] - pr[c]) * w) >> 8));
        }
    }
}

/* ---------------------------------------------------------------- 640x360 ARGB (DVR, no-SHM fallback) */
static inline uint32_t yuv_argb(int y, int cb, int cr)          /* BT.709 video range -> full-range RGB */
{
    const int yy = (y - 16) * 298, u = cb - 128, v = cr - 128;  /* 1.164 << 8 */
    const int r = (yy + 459 * v + 128) >> 8, g = (yy - 55 * u - 136 * v + 128) >> 8, b = (yy + 541 * u + 128) >> 8;
    return 0xff000000u | (uint32_t)clampi(r, 0, 255) << 16 | (uint32_t)clampi(g, 0, 255) << 8 | (uint32_t)clampi(b, 0, 255);
}

void cvbs_blit_640x360_yuv(const cvbs_t *d, uint32_t *dst, int aspect_16_9)
{
    const int h = d->rows, p = d->il_score >= 2 ? d->par : 0;
    const int ow = aspect_16_9 ? W : 480, ox = (W - ow) / 2;
    for (int y = 0; y < 360; y++) {
        uint32_t *o = dst + y * W;
        double fy = ((y + 0.5) * (2.0 * h) / 360.0 - 0.5 - p) * 0.5;
        int y0 = (int)m_floor(fy), w8 = (int)((fy - y0) * 256.0);
        const uint8_t *A = crow(d, clampi(y0, 0, h - 1)), *B = crow(d, clampi(y0 + 1, 0, h - 1));
        for (int x = 0; x < W; x++) {
            if (x < ox || x >= ox + ow) { o[x] = 0xff000000u; continue; }
            double fx = (x - ox + 0.5) * (double)W / ow - 0.5;
            int x0 = clampi((int)fx, 0, W - 2), wx = (int)((fx - x0) * 256.0), c = W + (x0 >> 1);
            int ya = A[x0] + (((A[x0 + 1] - A[x0]) * wx) >> 8), yb = B[x0] + (((B[x0 + 1] - B[x0]) * wx) >> 8);
            int yv = ya + (((yb - ya) * w8) >> 8);
            o[x] = yuv_argb(yv, (A[c] + B[c] + 1) >> 1, (A[c + C2] + B[c + C2] + 1) >> 1);
        }
    }
}
