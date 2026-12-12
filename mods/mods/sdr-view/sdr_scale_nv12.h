/* sdr_scale_nv12.h - HYBRID scaler: decoded YUV rows (SHM3_FMT_YUV: Y[640], Cb[320], Cr[320] per row, one field or
 * a full frame) -> a 1920x1080 NV12 picture (Y plane + interleaved CbCr at half height), for the VIDEO0 plane.
 * Header-only C99, NEON on AArch64 (bit-identical scalar fallback). Shared by mod_sdr_view and the host tests.
 *
 * Filter: 4-tap Catmull-Rom on both axes, weights in 1/128. The outer taps are negative: the positive and the
 * negative products are summed apart and combined with a saturating subtraction (clamps undershoot at 0), then a
 * saturating rounding narrow (clamps overshoot at 255). Horizontal pass: 16 output pixels per iteration from one
 * 16-byte source window through vqtbl1q_u8 (scale >= 2: 16 outputs need <= 12 source bytes).
 * OSD guard: on a source row, bright pixels with a dark outline within 3 px (Betaflight / iNav font) are scaled
 * nearest-neighbour horizontally: no ringing halo, no softening of the 1-2 px strokes.
 * Geometry (sn_setup): 4:3 1440x1080 centred, 16:9 1920x1080, ZOOM 4:3 picture at 1920 wide with the frame's
 * middle 3/4 shown (no stretch), NATIVE 2X (480-line frames) exact 2x2 pixels 1280x960 centred. Bars: Y 16, CbCr 128.
 * FIELD sources: stored row k sits on frame row 2k + parity (no bounce between fields).
 * Streaming: sn_out_rows_ready() says which output rows the first n decoded rows already determine, so rows are
 * scaled as the decoder finishes them (sn_render_rows on any row range, any order, same result). */
#ifndef SDR_SCALE_NV12_H
#define SDR_SCALE_NV12_H

#include <stdint.h>
#include <string.h>
#if defined(__aarch64__) && !defined(SN_NO_NEON)
#include <arm_neon.h>
#define SN_NEON 1
#endif

#define SN_OUT_W   1920
#define SN_OUT_H   1080
#define SN_SRC_W   640
#define SN_CH      (SN_OUT_W / 16)

enum { SN_AR_43 = 0, SN_AR_169 = 1, SN_AR_ZOOM = 2, SN_AR_NATIVE2X = 3 };

typedef struct {                       /* one axis, one plane: per output sample the 4 taps */
    int      n;                        /* outputs */
    int16_t  i0[SN_OUT_W];             /* first tap index (clamped taps: idx[k] below) */
    uint16_t idx[SN_OUT_W][4];         /* the 4 source indices, clamped to the source */
    uint8_t  w[SN_OUT_W][4];           /* |weight| / 128: taps 0, 3 negative, 1, 2 positive */
    uint16_t near[SN_OUT_W];           /* nearest source index (OSD guard, NATIVE 2X) */
    int      tbl_ok;                   /* NEON chunk tables valid */
    uint16_t base[SN_CH];
    uint8_t  ct[SN_CH][8][16] __attribute__((aligned(16)));   /* per chunk: 4 index vectors, 4 weight vectors */
} sn_axis_t;

typedef struct {
    int aspect, src_w, src_h, field, parity, frame_h;
    int x0, w, y0, h;                  /* picture rect in the 1920x1080 output (x0, y0, w, h even) */
    int crop_y0, crop_h;               /* frame rows shown (ZOOM crops) */
    int nearest;
    sn_axis_t hy, hc;                  /* horizontal: luma (w), chroma (w / 2) */
    int16_t  vy0[SN_OUT_H];            /* vertical, per output row: first source row ... */
    uint8_t  vw[SN_OUT_H][4];          /* ... and |weights| (taps 0, 3 negative) */
    int16_t  vc0[SN_OUT_H / 2];        /* chroma rows (NV12 UV row j = output rows 2j, 2j+1) */
    uint8_t  vcw[SN_OUT_H / 2][4];
} sn_scale_t;

