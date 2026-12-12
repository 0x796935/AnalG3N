/* One-pass filtered scaler: native analog frame (640x480 / 640x576, or one field)
 * -> 1920x1080 OLED rows. Header-only, C99, scalar SWAR + NEON vertical blend.
 * Shared by mod_sdr_view and the host tests (sdr/test_canvas_resolution.c).
 *
 * Mapping
 *   - SMOOTH (bilinear): align-corners, so the first/last output pixel and row
 *     land exactly on the first/last source pixel and row.
 *   - NEAREST (RAW CLR): pixel-centre mapping, floor((x + 0.5) * src / out).
 *   - FIELD sources (BOB/RAW): stored row k sits on frame line 2k + parity, so a
 *     frame row fy samples stored row (fy - parity) / 2. That puts every field at
 *     its true vertical position (no half-line bounce between fields).
 *
 * Work per frame: each source row is filtered horizontally once per thread into a
 * 2-row cache; each output row is one vertical blend of two cached rows (or a
 * straight copy when the weight is 0). */
#ifndef SDR_SCALE_H
#define SDR_SCALE_H

#include <stdint.h>
#include <string.h>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define SDR_SCALE_NEON 1
#endif
#if defined(__aarch64__) && !defined(SDR_SCALE_NO_TBL)
#define SDR_SCALE_TBL 1   /* AArch64 vqtbl1q_u8 horizontal pass */
#endif

#define SDR_SCALE_MAX_OUT_W 1920
#define SDR_SCALE_MAX_CHUNKS (SDR_SCALE_MAX_OUT_W / 4)

typedef struct {
    const uint32_t *src;
    int src_w, src_h, src_stride;
    int frame_h;              /* rows of the displayed frame (2*src_h for FIELD) */
    int field, parity, nearest;
    int yuv;                  /* source rows are YUV (SHM3_FMT_YUV: Y[w], Cb[w/2], Cr[w/2] at 2*src_stride bytes),
                                 converted to ARGB once per row on the way into the row cache */
    int out_x0, out_w, out_h; /* active video span inside a 1920-wide output row */
    int win_y0, win_h;        /* picture rows [win_y0, win_y0+win_h) of the out_h-row frame; the rest is black
                                 (NATIVE 2X: 1280x960 centred in 1920x1080 -> 60-row bars) */
    /* horizontal tables (built by sdr_scale_setup when geometry changes) */
    int tab_src_w, tab_out_w, tab_nearest;
    uint16_t xidx[SDR_SCALE_MAX_OUT_W];
    uint16_t xw[SDR_SCALE_MAX_OUT_W];  /* 0..256: weight of xidx+1 */
    /* Horizontal pass in 4-output-pixel chunks (AArch64): every chunk reads one 16-byte
     * window of 4 source pixels at cbase[k]; ctab[k] = {left byte idx, right byte idx,
     * left weight, right weight} per output byte. w == 0 / 256 become a == b with weights
     * 255/1, which is exact ((256 p + 128) >> 8 == p), so the result is bit-identical to
     * the scalar lerp (same +128 rounding). ~6x faster than scalar on a Cortex-A53. */
    int      tab_tbl_ok;
    uint16_t cbase[SDR_SCALE_MAX_CHUNKS];
    uint8_t  ctab[SDR_SCALE_MAX_CHUNKS][4][16] __attribute__((aligned(16)));
} sdr_scale_t;

typedef struct {
    int y[2];                 /* stored row index held in row[i], -1 = empty */
    const uint32_t *src[2];   /* source pointer it was built from (invalidate on change) */
    uint32_t row[2][SDR_SCALE_MAX_OUT_W] __attribute__((aligned(64)));
} sdr_scale_cache_t;

static inline void sdr_scale_cache_reset(sdr_scale_cache_t *c)
{
    c->y[0] = c->y[1] = -1;
    c->src[0] = c->src[1] = (const uint32_t *)0;
}

