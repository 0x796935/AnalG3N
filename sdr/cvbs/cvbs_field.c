/* cvbs_field.c - concealment, field history, native (deinterlaced) rows, 640x360 DVR canvas. */
#include "cvbs_int.h"
#include "cvbs_math.h"

#define W CVBS_W

static inline int luma8(uint32_t p) { return (int)((((p >> 16) & 255) + 2 * ((p >> 8) & 255) + (p & 255)) >> 2); }

static inline uint32_t avg2(uint32_t a, uint32_t b)
{
    return 0xff000000u | ((((a & 0xfefefeu) >> 1) + ((b & 0xfefefeu) >> 1)) & 0xffffffu);
}

static inline uint32_t mix(uint32_t a, uint32_t b, int w8)     /* a + (b - a) * w8 / 256 */
{
    uint32_t r = 0xff000000u;
    for (int sh = 0; sh < 24; sh += 8) {
        int x = (int)((a >> sh) & 255), y = (int)((b >> sh) & 255);
        r |= (uint32_t)((x + (((y - x) * w8) >> 8)) & 255) << sh;
    }
    return r;
}

/* k-th newest presented field (1 = newest), its parity; 0 if not there */
static const uint32_t *hist_k(const cvbs_t *d, int k, int *par)
{
    if (k > d->hist_n) return 0;
    int i = (d->hh + NHIST - (k - 1)) % NHIST;               /* hh, hh - 1, ... */
    if (par) *par = d->hist_par[i];
    return d->hist[i];
}

const uint32_t *cvbs_hist_k(const cvbs_t *d, int k, int *par) { return hist_k(d, k, par); }

static const uint8_t *hist_l(const cvbs_t *d, int k)          /* luma of hist_k */
{
    return k > d->hist_n ? 0 : d->hl[(d->hh + NHIST - (k - 1)) % NHIST];
}

/* pixel at field row y of the current field's raster, from field f (parity fp): half-line interpolated when the
 * parities differ on an interlaced source */
static uint32_t src_px(const cvbs_t *d, const uint32_t *f, int fp, int y, int x)
{
    const int h = d->rows;
    x = clampi(x, 0, W - 1);
    if (d->il_score < 2 || fp == d->par) return f[clampi(y, 0, h - 1) * W + x];
    int ya = d->par ? y : y - 1;                    /* frame row 2y+par lies between src rows ya and ya+1 */
    return avg2(f[clampi(ya, 0, h - 1) * W + x], f[clampi(ya + 1, 0, h - 1) * W + x]);
}

/* Fill rows [a, b) (not decoded) of the current field: hold the picture, as the last fields show it.
 *  - Per pixel, where the last fields show no change: the same-parity field before (exact rows, full vertical
 *    detail such as one-field-thin OSD strokes).
 *  - Elsewhere: the newest field, half-line interpolated (moving content one field stale, never torn).
 * No motion compensation: block vectors matched on the rows next to a gap carried the static OSD along with
 * a pan and tore it (real Mobula8 pans, 2026-12-11), and cost more than they gained.
 * Scene cut (the held picture matches neither decoded row next to the gap): vertical interpolation between
 * them, never the old scene. */