#define SN_CACHE 8                     /* hscaled rows, direct mapped by source row (taps span 4 rows) */
typedef struct {
    const uint8_t *src[SN_CACHE];
    int      row[SN_CACHE];
    uint8_t  y[SN_CACHE][SN_OUT_W] __attribute__((aligned(16)));
    uint8_t  uv[SN_CACHE][SN_OUT_W] __attribute__((aligned(16)));   /* CbCr interleaved, w bytes */
} sn_cache_t;

static inline void sn_cache_reset(sn_cache_t *c)
{
    for (int i = 0; i < SN_CACHE; i++) { c->src[i] = 0; c->row[i] = -1; }
}

/* Catmull-Rom taps at fractional position t in [0, 1): |w| in 1/128, sum w1 + w2 - w0 - w3 = 128 exactly */
static inline void sn_cr_weights(double t, uint8_t w[4])
{
    double t2 = t * t, t3 = t2 * t;
    double a = -0.5 * t3 + t2 - 0.5 * t, b = 1.5 * t3 - 2.5 * t2 + 1.0, c = -1.5 * t3 + 2.0 * t2 + 0.5 * t, d = 0.5 * t3 - 0.5 * t2;
    int n0 = (int)(-a * 128.0 + 0.5), n3 = (int)(-d * 128.0 + 0.5), p1 = (int)(b * 128.0 + 0.5), p2 = (int)(c * 128.0 + 0.5);
    int err = 128 - (p1 + p2 - n0 - n3);
    if (p1 >= p2) p1 += err; else p2 += err;
    w[0] = (uint8_t)n0; w[1] = (uint8_t)p1; w[2] = (uint8_t)p2; w[3] = (uint8_t)n3;
}

static inline int sn_clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* src position -> 4 taps (or nearest: all weight on tap 1) */
static inline void sn_taps(double pos, int n, int nearest, int16_t *i0, uint16_t idx[4], uint8_t w[4], uint16_t *near)
{
    double f = pos < 0 ? (double)(int)pos - (pos != (int)pos) : (double)(int)pos;   /* floor */
    int b = (int)f;
    double t = pos - f;
    *near = (uint16_t)sn_clampi((int)(pos + 0.5 < 0 ? 0 : pos + 0.5), 0, n - 1);
    if (nearest) { b = *near; t = 0.0; }
    *i0 = (int16_t)(b - 1);
    for (int k = 0; k < 4; k++) idx[k] = (uint16_t)sn_clampi(b - 1 + k, 0, n - 1);
    if (nearest) { w[0] = 0; w[1] = 128; w[2] = 0; w[3] = 0; }
    else sn_cr_weights(t, w);
}

static inline void sn_axis_setup(sn_axis_t *a, int src_n, int out_n, int nearest)
{
    a->n = out_n;
    for (int x = 0; x < out_n; x++) {
        double pos = (x + 0.5) * (double)src_n / out_n - 0.5;
        sn_taps(pos, src_n, nearest, &a->i0[x], a->idx[x], a->w[x], &a->near[x]);
    }
    a->tbl_ok = out_n % 16 == 0 && src_n >= 16;
    for (int c = 0; a->tbl_ok && c < out_n / 16; c++) {
        int base = sn_clampi(a->idx[16 * c][0], 0, src_n - 16);
        a->base[c] = (uint16_t)base;
        for (int j = 0; j < 16; j++)
            for (int k = 0; k < 4; k++) {
                int r = a->idx[16 * c + j][k] - base;
                if (r < 0 || r > 15) { a->tbl_ok = 0; break; }
                a->ct[c][k][j] = (uint8_t)r;
                a->ct[c][4 + k][j] = a->w[16 * c + j][k];
            }
    }
}

/* Configure for a source of src_h stored rows (FIELD: one field, frame = 2 * src_h rows, parity = its frame
 * offset). Call again when the geometry or the aspect changes (cheap: ~0.1 ms). */