/* Configure for one frame. Rebuilds the horizontal tables only when needed. */
static inline void sdr_scale_setup(sdr_scale_t *s, const uint32_t *src, int src_w, int src_h,
                                   int src_stride, int field, int parity, int nearest,
                                   int out_x0, int out_w, int out_h)
{
    if (src_w < 2) src_w = 2;
    if (src_h < 1) src_h = 1;
    if (out_w > SDR_SCALE_MAX_OUT_W) out_w = SDR_SCALE_MAX_OUT_W;
    if (out_w < 2) out_w = 2;
    if (out_h < 2) out_h = 2;
    s->src = src;
    s->src_w = src_w;
    s->src_h = src_h;
    s->src_stride = src_stride;
    s->field = field ? 1 : 0;
    s->parity = (field && parity) ? 1 : 0;
    s->nearest = nearest ? 1 : 0;
    s->yuv = 0;
    s->frame_h = s->field ? src_h * 2 : src_h;
    s->out_x0 = out_x0;
    s->out_w = out_w;
    s->out_h = out_h;
    s->win_y0 = 0;
    s->win_h = out_h;
    if (s->tab_src_w == src_w && s->tab_out_w == out_w && s->tab_nearest == s->nearest) return;
    for (int x = 0; x < out_w; x++) {
        if (s->nearest) {
            int sx = (int)(((int64_t)(2 * x + 1) * src_w) / (2 * out_w));
            if (sx > src_w - 1) sx = src_w - 1;
            s->xidx[x] = (uint16_t)sx;
            s->xw[x] = 0;
        } else {
            int64_t fx = ((int64_t)x * (src_w - 1) * 65536) / (out_w - 1);
            int sx = (int)(fx >> 16);
            int w = (int)((fx >> 8) & 0xff);
            if (sx >= src_w - 1) { sx = src_w - 2; w = 256; }
            s->xidx[x] = (uint16_t)sx;
            s->xw[x] = (uint16_t)w;
        }
    }
    /* chunk tables for the vector horizontal pass */
    s->tab_tbl_ok = (out_w % 4 == 0 && src_w >= 4 && !s->nearest) ? 1 : 0; /* nearest: scalar gather is faster */
    for (int k = 0; s->tab_tbl_ok && k < out_w / 4; k++) {
        int base = s->xidx[4 * k];
        if (base > src_w - 4) base = src_w - 4;
        s->cbase[k] = (uint16_t)base;
        for (int j = 0; j < 4; j++) {
            int x = 4 * k + j;
            int li = s->xidx[x], ri, wa, wb;
            int w = s->xw[x];
            if (s->nearest || w == 0) { ri = li; wa = 255; wb = 1; }
            else if (w >= 256)        { li = li + 1; ri = li; wa = 255; wb = 1; }
            else                      { ri = li + 1; wa = 256 - w; wb = w; }
            if (li - base < 0 || li - base > 3 || ri - base < 0 || ri - base > 3) { s->tab_tbl_ok = 0; break; }
            for (int ch = 0; ch < 4; ch++) {
                s->ctab[k][0][j * 4 + ch] = (uint8_t)((li - base) * 4 + ch);
                s->ctab[k][1][j * 4 + ch] = (uint8_t)((ri - base) * 4 + ch);
                s->ctab[k][2][j * 4 + ch] = (uint8_t)wa;
                s->ctab[k][3][j * 4 + ch] = (uint8_t)wb;
            }
        }
    }
    s->tab_src_w = src_w;
    s->tab_out_w = out_w;
    s->tab_nearest = s->nearest;
}

/* Source rows are YUV (call after sdr_scale_setup). */
static inline void sdr_scale_set_yuv(sdr_scale_t *s, int yuv) { s->yuv = yuv ? 1 : 0; }

/* One YUV row (Y[w], Cb[w/2], Cr[w/2], BT.709 video range) -> ARGB8888, 6-bit fixed point:
 * R = 1.164 (Y-16) + 1.793 Cr', G = 1.164 (Y-16) - 0.213 Cb' - 0.533 Cr', B = 1.164 (Y-16) + 2.112 Cb'. */