static void fill_gap(cvbs_t *d, int a, int b)
{
    const int h = d->rows;
    const int ua = (a > 0 && d->row_ok[a - 1] == 1) ? a - 1 : -1;
    const int lb = (b < h && d->row_ok[b] == 1) ? b : -1;
    int p1 = 0, p2 = 0, p3 = 0, p4 = 0;
    const uint32_t *H1 = hist_k(d, 1, &p1), *H2 = hist_k(d, 2, &p2), *H4 = hist_k(d, 4, &p4);
    hist_k(d, 3, &p3);
    const int adapt = d->il_score >= 2 && H4 && p1 != d->par && p2 == d->par && p3 == p1 && p4 == p2;
    const int cont = a > 0 && d->row_ok[a - 1] == 2;
    if (!cont) {                                    /* else: the gap continues from the previous strip */
        /* cut test: mean luma error of the held picture on the decoded rows next to the gap */
        int s = 0, n = 0;
        const int rr[2] = { ua, lb };
        for (int i = 0; i < 2 && H1; i++) {
            if (rr[i] < 0) continue;
            const uint32_t *c = d->fb + rr[i] * W;
            for (int x = 0; x < W; x += 2) {
                int e = __builtin_abs(luma8(c[x]) - luma8(src_px(d, H1, p1, rr[i], x)));
                if (adapt) { int e2 = __builtin_abs(luma8(c[x]) - luma8(H2[rr[i] * W + x])); e = e2 < e ? e2 : e; }
                s += e; n++;
            }
        }
        d->gap_cut = n && s > 22 * n;
        DBG("gap %d..%d par %d adapt %d hist %d err %d cut %d\n", a, b, d->par, adapt, d->hist_n, n ? s / n : -1, d->gap_cut);
    }
    const int cut = d->gap_cut;
    for (int y = a; y < b; y++) {
        uint32_t *row = d->fb + y * W;
        const int wy = (ua >= 0 && lb >= 0) ? (y - ua) * 256 / (lb - ua) : 0;
        const uint32_t *UA = d->fb + (ua >= 0 ? ua : lb >= 0 ? lb : 0) * W, *LB = d->fb + (lb >= 0 ? lb : ua >= 0 ? ua : 0) * W;
        if (H1 && !cut) {
            if (d->il_score < 2 || p1 == d->par) {
                m_copy32(row, H1 + clampi(y, 0, h - 1) * W, W);
            } else {                                /* half-line interpolated (see src_px) */
                const int ya = d->par ? y : y - 1;
                const uint32_t *A = H1 + clampi(ya, 0, h - 1) * W, *B = H1 + clampi(ya + 1, 0, h - 1) * W;
                for (int x = 0; x < W; x++) row[x] = avg2(A[x], B[x]);
            }
            if (adapt) {
                /* still: no signed change between same-parity fields, summed over 5 px (FM noise cancels, motion
                 * does not), in the newest pair (H1/H3) and the pair before (H2/H4); 0 still .. 256 moving */
                const int ya = d->par ? y : y - 1;
                const uint8_t *L1 = hist_l(d, 1), *L2 = hist_l(d, 2), *L3 = hist_l(d, 3), *L4 = hist_l(d, 4);
                const int oa = clampi(ya, 0, h - 1) * W, ob = clampi(ya + 1, 0, h - 1) * W;
                const uint8_t *A1 = L1 + oa, *B1 = L1 + ob, *A3 = L3 + oa, *B3 = L3 + ob, *S2l = L2 + y * W, *S4l = L4 + y * W;
                const uint32_t *S2 = H2 + y * W;
                int16_t dA[W + 4], dB[W + 4], dS[W + 4], wv[W];
                for (int x = 0; x < W; x++) {
                    dA[x + 2] = (int16_t)(A1[x] - A3[x]);
                    dB[x + 2] = (int16_t)(B1[x] - B3[x]);
                    dS[x + 2] = (int16_t)(S2l[x] - S4l[x]);
                }
                dA[0] = dA[1] = dA[2]; dB[0] = dB[1] = dB[2]; dS[0] = dS[1] = dS[2];
                dA[W + 2] = dA[W + 3] = dA[W + 1]; dB[W + 2] = dB[W + 3] = dB[W + 1]; dS[W + 2] = dS[W + 3] = dS[W + 1];
                for (int x = 0; x < W; x++) {
                    int sa = dA[x] + dA[x + 1] + dA[x + 2] + dA[x + 3] + dA[x + 4];
                    int sbb = dB[x] + dB[x + 1] + dB[x + 2] + dB[x + 3] + dB[x + 4];
                    int ss = dS[x] + dS[x + 1] + dS[x + 2] + dS[x + 3] + dS[x + 4];
                    sa = sa < 0 ? -sa : sa; sbb = sbb < 0 ? -sbb : sbb; ss = ss < 0 ? -ss : ss;
                    int m = sa > sbb ? sa : sbb;
                    m = m > ss ? m : ss;
                    int w = (m * 205 >> 10) * 32 - 192;             /* (m / 5 - 6) * 32 */
                    wv[x] = (int16_t)(w < 0 ? 0 : w > 256 ? 256 : w);
                }
                for (int x = 0; x < W; x++) {               /* row = S2 + (row - S2) * w / 256, 2 channels per op */
                    const uint32_t a = row[x], b = S2[x], w = (uint32_t)wv[x], iw = 256u - w;
                    uint32_t rb2 = (((a & 0xff00ffu) * w + (b & 0xff00ffu) * iw) >> 8) & 0xff00ffu;
                    uint32_t g = (((a & 0xff00u) * w + (b & 0xff00u) * iw) >> 8) & 0xff00u;
                    row[x] = 0xff000000u | rb2 | g;
                }
            }
        } else if (ua >= 0 && lb >= 0) {
            for (int x = 0; x < W; x++) row[x] = mix(UA[x], LB[x], wy);
        } else if (y > 0 || lb >= 0) {              /* repeat the row above (decoded or just filled), else below */
            const uint32_t *s = d->fb + (y > 0 ? y - 1 : lb) * W;
            for (int x = 0; x < W; x++) row[x] = s[x];
        } else {
            for (int x = 0; x < W; x++) row[x] = 0xff000000u;
        }
        d->row_ok[y] = 2;
    }
    d->st.rows_concealed += (uint32_t)(b - a);
    d->st.cuts += (uint32_t)(cut && !cont);
}