static inline void sn_setup(sn_scale_t *s, int src_h, int field, int parity, int aspect)
{
    s->aspect = aspect;
    s->src_w = SN_SRC_W;
    s->src_h = src_h < 2 ? 2 : src_h;
    s->field = field ? 1 : 0;
    s->parity = (field && parity) ? 1 : 0;
    s->frame_h = s->field ? 2 * s->src_h : s->src_h;
    s->nearest = aspect == SN_AR_NATIVE2X && s->frame_h >= 440 && s->frame_h <= 540;
    s->crop_y0 = 0;
    s->crop_h = s->frame_h;
    s->y0 = 0;
    s->h = SN_OUT_H;
    if (aspect == SN_AR_169) { s->x0 = 0; s->w = SN_OUT_W; }
    else if (aspect == SN_AR_ZOOM) {                 /* 4:3 at 1920 wide = 1440 rows: show the middle 1080 */
        s->x0 = 0; s->w = SN_OUT_W;
        s->crop_h = s->frame_h * 3 / 4;
        s->crop_y0 = (s->frame_h - s->crop_h) / 2;
    } else if (s->nearest) {                         /* 2 x 640 = 1280, 2 x frame rows */
        s->x0 = (SN_OUT_W - 1280) / 2; s->w = 1280;
        s->h = 2 * s->frame_h; s->y0 = ((SN_OUT_H - s->h) / 2) & ~1;
    } else { s->x0 = (SN_OUT_W - 1440) / 2; s->w = 1440; }
    sn_axis_setup(&s->hy, SN_SRC_W, s->w, s->nearest);
    sn_axis_setup(&s->hc, SN_SRC_W / 2, s->w / 2, s->nearest);
    /* vertical: output row oy (in the picture) at frame row fy; stored row (fy - parity) / 2 for a field */
    for (int r = 0; r < s->h; r++) {
        double fy = s->crop_y0 + (r + 0.5) * s->crop_h / s->h - 0.5;
        double sy = s->field ? (fy - s->parity) * 0.5 : fy;
        uint16_t idx[4], nr;
        sn_taps(sy, s->src_h, s->nearest, &s->vy0[r], idx, s->vw[r], &nr);
    }
    for (int j = 0; j < s->h / 2; j++) {             /* centre of output rows 2j, 2j + 1 */
        double fy = s->crop_y0 + (2 * j + 1.0) * s->crop_h / s->h - 0.5;
        double sy = s->field ? (fy - s->parity) * 0.5 : fy;
        uint16_t idx[4], nr;
        sn_taps(sy, s->src_h, s->nearest, &s->vc0[j], idx, s->vcw[j], &nr);
    }
}

/* ---------------------------------------------------------------- horizontal */
static inline uint8_t sn_px(int p1, int p2, int n0, int n3)   /* sat(sat0(pos - neg) / 128, rounded) */
{
    int v = p1 + p2 - n0 - n3;   /* products */
    v = v < 0 ? 0 : v;
    v = (v + 64) >> 7;
    return (uint8_t)(v > 255 ? 255 : v);
}

static inline void sn_hpass_ref(const sn_axis_t *a, const uint8_t *src, uint8_t *out)
{
    for (int x = 0; x < a->n; x++) {
        const uint16_t *i = a->idx[x];
        const uint8_t *w = a->w[x];
        out[x] = sn_px(src[i[1]] * w[1], src[i[2]] * w[2], src[i[0]] * w[0], src[i[3]] * w[3]);
    }
}

static inline void sn_hpass(const sn_axis_t *a, const uint8_t *src, uint8_t *out)
{
#ifdef SN_NEON
    if (a->tbl_ok) {
        for (int c = 0; c < a->n / 16; c++) {
            const uint8x16_t win = vld1q_u8(src + a->base[c]);
            const uint8_t *t = &a->ct[c][0][0];
            uint8x16_t s0 = vqtbl1q_u8(win, vld1q_u8(t)), s1 = vqtbl1q_u8(win, vld1q_u8(t + 16));
            uint8x16_t s2 = vqtbl1q_u8(win, vld1q_u8(t + 32)), s3 = vqtbl1q_u8(win, vld1q_u8(t + 48));
            uint8x16_t w0 = vld1q_u8(t + 64), w1 = vld1q_u8(t + 80), w2 = vld1q_u8(t + 96), w3 = vld1q_u8(t + 112);
            uint16x8_t pl = vmlal_u8(vmull_u8(vget_low_u8(s1), vget_low_u8(w1)), vget_low_u8(s2), vget_low_u8(w2));
            uint16x8_t ph = vmlal_high_u8(vmull_high_u8(s1, w1), s2, w2);
            uint16x8_t nl = vmlal_u8(vmull_u8(vget_low_u8(s0), vget_low_u8(w0)), vget_low_u8(s3), vget_low_u8(w3));
            uint16x8_t nh = vmlal_high_u8(vmull_high_u8(s0, w0), s3, w3);
            vst1q_u8(out + 16 * c, vcombine_u8(vqrshrn_n_u16(vqsubq_u16(pl, nl), 7), vqrshrn_n_u16(vqsubq_u16(ph, nh), 7)));
        }
        return;
    }
#endif
    sn_hpass_ref(a, src, out);
}