static inline int sdr_scale_yuv_c8(int v) { v = (v + 32) >> 6; return v < 0 ? 0 : v > 255 ? 255 : v; }
static inline void sdr_scale_yuv_row(const uint8_t *row, int w, uint32_t *out)
{
    const uint8_t *cb = row + w, *cr = row + w + w / 2;
    int x = 0;
#ifdef SDR_SCALE_NEON
    const int16x8_t k16 = vdupq_n_s16(16), k128 = vdupq_n_s16(128);
    for (; x + 16 <= w; x += 16) {
        uint8x16_t y8 = vld1q_u8(row + x);
        int16x8_t u = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(cb + x / 2))), k128);
        int16x8_t v = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(cr + x / 2))), k128);
        int16x8x2_t rv = vzipq_s16(vmulq_n_s16(v, 115), vmulq_n_s16(v, 115));
        int16x8_t gc = vmlaq_n_s16(vmulq_n_s16(u, -14), v, -34);
        int16x8x2_t gv = vzipq_s16(gc, gc);
        int16x8x2_t bv = vzipq_s16(vmulq_n_s16(u, 135), vmulq_n_s16(u, 135));
        for (int h = 0; h < 2; h++) {
            uint8x8_t yh = h ? vget_high_u8(y8) : vget_low_u8(y8);
            int16x8_t yy = vmulq_n_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(yh)), k16), 75);
            uint8x8x4_t o;
            o.val[0] = vqrshrun_n_s16(vqaddq_s16(yy, bv.val[h]), 6);
            o.val[1] = vqrshrun_n_s16(vqaddq_s16(yy, gv.val[h]), 6);
            o.val[2] = vqrshrun_n_s16(vqaddq_s16(yy, rv.val[h]), 6);
            o.val[3] = vdup_n_u8(255);
            vst4_u8((uint8_t *)(out + x + 8 * h), o);
        }
    }
#endif
    for (; x < w; x++) {
        int yy = (row[x] - 16) * 75, u = cb[x / 2] - 128, v = cr[x / 2] - 128;
        out[x] = 0xff000000u | (uint32_t)sdr_scale_yuv_c8(yy + 115 * v) << 16 |
                 (uint32_t)sdr_scale_yuv_c8(yy - 14 * u - 34 * v) << 8 | (uint32_t)sdr_scale_yuv_c8(yy + 135 * u);
    }
}

/* Letterbox the picture: it covers frame rows [y0, y0+h) (call after sdr_scale_setup). */
static inline void sdr_scale_set_window(sdr_scale_t *s, int y0, int h)
{
    if (y0 < 0) y0 = 0;
    if (y0 > s->out_h - 2) y0 = s->out_h - 2;
    if (h < 2) h = 2;
    if (y0 + h > s->out_h) h = s->out_h - y0;
    s->win_y0 = y0;
    s->win_h = h;
}

/* Output row -> stored row s0 and weight w (0..255) of row s0+1. */
static inline void sdr_scale_vmap(const sdr_scale_t *s, int oy, int *s0, int *w)
{
    oy -= s->win_y0;
    if (oy < 0) oy = 0;
    else if (oy > s->win_h - 1) oy = s->win_h - 1;
    if (s->nearest) {
        int fy = (int)(((int64_t)(2 * oy + 1) * s->frame_h) / (2 * s->win_h));
        if (fy > s->frame_h - 1) fy = s->frame_h - 1;
        int sy = s->field ? ((fy - s->parity + 1) >> 1) : fy;
        if (sy < 0) sy = 0;
        if (sy > s->src_h - 1) sy = s->src_h - 1;
        *s0 = sy;
        *w = 0;
        return;
    }
    int64_t fy = ((int64_t)oy * (s->frame_h - 1) * 65536) / (s->win_h - 1);
    if (s->field) {
        fy -= (int64_t)s->parity * 65536;
        fy /= 2;
        if (fy < 0) fy = 0;
    }
    int sy = (int)(fy >> 16);
    int wt = (int)((fy >> 8) & 0xff);
    if (sy >= s->src_h - 1) { sy = s->src_h - 1; wt = 0; }
    *s0 = sy;
    *w = wt;
}