void cvbs_conceal(cvbs_t *d, int r0, int r1)
{
    for (int y = r0; y < r1;) {
        if (d->row_ok[y]) { y++; continue; }
        int b = y;
        while (b < r1 && !d->row_ok[b]) b++;
        if (d->yuv) cvbs_conceal_yuv(d, y, b);
        else fill_gap(d, y, b);
        y = b;
    }
}

void cvbs_field_push(cvbs_t *d)
{
    d->hh = (d->hh + 1) % NHIST;
    d->spare = d->hist[d->hh];                  /* oldest, evicted: the next field's buffer (field_advance) */
    d->hist[d->hh] = d->fb;                     /* fb stays this field until then (the display reads it) */
    uint8_t *__restrict l = d->hl[d->hh];
    const uint32_t *__restrict f = d->fb;
    const int n = d->yuv ? 0 : W * d->rows;          /* HYBRID: the luma is in the rows already */
    for (int i = 0; i < n; i++) l[i] = (uint8_t)luma8(f[i]);
    d->hist_par[d->hh] = d->par;
    d->yh_ok[d->par & 1] = 1;
    if (d->hist_n < NHIST) d->hist_n++;
    d->out_par = d->par;
    d->pushed = 1;
}

/* ---------------------------------------------------------------- output */

const uint32_t *cvbs_field(const cvbs_t *d, int *rows, int *parity)
{
    if (rows) *rows = d->rows;
    if (parity) *parity = d->il_score >= 2 ? d->par : 0;
    return d->fb;
}

static int full_frame(const cvbs_t *d) { return d->cfg.deint != CVBS_DEINT_BOB; }

void cvbs_native_geometry(const cvbs_t *d, int *rows, int *frame_h, int *ff)
{
    *ff = full_frame(d);
    *rows = *ff ? 2 * d->rows : d->rows;
    *frame_h = 2 * d->rows;
}

int cvbs_native_rows_ready(const cvbs_t *d, int done)
{
    if (!full_frame(d)) return done;
    if (done >= d->rows) return 2 * d->rows;
    int p = d->il_score >= 2 ? d->par : 0;
    return done > 0 ? 2 * done - 1 + p : 0;
}

/* missing frame row between current field rows ra (above) and ra + 1 */
static void ela_row(const cvbs_t *d, int ra, uint32_t *dst)
{
    const uint32_t *A = d->fb + clampi(ra, 0, d->rows - 1) * W, *B = d->fb + clampi(ra + 1, 0, d->rows - 1) * W;
    for (int x = 0; x < W; x++) {
        int bd = 0, be = 1 << 30;
        for (int k = -2; k <= 2; k++) {
            int xa = x + k, xb = x - k;
            if (xa < 0 || xb < 0 || xa >= W || xb >= W) continue;
            int e = __builtin_abs(luma8(A[xa]) - luma8(B[xb])) + (k < 0 ? -k : k) * 2;
            if (e < be) { be = e; bd = k; }
        }
        dst[x] = avg2(A[x + bd], B[x - bd]);
    }
}

/* Frame rows [r0, r1) of the current field: BOB = the field itself (display scales with the parity flag);
 * WEAVE = other rows from the newest field; ELA = edge-directed interpolation; ADAPTIVE = woven where static
 * (field 2 back agrees), ELA where moving. Causal: only past fields, no added latency. */