/* OSD guard: font pixels (>= 190 with a <= 60 outline within 3 px on the row) -> nearest neighbour */
static inline void sn_osd_guard(const sn_axis_t *a, const uint8_t *src, int src_n, uint8_t *out)
{
    uint8_t osd[SN_SRC_W];
    int any = 0;
    for (int x = 0; x < src_n; x++) {
        osd[x] = 0;
        if (src[x] < 190) continue;
        for (int k = -3; k <= 3 && !osd[x]; k++) {
            int xx = x + k;
            if (xx >= 0 && xx < src_n && src[xx] <= 60) osd[x] = 1;
        }
        any |= osd[x];
    }
    if (!any) return;
    for (int x = 0; x < src_n; x++)              /* the outline next to a font pixel too */
        if (osd[x] == 1) {
            for (int k = -2; k <= 2; k++) { int xx = x + k; if (xx >= 0 && xx < src_n && !osd[xx]) osd[xx] = 2; }
        }
    for (int x = 0; x < a->n; x++)
        if (osd[a->idx[x][1]] | osd[a->idx[x][2]]) out[x] = src[a->near[x]];
}

/* horizontal pass of one YUV source row into the cache slot (Y, then Cb / Cr interleaved) */
static inline void sn_hrow(const sn_scale_t *s, const uint8_t *row, uint8_t *oy, uint8_t *ouv)
{
    sn_hpass(&s->hy, row, oy);
    if (!s->nearest) sn_osd_guard(&s->hy, row, SN_SRC_W, oy);
    uint8_t cb[SN_OUT_W / 2] __attribute__((aligned(16))), cr[SN_OUT_W / 2] __attribute__((aligned(16)));
    sn_hpass(&s->hc, row + SN_SRC_W, cb);
    sn_hpass(&s->hc, row + SN_SRC_W + SN_SRC_W / 2, cr);
    const int n = s->w / 2;
    int i = 0;
#ifdef SN_NEON
    for (; i + 16 <= n; i += 16) { uint8x16x2_t z = {{ vld1q_u8(cb + i), vld1q_u8(cr + i) }}; vst2q_u8(ouv + 2 * i, z); }
#endif
    for (; i < n; i++) { ouv[2 * i] = cb[i]; ouv[2 * i + 1] = cr[i]; }
}

/* cached hscaled source row r (clamped) of src (row pitch bytes) */
static inline int sn_slot(const sn_scale_t *s, sn_cache_t *c, const uint8_t *src, int pitch, int r)
{
    r = sn_clampi(r, 0, s->src_h - 1);
    const int k = r & (SN_CACHE - 1);
    if (c->row[k] != r || c->src[k] != src) {
        sn_hrow(s, src + (size_t)r * (size_t)pitch, c->y[k], c->uv[k]);
        c->row[k] = r;
        c->src[k] = src;
    }
    return k;
}