/* Stored rows [0..n) an output row needs (for staged rendering). */
static inline int sdr_scale_rows_needed(const sdr_scale_t *s, int oy)
{
    int s0, w;
    if (oy < s->win_y0) return 0;                       /* top bar needs no source rows */
    if (oy >= s->win_y0 + s->win_h) oy = s->win_y0 + s->win_h - 1; /* bottom bar: after the last picture row */
    sdr_scale_vmap(s, oy, &s0, &w);
    return s0 + (w ? 2 : 1);
}

/* Output rows [0..n) renderable once stored rows [0..rows_ready) are final. */
static inline int sdr_scale_out_rows_ready(const sdr_scale_t *s, int rows_ready)
{
    if (rows_ready >= s->src_h) return s->out_h;
    if (rows_ready <= 0) return 0;
    int lo = 0, hi = s->out_h; /* first oy that is NOT renderable, in [lo..hi] */
    while (lo < hi) {
        int mid = (lo + hi) >> 1;
        if (sdr_scale_rows_needed(s, mid) <= rows_ready) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static inline uint32_t sdr_scale_lerp_px(uint32_t a, uint32_t b, uint32_t w)
{
    uint32_t wa = 256u - w;
    uint32_t rb = (((a & 0x00ff00ffu) * wa + (b & 0x00ff00ffu) * w + 0x00800080u) >> 8) & 0x00ff00ffu;
    uint32_t ag = ((((a >> 8) & 0x00ff00ffu) * wa + ((b >> 8) & 0x00ff00ffu) * w + 0x00800080u)) & 0xff00ff00u;
    return rb | ag;
}

/* Horizontal pass of one stored row into out[0..out_w). */
static inline void sdr_scale_hrow(const sdr_scale_t *s, const uint32_t *srow, uint32_t *out)
{
    const int n = s->out_w;
#ifdef SDR_SCALE_NEON
    if (s->nearest && n == 2 * s->src_w) {   /* exact 2x pixel doubling (NATIVE 2X): vst2q duplicates */
        int x = 0;
        for (; x + 4 <= s->src_w; x += 4) {
            uint32x4_t v = vld1q_u32(srow + x);
            uint32x4x2_t z = {{ v, v }};
            vst2q_u32(out + 2 * x, z);
        }
        for (; x < s->src_w; x++) out[2 * x] = out[2 * x + 1] = srow[x];
        return;
    }
#endif
#ifdef SDR_SCALE_TBL
    if (s->tab_tbl_ok) {
        const uint8_t *src8 = (const uint8_t *)srow;
        uint8_t *dst8 = (uint8_t *)out;
        for (int k = 0; k < n / 4; k++) {
            const uint8_t *t = &s->ctab[k][0][0];
            uint8x16_t v  = vld1q_u8(src8 + 4 * (size_t)s->cbase[k]);
            uint8x16_t a  = vqtbl1q_u8(v, vld1q_u8(t));
            uint8x16_t b  = vqtbl1q_u8(v, vld1q_u8(t + 16));
            uint8x16_t wa = vld1q_u8(t + 32);
            uint8x16_t wb = vld1q_u8(t + 48);
            uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(a), vget_low_u8(wa)), vget_low_u8(b), vget_low_u8(wb));
            uint16x8_t hi = vmlal_high_u8(vmull_high_u8(a, wa), b, wb);
            vst1q_u8(dst8 + 16 * (size_t)k, vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8)));
        }
        return;
    }
#endif
    if (s->nearest) {
        for (int x = 0; x < n; x++) out[x] = srow[s->xidx[x]];
        return;
    }
    for (int x = 0; x < n; x++) {
        uint32_t w = s->xw[x];
        const uint32_t *p = srow + s->xidx[x];
        out[x] = (w == 0u) ? p[0] : ((w == 256u) ? p[1] : sdr_scale_lerp_px(p[0], p[1], w));
    }
}