void cvbs_render_native_rows(const cvbs_t *d, uint32_t *dst, int stride, int r0, int r1)
{
    if (d->yuv) { cvbs_render_native_rows_yuv(d, (uint8_t *)dst, 2 * stride, r0, r1); return; }
    const int h = d->rows, il = d->il_score >= 2, p = il ? d->par : 0;
    int pp = 0, pp2 = 0;
    const int k0 = d->pushed;                    /* after the close, hist[hh] is this field itself */
    const uint32_t *prev = hist_k(d, 1 + k0, &pp), *p2 = hist_k(d, 2 + k0, &pp2);
    const int prev_ok = prev && il && pp != d->par, p2_ok = p2 && pp2 == d->par;
    for (int y = r0; y < r1; y++) {
        uint32_t *o = dst + (long)y * stride;            /* dst = frame row 0 (rows are staged strip by strip) */
        if (!full_frame(d)) { m_copy32(o, d->fb + clampi(y, 0, h - 1) * W, W); continue; }
        if ((y & 1) == p) { m_copy32(o, d->fb + clampi((y - p) >> 1, 0, h - 1) * W, W); continue; }
        int ra = (y - 1 - p) >> 1;                       /* current field row above the missing frame row */
        const uint32_t *pr = prev ? prev + clampi((y - (1 - p)) >> 1, 0, h - 1) * W : 0;
        if (d->cfg.deint == CVBS_DEINT_WEAVE && prev_ok) {
            m_copy32(o, pr, W);
        } else if (d->cfg.deint == CVBS_DEINT_ADAPTIVE && prev_ok && p2_ok) {
            const uint32_t *A = d->fb + clampi(ra, 0, h - 1) * W, *B = d->fb + clampi(ra + 1, 0, h - 1) * W;
            const uint32_t *A2 = p2 + clampi(ra, 0, h - 1) * W, *B2 = p2 + clampi(ra + 1, 0, h - 1) * W;
            ela_row(d, ra, o);
            /* motion: signed change of the rows above and below against the same-parity field before, averaged
             * over 5 px (FM noise cancels, motion does not); still -> the other field's row (full detail) */
            int dA[W], dB[W];
            for (int x = 0; x < W; x++) { dA[x] = luma8(A[x]) - luma8(A2[x]); dB[x] = luma8(B[x]) - luma8(B2[x]); }
            for (int x = 0; x < W; x++) {
                int sa = 0, sb = 0;
                for (int k = -2; k <= 2; k++) { int xx = clampi(x + k, 0, W - 1); sa += dA[xx]; sb += dB[xx]; }
                int m = (__builtin_abs(sa) + __builtin_abs(sb)) / 5;
                o[x] = mix(pr[x], o[x], clampi((m - 6) * 32, 0, 256));
            }
        } else {
            ela_row(d, ra, o);
        }
    }
}

void cvbs_blit_640x360(const cvbs_t *d, uint32_t *dst, int aspect_16_9)
{
    if (d->yuv) { cvbs_blit_640x360_yuv(d, dst, aspect_16_9); return; }
    const int h = d->rows, p = d->il_score >= 2 ? d->par : 0;
    const int ow = aspect_16_9 ? W : 480, ox = (W - ow) / 2;
    for (int y = 0; y < 360; y++) {
        uint32_t *o = dst + y * W;
        double fy = ((y + 0.5) * (2.0 * h) / 360.0 - 0.5 - p) * 0.5;   /* field row at this frame position */
        int y0 = (int)m_floor(fy), w8 = (int)((fy - y0) * 256.0);
        const uint32_t *A = d->fb + clampi(y0, 0, h - 1) * W, *B = d->fb + clampi(y0 + 1, 0, h - 1) * W;
        for (int x = 0; x < W; x++) {
            if (x < ox || x >= ox + ow) { o[x] = 0xff000000u; continue; }
            double fx = (x - ox + 0.5) * (double)W / ow - 0.5;
            int x0 = clampi((int)fx, 0, W - 2), wx = (int)((fx - x0) * 256.0);
            o[x] = mix(mix(A[x0], A[x0 + 1], wx), mix(B[x0], B[x0 + 1], wx), w8);
        }
    }
}