/* ---------------------------------------------------------------- vertical */
static inline void sn_vpass(const uint8_t *r0, const uint8_t *r1, const uint8_t *r2, const uint8_t *r3,
                            const uint8_t w[4], uint8_t *out, int n)
{
    int x = 0;
#ifdef SN_NEON
    const uint8x8_t w0 = vdup_n_u8(w[0]), w1 = vdup_n_u8(w[1]), w2 = vdup_n_u8(w[2]), w3 = vdup_n_u8(w[3]);
    const uint8x16_t q0 = vdupq_n_u8(w[0]), q1 = vdupq_n_u8(w[1]), q2 = vdupq_n_u8(w[2]), q3 = vdupq_n_u8(w[3]);
    for (; x + 16 <= n; x += 16) {
        uint8x16_t a = vld1q_u8(r0 + x), b = vld1q_u8(r1 + x), c = vld1q_u8(r2 + x), d = vld1q_u8(r3 + x);
        uint16x8_t pl = vmlal_u8(vmull_u8(vget_low_u8(b), w1), vget_low_u8(c), w2);
        uint16x8_t ph = vmlal_high_u8(vmull_high_u8(b, q1), c, q2);
        uint16x8_t nl = vmlal_u8(vmull_u8(vget_low_u8(a), w0), vget_low_u8(d), w3);
        uint16x8_t nh = vmlal_high_u8(vmull_high_u8(a, q0), d, q3);
        vst1q_u8(out + x, vcombine_u8(vqrshrn_n_u16(vqsubq_u16(pl, nl), 7), vqrshrn_n_u16(vqsubq_u16(ph, nh), 7)));
    }
#endif
    for (; x < n; x++) out[x] = sn_px(r1[x] * w[1], r2[x] * w[2], r0[x] * w[0], r3[x] * w[3]);
}

/* ---------------------------------------------------------------- frame */

/* stored source rows output row oy (0..1079) depends on: rows [0, n) */
static inline int sn_rows_needed(const sn_scale_t *s, int oy)
{
    int r = oy - s->y0;
    if (r < 0) return 0;
    if (r >= s->h) r = s->h - 1;
    int need = sn_clampi(s->vy0[r] + 3, 0, s->src_h - 1) + 1;
    int j = r >> 1, cn = sn_clampi(s->vc0[j] + 3, 0, s->src_h - 1) + 1;   /* its NV12 UV row */
    return need > cn ? need : cn;
}

/* output rows [0, n) final once stored rows [0, rows_ready) are (n even: whole NV12 UV rows) */
static inline int sn_out_rows_ready(const sn_scale_t *s, int rows_ready)
{
    if (rows_ready >= s->src_h) return SN_OUT_H;
    int lo = 0, hi = SN_OUT_H;
    while (lo < hi) {
        int mid = (lo + hi) >> 1;
        if (sn_rows_needed(s, mid) <= rows_ready) lo = mid + 1;
        else hi = mid;
    }
    return lo & ~1;
}

/* Output rows [y0, y1) (even bounds) of the NV12 picture from src (stored YUV rows, pitch bytes apart):
 * Y rows into dy (ystride), their UV rows into duv (uvstride). Bars outside the picture rect. */
static inline void sn_render_rows(const sn_scale_t *s, sn_cache_t *c, const uint8_t *src, int pitch,
                                  uint8_t *dy, int ystride, uint8_t *duv, int uvstride, int y0, int y1)
{
    y0 = sn_clampi(y0 & ~1, 0, SN_OUT_H);
    y1 = sn_clampi((y1 + 1) & ~1, 0, SN_OUT_H);
    const int xr = s->x0 + s->w;
    for (int oy = y0; oy < y1; oy++) {
        uint8_t *py = dy + (size_t)oy * (size_t)ystride, *puv = (oy & 1) ? 0 : duv + (size_t)(oy >> 1) * (size_t)uvstride;
        const int r = oy - s->y0;
        if (r < 0 || r >= s->h) {
            memset(py, 16, SN_OUT_W);
            if (puv) memset(puv, 128, SN_OUT_W);
            continue;
        }
        memset(py, 16, (size_t)s->x0);
        memset(py + xr, 16, (size_t)(SN_OUT_W - xr));
        int k[4];
        for (int t = 0; t < 4; t++) k[t] = sn_slot(s, c, src, pitch, s->vy0[r] + t);
        sn_vpass(c->y[k[0]], c->y[k[1]], c->y[k[2]], c->y[k[3]], s->vw[r], py + s->x0, s->w);
        if (!puv) continue;
        memset(puv, 128, (size_t)s->x0);
        memset(puv + xr, 128, (size_t)(SN_OUT_W - xr));
        const int j = r >> 1;
        for (int t = 0; t < 4; t++) k[t] = sn_slot(s, c, src, pitch, s->vc0[j] + t);
        sn_vpass(c->uv[k[0]], c->uv[k[1]], c->uv[k[2]], c->uv[k[3]], s->vcw[j], puv + s->x0, s->w);
    }
}

#endif