/* Fetch stored row sy through the 2-row cache. `keep` is a row the caller is still
 * holding a pointer to (or -1): it is never evicted, whatever order bands come in. */
static inline const uint32_t *sdr_scale_cached_hrow(const sdr_scale_t *s, sdr_scale_cache_t *c,
                                                    int sy, int keep)
{
    for (int i = 0; i < 2; i++) {
        if (c->y[i] == sy && c->src[i] == s->src) return c->row[i];
    }
    int v;
    if (c->y[0] < 0) v = 0;
    else if (c->y[1] < 0) v = 1;
    else if (keep >= 0 && c->y[0] == keep && c->src[0] == s->src) v = 1;
    else if (keep >= 0 && c->y[1] == keep && c->src[1] == s->src) v = 0;
    else v = (c->y[0] < c->y[1]) ? 0 : 1; /* evict the lower row: output rows walk downward */
    if (s->yuv) {
        uint32_t argb[SDR_SCALE_MAX_OUT_W] __attribute__((aligned(16)));
        sdr_scale_yuv_row((const uint8_t *)s->src + (size_t)sy * (size_t)s->src_stride * 2u, s->src_w, argb);
        sdr_scale_hrow(s, argb, c->row[v]);
    } else {
        sdr_scale_hrow(s, s->src + (size_t)sy * (size_t)s->src_stride, c->row[v]);
    }
    c->y[v] = sy;
    c->src[v] = s->src;
    return c->row[v];
}

static inline void sdr_scale_vblend(const uint32_t *a, const uint32_t *b, uint32_t w,
                                    uint32_t *out, int n)
{
    int x = 0;
#ifdef SDR_SCALE_NEON
    uint8x8_t vwa = vdup_n_u8((uint8_t)(256u - w));
    uint8x8_t vwb = vdup_n_u8((uint8_t)w);
    for (; x + 4 <= n; x += 4) {
        uint8x16_t va = vreinterpretq_u8_u32(vld1q_u32(a + x));
        uint8x16_t vb = vreinterpretq_u8_u32(vld1q_u32(b + x));
        uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(va), vwa), vget_low_u8(vb), vwb);
        uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(va), vwa), vget_high_u8(vb), vwb);
        uint8x16_t r = vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8));
        vst1q_u32(out + x, vreinterpretq_u32_u8(r));
    }
#endif
    for (; x < n; x++) out[x] = sdr_scale_lerp_px(a[x], b[x], w);
}

/* Per-byte rounding average (a + b + 1) >> 1 == NEON vrhadd, 4 bytes at a time. */
static inline uint32_t sdr_scale_rhadd_px(uint32_t a, uint32_t b)
{
    return (a | b) - (((a ^ b) & 0xfefefefeu) >> 1);
}

/* Eighth-phase vertical blend: q = 1..7 -> q/8 of row b, built by bisection from 1-3
 * rounding averages (vrhadd: 1 NEON op per 16 bytes, vs 4 widening multiplies for a
 * full 8-bit weight). Vertical phase error <= 1/16 source line (< 0.15 OLED rows at
 * 480 -> 1080, < 0.3 for a 240-row field): invisible, and monotonic between the rows. */
#ifdef SDR_SCALE_NEON
static inline uint8x16_t sdr_scale_bisect_v(uint8x16_t a, uint8x16_t b, int q)
{
    uint8x16_t m = vrhaddq_u8(a, b);                      /* 4/8 */
    if (q == 4) return m;
    uint8x16_t lo = (q < 4) ? a : m, hi = (q < 4) ? m : b;  /* [0,4/8] or [4/8,1] */
    uint8x16_t m2 = vrhaddq_u8(lo, hi);                   /* 2/8 or 6/8 */
    int r = q & 3;
    if (r == 2) return m2;
    return (r == 1) ? vrhaddq_u8(lo, m2) : vrhaddq_u8(m2, hi);
}
#endif
static inline uint32_t sdr_scale_bisect_px(uint32_t a, uint32_t b, int q)
{
    uint32_t m = sdr_scale_rhadd_px(a, b);
    if (q == 4) return m;
    uint32_t lo = (q < 4) ? a : m, hi = (q < 4) ? m : b;
    uint32_t m2 = sdr_scale_rhadd_px(lo, hi);
    int r = q & 3;
    if (r == 2) return m2;
    return (r == 1) ? sdr_scale_rhadd_px(lo, m2) : sdr_scale_rhadd_px(m2, hi);
}

static inline void sdr_scale_vblend_q(const uint32_t *a, const uint32_t *b, int q,
                                      uint32_t *out, int n)
{
    int x = 0;
#ifdef SDR_SCALE_NEON
    for (; x + 4 <= n; x += 4) {
        uint8x16_t va = vreinterpretq_u8_u32(vld1q_u32(a + x));
        uint8x16_t vb = vreinterpretq_u8_u32(vld1q_u32(b + x));
        vst1q_u32(out + x, vreinterpretq_u32_u8(sdr_scale_bisect_v(va, vb, q)));
    }
#endif
    for (; x < n; x++) out[x] = sdr_scale_bisect_px(a[x], b[x], q);
}

/* One output row of active video (out_w pixels). Returns a pointer to the pixels:
 * either a cached row (eighth phase 0 / 8) or `tmp` holding the blend. */
static inline const uint32_t *sdr_scale_out_row(const sdr_scale_t *s, sdr_scale_cache_t *c,
                                                int oy, uint32_t *tmp)
{
    int s0, w;
    if (oy < s->win_y0 || oy >= s->win_y0 + s->win_h) {   /* letterbox bar */
        for (int x = 0; x < s->out_w; x++) tmp[x] = 0xff000000u;
        return tmp;
    }
    sdr_scale_vmap(s, oy, &s0, &w);
    int q = (w + 16) >> 5;                     /* 0..8 eighth phases */
    if (q == 0) return sdr_scale_cached_hrow(s, c, s0, -1);
    if (q == 8) return sdr_scale_cached_hrow(s, c, s0 + 1, -1);
    const uint32_t *r0 = sdr_scale_cached_hrow(s, c, s0, -1);
    const uint32_t *r1 = sdr_scale_cached_hrow(s, c, s0 + 1, s0);
    sdr_scale_vblend_q(r0, r1, q, tmp, s->out_w);
    return tmp;
}

/* Full output rows [y0..y1) into a dst_w x dst_h ARGB buffer: black outside the
 * active span [out_x0 .. out_x0+out_w). Rows are clamped to [0..min(dst_h,out_h)). */
static inline void sdr_scale_frame_band(uint32_t *dst, int dst_stride, int dst_w, int dst_h,
                                        const sdr_scale_t *s, sdr_scale_cache_t *c,
                                        int y0, int y1)
{
    uint32_t tmp[SDR_SCALE_MAX_OUT_W] __attribute__((aligned(64)));
    int hmax = dst_h < s->out_h ? dst_h : s->out_h;
    if (y0 < 0) y0 = 0;
    if (y1 > hmax) y1 = hmax;
    int x0 = s->out_x0 < 0 ? 0 : s->out_x0;
    int x1 = s->out_x0 + s->out_w;
    if (x1 > dst_w) x1 = dst_w;
    for (int y = y0; y < y1; y++) {
        uint32_t *d = dst + (size_t)y * (size_t)dst_stride;
        for (int x = 0; x < x0; x++) d[x] = 0xff000000u;
        const uint32_t *r = sdr_scale_out_row(s, c, y, tmp);
        if (x1 > x0) memcpy(d + x0, r + (x0 - s->out_x0), (size_t)(x1 - x0) * sizeof(uint32_t));
        for (int x = (x1 > x0 ? x1 : x0); x < dst_w; x++) d[x] = 0xff000000u;
    }
}

#endif /* SDR_SCALE_H */
