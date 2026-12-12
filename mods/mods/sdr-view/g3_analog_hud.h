/*
 * g3_analog_hud.h - Native 1920x1080 anti-aliased customizable DJI Goggles 3 Analog HUD
 *
 * Shared by both mod_sdr_view.so (live OLED L1-fused compositing) and
 * mod_analog_menu.so (big live preview inside the ANALOG HUD customization menu).
 *
 * Supports:
 *   - Side   : OFF (0), RIGHT (1, default), LEFT (2)
 *   - Layout : G3 BAR original bottom strip (0, default), SIDE MIDDLE 4:3 pillarbox (1)
 *   - Fonts  : DJI ITALIC (0), CLEAN SANS (1), TACTICAL (2), RETRO PIXEL (3)
 *   - Sizes  : SMALL 80% (0), MEDIUM 100% (1), LARGE 120% (2), XLARGE 135% (3)
 *   - Colors : AUTO SIGNAL (0), STOCK WHITE (1), EMERALD (2), CYAN (3),
 *              AMBER (4), NIGHT GREEN (5), CRIMSON (6), VIOLET (7)
 *   - Icon   : Design #4 exact chamfered DJI Goggles 3 + +/-13 deg V-stance top
 *              paddles (A2/A3) + center +/-45 deg crossed X patches (R0='/' & R1='\')
 *
 * License: GPL-3.0-or-later. Original code for AnalG3N (based on OpenDJI).
 */
#ifndef ODJI_G3_ANALOG_HUD_H
#define ODJI_G3_ANALOG_HUD_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* HUD Side */
#define G3H_SIDE_OFF     0
#define G3H_SIDE_RIGHT   1  /* Default: right side (stock DJI Goggles 3) */
#define G3H_SIDE_LEFT    2

/* HUD Layout */
#define G3H_LAY_BAR      0  /* Default: Original stock DJI G3 horizontal bottom bar */
#define G3H_LAY_SIDE_MID 1  /* Middle of left/right 4:3 pillarbox (auto-bar in 16:9) */

/* HUD Fonts */
#define G3H_FONT_DJI_ITALIC 0
#define G3H_FONT_CLEAN_SANS 1
#define G3H_FONT_TACTICAL   2
#define G3H_FONT_RETRO_PX   3
#define G3H_FONT_COUNT      4

/* HUD Sizes */
#define G3H_SIZE_SMALL   0
#define G3H_SIZE_MEDIUM  1
#define G3H_SIZE_LARGE   2
#define G3H_SIZE_XLARGE  3
#define G3H_SIZE_COUNT   4

/* HUD Color Palettes */
#define G3H_COL_AUTO     0  /* Dynamic RF: Emerald MRC / Cyan Single / Amber Fringe / Red Lost */
#define G3H_COL_WHITE    1
#define G3H_COL_EMERALD  2
#define G3H_COL_CYAN     3
#define G3H_COL_AMBER    4
#define G3H_COL_NGREEN   5
#define G3H_COL_CRIMSON  6
#define G3H_COL_VIOLET   7
#define G3H_COL_COUNT    8

/* SHM hud_meta valid bit (fits cleanly in sdr_shm_buf.reserved3) */
#define G3H_META_VALID_BIT   (1u << 27)

typedef struct {
    int      hud_side;      /* 0=OFF, 1=RIGHT, 2=LEFT */
    int      hud_layout;    /* 0=G3 BAR, 1=SIDE MIDDLE (4:3) */
    int      hud_font;      /* 0..3 (G3H_FONT_*) */
    int      hud_size;      /* 0..3 (G3H_SIZE_*) */
    int      hud_color;     /* 0..7 (G3H_COL_*) */
    int      is_4_3;        /* 1 = 4:3 pillarboxed (video x=240..1680), 0 = 16:9 */
    int      show_banner;   /* 1 = top debug bar visible */
    uint32_t ant_sel;       /* 0=AUTO, 1=ANT2, 2=ANT3, 3=RX0, 4=RX1, 5=DUAL 2+3 */
    uint32_t auto_ant_idx;  /* 0=A2, 1=A3, 2=R0, 3=R1 */
    uint32_t band_idx;      /* 0..10 -> A,B,E,F,R,L,X,H,U,O,D */
    uint32_t ch_idx;        /* 0..7  -> channel 1..8 */
    int32_t  sig_db;        /* live RSSI in dBm */
    int      cvbs_ok;       /* 1 = video locked, 0 = no signal */
    int      bat_pct;       /* 0..100 live goggles battery %, or -1 if unavailable */
    int      recording;     /* 1 = DVR recording active */
    uint32_t dvr_sec;       /* DVR recording elapsed seconds */
} g3h_params_t;

/* Maximum sprite dimensions across all sizes (XLARGE bar <= 564x96, XLARGE side <= 232x376) */
#define G3H_MAX_ROW_W  576
#define G3H_MAIN_CAP   (236 * 380)  /* 89,680 u32 (> 564*96 = 54,144 and >= 232*376 = 87,232) */
#define G3H_REC_W      176
#define G3H_REC_H       48

typedef struct {
    uint32_t main_px[G3H_MAIN_CAP];
    uint32_t rec_px[G3H_REC_W * G3H_REC_H];
    uint32_t fg_tmp[G3H_MAIN_CAP];
    uint8_t  sh_a[G3H_MAIN_CAP];
    uint8_t  sh_b[G3H_MAIN_CAP];
    int      main_w, main_h, main_x, main_y, main_valid;
    int      rec_x, rec_y, rec_valid;
    g3h_params_t last_main;
    int      last_rec_on, last_rec_is43, last_rec_banner, last_rec_font;
    uint32_t last_rec_sec;
} g3h_cache_t;

/* Pack & unpack telemetry + HUD customization cleanly across SHM flags + hud_meta */
static inline void g3h_unpack_params(uint32_t shm_flags, uint32_t hud_meta,
                                     uint32_t ant_sel, int32_t sig_db,
                                     int bat_pct, g3h_params_t *out)
{
    memset(out, 0, sizeof(*out));
    out->is_4_3  = (shm_flags & 1u) ? 1 : 0;
    out->ant_sel = ant_sel;
    out->sig_db  = sig_db;
    out->bat_pct = bat_pct;
    if (hud_meta & G3H_META_VALID_BIT) {
        out->auto_ant_idx = hud_meta & 3u;
        out->band_idx     = (hud_meta >> 2) & 0xfu;
        out->ch_idx       = (hud_meta >> 6) & 7u;
        out->cvbs_ok      = (hud_meta >> 9) & 1u;
        out->recording    = (hud_meta >> 10) & 1u;
        out->dvr_sec      = (hud_meta >> 11) & 0x1fffu;
        out->show_banner  = (int)((hud_meta >> 26) & 1u);

        out->hud_font     = (int)((shm_flags >> 8)  & 3u);
        out->hud_size     = (int)((shm_flags >> 10) & 3u);
        out->hud_color    = (int)((shm_flags >> 12) & 7u);
        out->hud_layout   = (int)((shm_flags >> 15) & 1u);
        out->hud_side     = (int)((shm_flags >> 16) & 3u);
        if (out->hud_side > 2) out->hud_side = G3H_SIDE_RIGHT;
    } else {
        out->hud_side = G3H_SIDE_OFF;
    }
}

/* ---- Math & Premultiplied ARGB Primitives (Zero libm Dependency) ---- */

static inline float g3h_fabsf(float x) { return x < 0.0f ? -x : x; }
static inline float g3h_minf(float a, float b) { return a < b ? a : b; }
static inline float g3h_maxf(float a, float b) { return a > b ? a : b; }
static inline float g3h_clampf(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

static inline float g3h_sqrtf(float x)
{
    if (x <= 0.0f) return 0.0f;
    union { float f; uint32_t u; } v;
    v.f = x;
    v.u = 0x1fbd1df5u + (v.u >> 1);
    float y = v.f;
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    return y;
}

static inline float g3h_cov(float d, float aa)
{
    float t = g3h_clampf(0.5f - d / aa, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline void g3h_blend_px(uint32_t *dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (a == 0u) return;
    uint32_t sr = ((uint32_t)r * a + 127u) / 255u;
    uint32_t sg = ((uint32_t)g * a + 127u) / 255u;
    uint32_t sb = ((uint32_t)b * a + 127u) / 255u;
    if (a == 255u) {
        *dst = (255u << 24) | (sr << 16) | (sg << 8) | sb;
        return;
    }
    uint32_t d = *dst;
    uint32_t da = d >> 24;
    if (da == 0u) {
        *dst = ((uint32_t)a << 24) | (sr << 16) | (sg << 8) | sb;
        return;
    }
    uint32_t ia = 255u - a;
    uint32_t oa = a + ((da * ia + 127u) / 255u);
    uint32_t or_ = sr + ((((d >> 16) & 0xffu) * ia + 127u) / 255u);
    uint32_t og  = sg + ((((d >>  8) & 0xffu) * ia + 127u) / 255u);
    uint32_t ob  = sb + ((( d        & 0xffu) * ia + 127u) / 255u);
    if (oa  > 255u) oa  = 255u;
    if (or_ > 255u) or_ = 255u;
    if (og  > 255u) og  = 255u;
    if (ob  > 255u) ob  = 255u;
    *dst = (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

static inline void g3h_plot(uint32_t *buf, int w, int h, int x, int y,
                            uint32_t rgb, float alpha)
{
    if (x < 0 || x >= w || y < 0 || y >= h || alpha <= 0.002f) return;
    int ai = (int)(alpha * 255.0f + 0.5f);
    if (ai <= 0) return;
    if (ai > 255) ai = 255;
    g3h_blend_px(&buf[y * w + x],
                 (uint8_t)((rgb >> 16) & 0xffu),
                 (uint8_t)((rgb >>  8) & 0xffu),
                 (uint8_t)( rgb        & 0xffu),
                 (uint8_t)ai);
}

/* ---- 2D SDF Geometry Helpers ---- */

static inline float g3h_sd_seg(float px, float py, float ax, float ay, float bx, float by)
{
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = (denom > 1e-6f) ? g3h_clampf((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return g3h_sqrtf(dx * dx + dy * dy);
}

static inline float g3h_sd_rrect(float px, float py, float cx, float cy,
                                 float hw, float hh, float rad)
{
    float qx = g3h_fabsf(px - cx) - (hw - rad);
    float qy = g3h_fabsf(py - cy) - (hh - rad);
    float ox = g3h_maxf(qx, 0.0f);
    float oy = g3h_maxf(qy, 0.0f);
    return g3h_sqrtf(ox * ox + oy * oy) + g3h_minf(g3h_maxf(qx, qy), 0.0f) - rad;
}

static void g3h_draw_capsule(uint32_t *buf, int w, int h,
                             float ax, float ay, float bx, float by,
                             float radius, uint32_t rgb, float alpha)
{
    float pad = radius + 1.5f;
    int x0 = (int)(g3h_minf(ax, bx) - pad);
    int x1 = (int)(g3h_maxf(ax, bx) + pad) + 1;
    int y0 = (int)(g3h_minf(ay, by) - pad);
    int y1 = (int)(g3h_maxf(ay, by) + pad) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++) {
        float py = (float)y + 0.5f;
        for (int x = x0; x < x1; x++) {
            float d = g3h_sd_seg((float)x + 0.5f, py, ax, ay, bx, by) - radius;
            float c = g3h_cov(d, 1.05f);
            if (c > 0.002f) g3h_plot(buf, w, h, x, y, rgb, alpha * c);
        }
    }
}

/* Sharp square-capped oriented box stroke (used for Tactical angular font) */
static void g3h_draw_flat_seg(uint32_t *buf, int w, int h,
                              float ax, float ay, float bx, float by,
                              float half_w, uint32_t rgb, float alpha)
{
    float dx = bx - ax, dy = by - ay;
    float len = g3h_sqrtf(dx * dx + dy * dy);
    if (len < 0.05f) {
        g3h_draw_capsule(buf, w, h, ax, ay, bx, by, half_w, rgb, alpha);
        return;
    }
    float ux = dx / len, uy = dy / len;
    float cx = 0.5f * (ax + bx), cy = 0.5f * (ay + by);
    float hh = 0.5f * len + half_w * 0.65f;
    float pad = half_w + 2.0f;
    int x0 = (int)(g3h_minf(ax, bx) - pad), x1 = (int)(g3h_maxf(ax, bx) + pad) + 1;
    int y0 = (int)(g3h_minf(ay, by) - pad), y1 = (int)(g3h_maxf(ay, by) + pad) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++) {
        float ry = ((float)y + 0.5f) - cy;
        for (int x = x0; x < x1; x++) {
            float rx = ((float)x + 0.5f) - cx;
            float along  = g3h_fabsf(rx * ux + ry * uy) - hh;
            float across = g3h_fabsf(-rx * uy + ry * ux) - half_w;
            float d = g3h_maxf(along, across);
            float c = g3h_cov(d, 1.0f);
            if (c > 0.002f) g3h_plot(buf, w, h, x, y, rgb, alpha * c);
        }
    }
}

static void g3h_draw_circle(uint32_t *buf, int w, int h,
                            float cx, float cy, float radius,
                            uint32_t rgb, float alpha)
{
    float pad = radius + 1.5f;
    int x0 = (int)(cx - pad), x1 = (int)(cx + pad) + 1;
    int y0 = (int)(cy - pad), y1 = (int)(cy + pad) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++) {
        float dy = ((float)y + 0.5f) - cy;
        for (int x = x0; x < x1; x++) {
            float dx = ((float)x + 0.5f) - cx;
            float d = g3h_sqrtf(dx * dx + dy * dy) - radius;
            float c = g3h_cov(d, 1.05f);
            if (c > 0.002f) g3h_plot(buf, w, h, x, y, rgb, alpha * c);
        }
    }
}

static void g3h_draw_rot_rrect(uint32_t *buf, int w, int h,
                               float cx, float cy, float hw, float hh, float rad,
                               float ca, float sa, uint32_t rgb, float alpha)
{
    float ext = g3h_sqrtf(hw * hw + hh * hh) + 2.0f;
    int x0 = (int)(cx - ext), x1 = (int)(cx + ext) + 1;
    int y0 = (int)(cy - ext), y1 = (int)(cy + ext) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++) {
        float dy = ((float)y + 0.5f) - cy;
        for (int x = x0; x < x1; x++) {
            float dx = ((float)x + 0.5f) - cx;
            float lx =  dx * ca + dy * sa;
            float ly = -dx * sa + dy * ca;
            float d = g3h_sd_rrect(lx, ly, 0.0f, 0.0f, hw, hh, rad);
            float c = g3h_cov(d, 1.05f);
            if (c > 0.002f) g3h_plot(buf, w, h, x, y, rgb, alpha * c);
        }
    }
}

static float g3h_sd_poly(float px, float py, const float (*pts)[2], int n)
{
    float min_d2 = 1e9f;
    float s = 1.0f;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float ex = pts[j][0] - pts[i][0];
        float ey = pts[j][1] - pts[i][1];
        float wx = px - pts[i][0];
        float wy = py - pts[i][1];
        float denom = ex * ex + ey * ey;
        float t = (denom > 1e-6f) ? g3h_clampf((wx * ex + wy * ey) / denom, 0.0f, 1.0f) : 0.0f;
        float bx = wx - ex * t;
        float by = wy - ey * t;
        float d2 = bx * bx + by * by;
        if (d2 < min_d2) min_d2 = d2;

        int c0 = (py >= pts[i][1]);
        int c1 = (py <  pts[j][1]);
        int c2 = (ex * wy > ey * wx);
        if ((c0 && c1 && c2) || (!c0 && !c1 && !c2)) s = -s;
    }
    return s * g3h_sqrtf(min_d2);
}

static void g3h_draw_poly(uint32_t *buf, int w, int h,
                          const float (*pts)[2], int n,
                          uint32_t fill_rgb, float fill_a,
                          uint32_t stroke_rgb, float stroke_a, float stroke_half_w)
{
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    for (int i = 0; i < n; i++) {
        if (pts[i][0] < minx) minx = pts[i][0];
        if (pts[i][0] > maxx) maxx = pts[i][0];
        if (pts[i][1] < miny) miny = pts[i][1];
        if (pts[i][1] > maxy) maxy = pts[i][1];
    }
    float pad = stroke_half_w + 2.0f;
    int x0 = (int)(minx - pad), x1 = (int)(maxx + pad) + 1;
    int y0 = (int)(miny - pad), y1 = (int)(maxy + pad) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++) {
        float py = (float)y + 0.5f;
        for (int x = x0; x < x1; x++) {
            float d = g3h_sd_poly((float)x + 0.5f, py, pts, n);
            if (fill_a > 0.002f) {
                float fc = g3h_cov(d, 1.05f);
                if (fc > 0.002f) g3h_plot(buf, w, h, x, y, fill_rgb, fill_a * fc);
            }
            if (stroke_a > 0.002f && stroke_half_w > 0.05f) {
                float sc = g3h_cov(g3h_fabsf(d) - stroke_half_w, 1.05f);
                if (sc > 0.002f) g3h_plot(buf, w, h, x, y, stroke_rgb, stroke_a * sc);
            }
        }
    }
}

/* ---- 4 Distinct Native 1080p Font Families ----
 *   0 = DJI ITALIC   : Bold slanted rounded-capsule sans (stock Goggles 3)
 *   1 = CLEAN SANS   : Crisp upright geometric sans
 *   2 = TACTICAL     : Sharp square-cut military / FPV OSD tech
 *   3 = RETRO PIXEL  : Crisp sharp-edged 5x7 arcade/Betaflight OSD grid */
static uint8_t g3h_pixel5x7_row(char c, int r)
{
    static const uint8_t DIG[10][7] = {
        {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e},
        {0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}, {0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e},
        {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e},
        {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, {0x1f,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}
    };
    static const uint8_t LET[26][7] = {
        {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e},
        {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c},
        {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, {0x11,0x11,0x11,0x1f,0x11,0x11,0x11},
        {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0c},
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1f},
        {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, {0x11,0x19,0x15,0x13,0x11,0x11,0x11},
        {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11},
        {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, {0x1f,0x04,0x04,0x04,0x04,0x04,0x04},
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x11,0x11,0x11,0x11,0x11,0x0a,0x04},
        {0x11,0x11,0x11,0x15,0x15,0x1b,0x11}, {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11},
        {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}
    };
    if (r < 0 || r >= 7) return 0u;
    if (c >= '0' && c <= '9') return DIG[c - '0'][r];
    if (c >= 'A' && c <= 'Z') return LET[c - 'A'][r];
    if (c == 'd') { static const uint8_t d[7]={0x01,0x01,0x0f,0x11,0x11,0x11,0x0f}; return d[r]; }
    if (c == 'm') { static const uint8_t m[7]={0x00,0x00,0x1a,0x15,0x15,0x15,0x11}; return m[r]; }
    if (c == '-') return (r == 3) ? 0x1fu : 0u;
    if (c == '+') return (r == 3) ? 0x1fu : ((r >= 1 && r <= 5) ? 0x04u : 0u);
    if (c == ':') return (r == 2 || r == 5) ? 0x04u : 0u;
    if (c == '%') { static const uint8_t p[7]={0x19,0x1a,0x02,0x04,0x08,0x0b,0x13}; return p[r]; }
    return 0u;
}

static const uint8_t *g3h_glyph_strokes(char ch, float *out_adv)
{
    #define P(x, y) ((uint8_t)(((x) << 4) | (y)))
    #define BRK     0xfeu
    #define END     0xffu
    static const uint8_t G_0[] = { P(2,0),P(6,0),P(8,2),P(8,10),P(6,12),P(2,12),P(0,10),P(0,2),P(2,0), END };
    static const uint8_t G_1[] = { P(1,2),P(4,0),P(4,12), BRK, P(1,12),P(7,12), END };
    static const uint8_t G_2[] = { P(0,3),P(2,0),P(6,0),P(8,2),P(8,4),P(6,6),P(0,12),P(8,12), END };
    static const uint8_t G_3[] = { P(0,2),P(2,0),P(6,0),P(8,2),P(8,4),P(6,6),P(3,6), BRK, P(6,6),P(8,8),P(8,10),P(6,12),P(2,12),P(0,10), END };
    static const uint8_t G_4[] = { P(6,12),P(6,0),P(0,8),P(8,8), END };
    static const uint8_t G_5[] = { P(8,0),P(1,0),P(0,5),P(6,5),P(8,7),P(8,10),P(6,12),P(2,12),P(0,10), END };
    static const uint8_t G_6[] = { P(7,1),P(5,0),P(2,0),P(0,2),P(0,10),P(2,12),P(6,12),P(8,10),P(8,7),P(6,5),P(2,5),P(0,7), END };
    static const uint8_t G_7[] = { P(0,0),P(8,0),P(3,12), END };
    static const uint8_t G_8[] = { P(2,6),P(0,4),P(0,2),P(2,0),P(6,0),P(8,2),P(8,4),P(6,6),P(2,6),P(0,8),P(0,10),P(2,12),P(6,12),P(8,10),P(8,8),P(6,6), END };
    static const uint8_t G_9[] = { P(1,11),P(3,12),P(6,12),P(8,10),P(8,2),P(6,0),P(2,0),P(0,2),P(0,5),P(2,7),P(6,7),P(8,5), END };

    static const uint8_t G_A[] = { P(0,12),P(4,0),P(8,12), BRK, P(1,8),P(7,8), END };
    static const uint8_t G_B[] = { P(0,12),P(0,0),P(6,0),P(8,2),P(8,4),P(6,6),P(0,6), BRK, P(6,6),P(8,8),P(8,10),P(6,12),P(0,12), END };
    static const uint8_t G_C[] = { P(8,2),P(6,0),P(2,0),P(0,2),P(0,10),P(2,12),P(6,12),P(8,10), END };
    static const uint8_t G_D[] = { P(0,12),P(0,0),P(5,0),P(8,3),P(8,9),P(5,12),P(0,12), END };
    static const uint8_t G_E[] = { P(8,0),P(0,0),P(0,12),P(8,12), BRK, P(0,6),P(6,6), END };
    static const uint8_t G_F[] = { P(8,0),P(0,0),P(0,12), BRK, P(0,6),P(6,6), END };
    static const uint8_t G_G[] = { P(8,2),P(6,0),P(2,0),P(0,2),P(0,10),P(2,12),P(6,12),P(8,10),P(8,6),P(5,6), END };
    static const uint8_t G_H[] = { P(0,0),P(0,12), BRK, P(8,0),P(8,12), BRK, P(0,6),P(8,6), END };
    static const uint8_t G_I[] = { P(2,0),P(6,0), BRK, P(4,0),P(4,12), BRK, P(2,12),P(6,12), END };
    static const uint8_t G_L[] = { P(0,0),P(0,12),P(7,12), END };
    static const uint8_t G_M[] = { P(0,12),P(0,0),P(4,7),P(8,0),P(8,12), END };
    static const uint8_t G_N[] = { P(0,12),P(0,0),P(8,12),P(8,0), END };
    static const uint8_t G_O[] = { P(2,0),P(6,0),P(8,2),P(8,10),P(6,12),P(2,12),P(0,10),P(0,2),P(2,0), END };
    static const uint8_t G_P[] = { P(0,12),P(0,0),P(6,0),P(8,2),P(8,5),P(6,7),P(0,7), END };
    static const uint8_t G_R[] = { P(0,12),P(0,0),P(6,0),P(8,2),P(8,5),P(6,7),P(0,7), BRK, P(5,7),P(8,12), END };
    static const uint8_t G_S[] = { P(8,2),P(6,0),P(2,0),P(0,2),P(0,4),P(2,6),P(6,6),P(8,8),P(8,10),P(6,12),P(2,12),P(0,10), END };
    static const uint8_t G_T[] = { P(0,0),P(8,0), BRK, P(4,0),P(4,12), END };
    static const uint8_t G_U[] = { P(0,0),P(0,10),P(2,12),P(6,12),P(8,10),P(8,0), END };
    static const uint8_t G_X[] = { P(0,0),P(8,12), BRK, P(8,0),P(0,12), END };
    static const uint8_t G_d[] = { P(7,0),P(7,12), BRK, P(7,6),P(5,4),P(2,4),P(0,6),P(0,10),P(2,12),P(5,12),P(7,10), END };
    static const uint8_t G_m[] = { P(0,12),P(0,4), BRK, P(0,6),P(2,4),P(4,6),P(4,12), BRK, P(4,6),P(6,4),P(8,6),P(8,12), END };
    static const uint8_t G_MIN[] = { P(1,6),P(7,6), END };
    static const uint8_t G_PLS[] = { P(1,6),P(7,6), BRK, P(4,3),P(4,9), END };
    static const uint8_t G_COL[] = { P(3,3),P(3,4), BRK, P(3,9),P(3,10), END };
    static const uint8_t G_PCT[] = {
        P(0,1),P(2,1),P(2,4),P(0,4),P(0,1), BRK,
        P(7,0),P(1,12), BRK,
        P(6,8),P(8,8),P(8,11),P(6,11),P(6,8), END
    };
    #undef P
    #undef BRK
    #undef END

    *out_adv = 10.6f;
    switch (ch) {
    case '0': return G_0;
    case '1': *out_adv = 8.6f; return G_1;
    case '2': return G_2;
    case '3': return G_3;
    case '4': return G_4;
    case '5': return G_5;
    case '6': return G_6;
    case '7': return G_7;
    case '8': return G_8;
    case '9': return G_9;
    case 'A': return G_A;
    case 'B': return G_B;
    case 'C': return G_C;
    case 'D': return G_D;
    case 'E': return G_E;
    case 'F': return G_F;
    case 'G': return G_G;
    case 'H': return G_H;
    case 'I': *out_adv = 7.4f; return G_I;
    case 'L': *out_adv = 9.4f; return G_L;
    case 'M': *out_adv = 11.4f; return G_M;
    case 'N': return G_N;
    case 'O': return G_O;
    case 'P': return G_P;
    case 'R': return G_R;
    case 'S': return G_S;
    case 'T': return G_T;
    case 'U': return G_U;
    case 'X': return G_X;
    case 'd': *out_adv = 9.8f; return G_d;
    case 'm': *out_adv = 11.2f; return G_m;
    case '-': *out_adv = 8.4f; return G_MIN;
    case '+': *out_adv = 9.2f; return G_PLS;
    case ':': *out_adv = 6.0f; return G_COL;
    case '%': *out_adv = 11.6f; return G_PCT;
    case ' ': *out_adv = 5.4f; return NULL;
    default:  *out_adv = 6.0f; return NULL;
    }
}

static float g3h_measure_text_font(const char *s, float height_px, int font_id)
{
    if (font_id == G3H_FONT_RETRO_PX) {
        float cell = height_px / 7.0f;
        float w = 0.0f;
        while (*s) { w += (*s == ' ' ? 4.0f : 6.0f) * cell; s++; }
        return w;
    }
    float scale = height_px / 12.0f;
    float w_mul = (font_id == G3H_FONT_TACTICAL) ? 1.06f : 1.0f;
    float w = 0.0f;
    while (*s) {
        float adv = 10.0f;
        (void)g3h_glyph_strokes(*s, &adv);
        w += adv * scale * w_mul;
        s++;
    }
    return w;
}

static float g3h_draw_text_font(uint32_t *buf, int w, int h,
                                float x, float y, const char *s,
                                float height_px, float stroke_r,
                                int font_id, uint32_t rgb, float alpha)
{
    if (font_id == G3H_FONT_RETRO_PX) {
        float cell = height_px / 7.0f;
        float cx = x;
        while (*s) {
            if (*s == ' ') { cx += 4.0f * cell; s++; continue; }
            for (int r = 0; r < 7; r++) {
                uint8_t bits = g3h_pixel5x7_row(*s, r);
                if (!bits) continue;
                int py0 = (int)(y + (float)r * cell + 0.5f);
                int py1 = (int)(y + (float)(r + 1) * cell + 0.5f);
                if (py1 <= py0) py1 = py0 + 1;
                for (int c = 0; c < 5; c++) {
                    if (!(bits & (0x10u >> c))) continue;
                    int px0 = (int)(cx + (float)c * cell + 0.5f);
                    int px1 = (int)(cx + (float)(c + 1) * cell + 0.5f);
                    if (px1 <= px0) px1 = px0 + 1;
                    for (int py = py0; py < py1; py++)
                        for (int px = px0; px < px1; px++)
                            g3h_plot(buf, w, h, px, py, rgb, alpha);
                }
            }
            cx += 6.0f * cell;
            s++;
        }
        return cx - x;
    }

    const float scale = height_px / 12.0f;
    const float slant = (font_id == G3H_FONT_DJI_ITALIC) ? 0.165f :
                        ((font_id == G3H_FONT_TACTICAL)  ? 0.055f : 0.0f);
    const float w_mul = (font_id == G3H_FONT_TACTICAL) ? 1.06f : 1.0f;
    const float rad   = (font_id == G3H_FONT_CLEAN_SANS) ? (stroke_r * 0.90f) :
                        ((font_id == G3H_FONT_TACTICAL)  ? (stroke_r * 1.05f) : stroke_r);
    float cx = x;
    while (*s) {
        float adv = 10.0f;
        const uint8_t *g = g3h_glyph_strokes(*s, &adv);
        if (g) {
            int have_prev = 0;
            float px0 = 0.0f, py0 = 0.0f;
            for (int i = 0; g[i] != 0xffu; i++) {
                if (g[i] == 0xfeu) { have_prev = 0; continue; }
                float gx = (float)(g[i] >> 4) * w_mul;
                float gy = (float)(g[i] & 0x0fu);
                float sx = cx + (gx + (12.0f - gy) * slant) * scale;
                float sy = y  + gy * scale;
                if (have_prev) {
                    if (font_id == G3H_FONT_TACTICAL)
                        g3h_draw_flat_seg(buf, w, h, px0, py0, sx, sy, rad, rgb, alpha);
                    else
                        g3h_draw_capsule(buf, w, h, px0, py0, sx, sy, rad, rgb, alpha);
                }
                px0 = sx;
                py0 = sy;
                have_prev = 1;
            }
        }
        cx += adv * scale * w_mul;
        s++;
    }
    return cx - x;
}

/* ---- Slanted/Upright 4-Bar Rising Signal Meter ---- */
static void g3h_draw_signal_bars(uint32_t *buf, int w, int h,
                                 float x, float y_bot, float bar_w, float gap,
                                 float max_h, int filled, int active,
                                 int font_id, uint32_t active_rgb, float alpha_scale)
{
    static const float frac[4] = { 0.30f, 0.52f, 0.76f, 1.00f };
    const float slant = (font_id == G3H_FONT_DJI_ITALIC) ? 0.15f :
                        ((font_id == G3H_FONT_TACTICAL)  ? 0.06f : 0.0f);
    for (int i = 0; i < 4; i++) {
        float bh = max_h * frac[i];
        float bx = x + (float)i * (bar_w + gap);
        float yt = y_bot - bh;
        float yb = y_bot;
        float pts[4][2] = {
            { bx + bh * slant,         yt },
            { bx + bh * slant + bar_w, yt },
            { bx + bar_w,              yb },
            { bx,                      yb }
        };
        int on = (active && i < filled);
        uint32_t col = on ? active_rgb : 0xd0dce6u;
        float a = on ? alpha_scale : (0.42f * alpha_scale);
        g3h_draw_poly(buf, w, h, pts, 4, col, a, 0u, 0.0f, 0.0f);
    }
}

/* ---- Design #4 Exact Chamfered DJI Goggles 3 + V-Stance Paddles + Center X ---- */
static void g3h_draw_design4_goggles(uint32_t *buf, int w, int h,
                                     float ox, float oy, float sz_w,
                                     uint32_t act_mask, int is_dual,
                                     uint32_t accent_rgb, uint32_t rim_rgb)
{
    const float s = sz_w / 48.0f;
    const int a2 = (act_mask & 1u) != 0u;
    const int a3 = (act_mask & 2u) != 0u;
    const int r0 = (act_mask & 4u) != 0u; /* "/" */
    const int r1 = (act_mask & 8u) != 0u; /* "\" */

    if (a2) {
        g3h_draw_capsule(buf, w, h, ox +  6.2f * s, oy + 4.2f * s, ox +  8.8f * s, oy + 2.2f * s, 0.72f * s, accent_rgb, 0.92f);
        g3h_draw_capsule(buf, w, h, ox +  8.8f * s, oy + 2.2f * s, ox + 12.2f * s, oy + 2.5f * s, 0.72f * s, accent_rgb, 0.92f);
    }
    if (a3) {
        g3h_draw_capsule(buf, w, h, ox + 41.8f * s, oy + 4.2f * s, ox + 39.2f * s, oy + 2.2f * s, 0.72f * s, accent_rgb, 0.92f);
        g3h_draw_capsule(buf, w, h, ox + 39.2f * s, oy + 2.2f * s, ox + 35.8f * s, oy + 2.5f * s, 0.72f * s, accent_rgb, 0.92f);
    }
    if (is_dual) {
        g3h_draw_capsule(buf, w, h, ox + 16.2f * s, oy + 8.0f * s, ox + 19.2f * s, oy + 7.0f * s, 0.65f * s, accent_rgb, 0.78f);
        g3h_draw_capsule(buf, w, h, ox + 22.0f * s, oy + 6.5f * s, ox + 26.0f * s, oy + 6.5f * s, 0.65f * s, accent_rgb, 0.85f);
        g3h_draw_capsule(buf, w, h, ox + 28.8f * s, oy + 7.0f * s, ox + 31.8f * s, oy + 8.0f * s, 0.65f * s, accent_rgb, 0.78f);
    }

    const float c13 = 0.97437f, s13 = 0.22495f;
    g3h_draw_rot_rrect(buf, w, h, ox + 11.45f * s, oy + 10.05f * s,
                       1.95f * s, 5.7f * s, 1.5f * s, c13, -s13,
                       a2 ? accent_rgb : 0xffffffu, a2 ? 1.0f : 0.36f);
    g3h_draw_circle(buf, w, h, ox + 12.65f * s, oy + 15.05f * s, 1.45f * s,
                    a2 ? 0xffffffu : rim_rgb, a2 ? 0.88f : 0.62f);

    g3h_draw_rot_rrect(buf, w, h, ox + 36.55f * s, oy + 10.05f * s,
                       1.95f * s, 5.7f * s, 1.5f * s, c13, s13,
                       a3 ? accent_rgb : 0xffffffu, a3 ? 1.0f : 0.36f);
    g3h_draw_circle(buf, w, h, ox + 35.35f * s, oy + 15.05f * s, 1.45f * s,
                    a3 ? 0xffffffu : rim_rgb, a3 ? 0.88f : 0.62f);

    static const float OUTER_RAW[12][2] = {
        {14.2f,17.0f}, {33.8f,17.0f}, {41.6f,22.8f}, {43.4f,29.6f},
        {37.8f,38.6f}, {31.4f,39.0f}, {28.4f,37.8f}, {19.6f,37.8f},
        {16.6f,39.0f}, {10.2f,38.6f}, { 4.6f,29.6f}, { 6.4f,22.8f}
    };
    float outer_p[12][2];
    for (int i = 0; i < 12; i++) {
        outer_p[i][0] = ox + OUTER_RAW[i][0] * s;
        outer_p[i][1] = oy + OUTER_RAW[i][1] * s;
    }
    g3h_draw_poly(buf, w, h, outer_p, 12, 0x080d14u, 0.74f, rim_rgb, 1.0f, 1.25f * s);

    static const float INNER_RAW[12][2] = {
        {15.6f,21.0f}, {32.4f,21.0f}, {37.8f,25.0f}, {38.8f,29.4f},
        {35.4f,34.8f}, {29.6f,34.4f}, {26.2f,28.6f}, {21.8f,28.6f},
        {18.4f,34.4f}, {12.6f,34.8f}, { 9.2f,29.4f}, {10.2f,25.0f}
    };
    float inner_p[12][2];
    for (int i = 0; i < 12; i++) {
        inner_p[i][0] = ox + INNER_RAW[i][0] * s;
        inner_p[i][1] = oy + INNER_RAW[i][1] * s;
    }
    g3h_draw_poly(buf, w, h, inner_p, 12, 0xffffffu, 0.13f, 0xffffffu, 0.50f, 0.52f * s);

    const float c48 = 0.66913f, s48 = 0.74314f;
    const float xcx = ox + 24.0f * s, xcy = oy + 26.7f * s;
    const float xhw = 1.35f * s, xhh = 6.3f * s, xrd = 1.05f * s;
    if (r0 && !r1) {
        g3h_draw_rot_rrect(buf, w, h, xcx, xcy, xhw, xhh, xrd, c48, -s48, 0xffffffu, 0.24f);
        g3h_draw_rot_rrect(buf, w, h, xcx, xcy, xhw * 1.45f, xhh * 1.04f, xrd * 1.3f, c48,  s48, accent_rgb, 0.24f);
        g3h_draw_rot_rrect(buf, w, h, xcx, xcy, xhw, xhh, xrd, c48,  s48, accent_rgb, 1.0f);
    } else if (r1 && !r0) {
        g3h_draw_rot_rrect(buf, w, h, xcx, xcy, xhw, xhh, xrd, c48,  s48, 0xffffffu, 0.24f);
        g3h_draw_rot_rrect(buf, w, h, xcx, xcy, xhw * 1.45f, xhh * 1.04f, xrd * 1.3f, c48, -s48, accent_rgb, 0.24f);
        g3h_draw_rot_rrect(buf, w, h, xcx, xcy, xhw, xhh, xrd, c48, -s48, accent_rgb, 1.0f);
    } else {
        g3h_draw_rot_rrect(buf, w, h, xcx, xcy, xhw, xhh, xrd, c48,  s48, r0 ? accent_rgb : 0xffffffu, r0 ? 1.0f : 0.24f);
        g3h_draw_rot_rrect(buf, w, h, xcx, xcy, xhw, xhh, xrd, c48, -s48, r1 ? accent_rgb : 0xffffffu, r1 ? 1.0f : 0.24f);
    }
}

/* Bake smooth soft dark drop shadow behind fg -> out (premul ARGB) */
static void g3h_bake_shadow(const uint32_t *fg, uint32_t *out, uint8_t *a_tmp, uint8_t *b_tmp,
                            int w, int h)
{
    memset(a_tmp, 0, (size_t)w * (size_t)h);
    for (int y = 0; y < h; y++) {
        int sy = y - 2;
        if (sy < 0) continue;
        const uint32_t *srow = fg + sy * w;
        uint8_t *drow = a_tmp + y * w;
        for (int x = 1; x < w; x++) drow[x] = (uint8_t)(srow[x - 1] >> 24);
    }
    for (int y = 0; y < h; y++) {
        const uint8_t *sr = a_tmp + y * w;
        uint8_t *dr = b_tmp + y * w;
        for (int x = 0; x < w; x++) {
            uint32_t sum = 0u;
            int x0 = x - 2; if (x0 < 0) x0 = 0;
            int x1 = x + 2; if (x1 >= w) x1 = w - 1;
            for (int k = x0; k <= x1; k++) sum += sr[k];
            dr[x] = (uint8_t)(sum / 5u);
        }
    }
    for (int y = 0; y < h; y++) {
        int y0 = y - 2; if (y0 < 0) y0 = 0;
        int y1 = y + 2; if (y1 >= h) y1 = h - 1;
        for (int x = 0; x < w; x++) {
            uint32_t sum = 0u;
            for (int k = y0; k <= y1; k++) sum += b_tmp[k * w + x];
            uint32_t sha = (sum * 215u) / (5u * 255u);
            if (sha > 220u) sha = 220u;
            uint32_t fp = fg[y * w + x];
            uint32_t fa = fp >> 24;
            if (fa == 0u) {
                out[y * w + x] = (sha << 24);
            } else if (fa == 255u) {
                out[y * w + x] = fp;
            } else {
                uint32_t oa = fa + ((sha * (255u - fa) + 127u) / 255u);
                if (oa > 255u) oa = 255u;
                out[y * w + x] = (oa << 24) | (fp & 0x00ffffffu);
            }
        }
    }
}

static void g3h_fmt_ch(uint32_t band_idx, uint32_t ch_idx, char out[8])
{
    static const char BANDS[11] = { 'A','B','E','F','R','L','X','H','U','O','D' };
    out[0] = (band_idx < 11u) ? BANDS[band_idx] : 'R';
    out[1] = (char)('1' + (ch_idx & 7u));
    out[2] = '\0';
}

static void g3h_fmt_dbm(int32_t db, char out[16])
{
    char *p = out;
    if (db < 0) { *p++ = '-'; db = -db; }
    if (db >= 100) *p++ = (char)('0' + ((db / 100) % 10));
    if (db >= 10)  *p++ = (char)('0' + ((db / 10) % 10));
    *p++ = (char)('0' + (db % 10));
    *p++ = ' '; *p++ = 'd'; *p++ = 'B'; *p++ = 'm'; *p = '\0';
}

static void g3h_fmt_bat(int pct, char out[8])
{
    if (pct < 0 || pct > 100) {
        out[0] = '-'; out[1] = '-'; out[2] = '%'; out[3] = '\0';
        return;
    }
    char *p = out;
    if (pct >= 100) { *p++ = '1'; *p++ = '0'; *p++ = '0'; }
    else {
        if (pct >= 10) *p++ = (char)('0' + (pct / 10));
        *p++ = (char)('0' + (pct % 10));
    }
    *p++ = '%'; *p = '\0';
}

static int g3h_calc_bars(int32_t sig_db, int cvbs_ok)
{
    if (!cvbs_ok) return 0;
    if (sig_db >= -52) return 4;
    if (sig_db >= -64) return 3;
    if (sig_db >= -73) return 2;
    return 1;
}

static uint32_t g3h_color_swatch(int color_id)
{
    static const uint32_t PAL[G3H_COL_COUNT] = {
        0x34f5a4u, /* AUTO (emerald swatch) */
        0xffffffu, /* STOCK WHITE */
        0x34f5a4u, /* EMERALD */
        0x38e0ffu, /* CYAN */
        0xffbe3bu, /* AMBER */
        0x39ff6eu, /* NIGHT GREEN */
        0xff5252u, /* CRIMSON */
        0xc084fcu  /* VIOLET */
    };
    if (color_id < 0 || color_id >= G3H_COL_COUNT) return PAL[0];
    return PAL[color_id];
}

static uint32_t g3h_accent_rgb(int color_id, int bars, int cvbs_ok, int is_dual)
{
    if (color_id == G3H_COL_AUTO) {
        if (!cvbs_ok || bars <= 1) return 0xff5252u;
        if (bars == 2)             return 0xffbe3bu;
        return is_dual ? 0x34f5a4u : 0x38e0ffu;
    }
    if (color_id == G3H_COL_WHITE && !cvbs_ok) return 0xff6464u;
    return g3h_color_swatch(color_id);
}

static uint32_t g3h_bat_rgb(int pct, int color_id)
{
    if (pct >= 0 && pct <= 15) return 0xff4d57u;
    if (pct >= 0 && pct <= 30) return 0xffbe3bu;
    if (color_id == G3H_COL_NGREEN) return 0xc8ffd8u;
    if (color_id == G3H_COL_AMBER)  return 0xfff0ccu;
    return 0xffffffu;
}

static void g3h_update_cache(g3h_cache_t *c, const g3h_params_t *p)
{
    const int side = p->hud_side;
    const int use_side_mid = (p->is_4_3 && side != G3H_SIDE_OFF && p->hud_layout == G3H_LAY_SIDE_MID);
    const int font = (p->hud_font >= 0 && p->hud_font < G3H_FONT_COUNT) ? p->hud_font : 0;
    const int sz_i = (p->hud_size >= 0 && p->hud_size < G3H_SIZE_COUNT) ? p->hud_size : 1;
    const int col_i = (p->hud_color >= 0 && p->hud_color < G3H_COL_COUNT) ? p->hud_color : 0;

    if (side == G3H_SIDE_OFF) {
        c->main_valid = 0;
    } else {
        int need_main = (!c->main_valid ||
                         c->last_main.hud_side     != p->hud_side     ||
                         c->last_main.hud_layout   != p->hud_layout   ||
                         c->last_main.hud_font     != p->hud_font     ||
                         c->last_main.hud_size     != p->hud_size     ||
                         c->last_main.hud_color    != p->hud_color    ||
                         c->last_main.is_4_3       != p->is_4_3       ||
                         c->last_main.ant_sel      != p->ant_sel      ||
                         c->last_main.auto_ant_idx != p->auto_ant_idx ||
                         c->last_main.band_idx     != p->band_idx     ||
                         c->last_main.ch_idx       != p->ch_idx       ||
                         (p->cvbs_ok && c->last_main.sig_db != p->sig_db) || /* "NO SIG": dBm not drawn */
                         c->last_main.cvbs_ok      != p->cvbs_ok      ||
                         c->last_main.bat_pct      != p->bat_pct);
        if (need_main) {
            uint32_t mask = 0u;
            if (p->ant_sel >= 5u)      mask = 0x03u;
            else if (p->ant_sel == 0u) mask = 1u << (p->auto_ant_idx & 3u);
            else                       mask = 1u << ((p->ant_sel - 1u) & 3u);

            const int is_dual   = (p->ant_sel >= 5u);
            const int is_auto   = (p->ant_sel == 0u);
            const int bars      = g3h_calc_bars(p->sig_db, p->cvbs_ok);
            const uint32_t acc  = g3h_accent_rgb(col_i, bars, p->cvbs_ok, is_dual);
            const uint32_t bcol = g3h_bat_rgb(p->bat_pct, col_i);
            const uint32_t txt_hi = (col_i == G3H_COL_NGREEN) ? 0xd0ffdeu : 0xffffffu;
            const uint32_t txt_lo = (col_i == G3H_COL_NGREEN) ? 0x8be8a8u : 0xe2f0fau;
            const int use_int   = (mask & 0x0cu) != 0u;
            const char *n1      = use_int ? "R0" : "A2";
            const char *n2      = use_int ? "R1" : "A3";
            const int on1       = use_int ? ((mask & 4u) != 0u) : ((mask & 1u) != 0u);
            const int on2       = use_int ? ((mask & 8u) != 0u) : ((mask & 2u) != 0u);
            const char *mtag    = is_dual ? "MRC" : (is_auto ? "AUTO" : "FIX");
            char ch_s[8], db_s[16], bat_s[8];
            g3h_fmt_ch(p->band_idx, p->ch_idx, ch_s);
            if (p->cvbs_ok) g3h_fmt_dbm(p->sig_db, db_s);
            else            { db_s[0]='N'; db_s[1]='O'; db_s[2]=' '; db_s[3]='S'; db_s[4]='I'; db_s[5]='G'; db_s[6]=0; }
            g3h_fmt_bat(p->bat_pct, bat_s);

            if (use_side_mid) {
                /* Vertical centered 4:3 pillarbox dock (clamped cleanly inside 240 px pillarbox) */
                static const float VSC[4] = { 0.84f, 1.00f, 1.10f, 1.16f };
                const float k = VSC[sz_i];
                int W = (int)(198.0f * k + 0.5f);
                int H = (int)(318.0f * k + 0.5f);
                if (W > 232) W = 232;
                if (H > 376) H = 376;
                memset(c->fg_tmp, 0, (size_t)W * (size_t)H * 4u);

                float icon_w = 100.0f * k;
                g3h_draw_design4_goggles(c->fg_tmp, W, H, ((float)W - icon_w) * 0.5f, 10.0f * k,
                                         icon_w, mask, is_dual, acc, bcol);

                const char *ml = is_dual ? "MRC 2+3" : (is_auto ? "AUTO RX" : "FIX ANT");
                float mlw = g3h_measure_text_font(ml, 14.5f * k, font);
                g3h_draw_text_font(c->fg_tmp, W, H, ((float)W - mlw) * 0.5f, 110.0f * k,
                                   ml, 14.5f * k, 1.30f * k, font, acc, 0.96f);

                float row_x = ((float)W - 118.0f * k) * 0.5f;
                g3h_draw_text_font(c->fg_tmp, W, H, row_x, 144.0f * k, n1, 14.5f * k, 1.30f * k, font, on1 ? acc : txt_hi, on1 ? 1.0f : 0.34f);
                g3h_draw_signal_bars(c->fg_tmp, W, H, row_x + 42.0f * k, 159.0f * k, 9.0f * k, 5.2f * k, 18.0f * k, bars, on1, font, acc, on1 ? 1.0f : 0.34f);

                g3h_draw_text_font(c->fg_tmp, W, H, row_x, 174.0f * k, n2, 14.5f * k, 1.30f * k, font, on2 ? acc : txt_hi, on2 ? 1.0f : 0.34f);
                g3h_draw_signal_bars(c->fg_tmp, W, H, row_x + 42.0f * k, 189.0f * k, 9.0f * k, 5.2f * k, 18.0f * k, bars, on2, font, acc, on2 ? 1.0f : 0.34f);

                float chw = g3h_measure_text_font(ch_s, 23.0f * k, font);
                g3h_draw_text_font(c->fg_tmp, W, H, ((float)W - chw) * 0.5f, 208.0f * k, ch_s, 23.0f * k, 1.95f * k, font, txt_hi, 1.0f);
                float dbw = g3h_measure_text_font(db_s, 13.5f * k, font);
                g3h_draw_text_font(c->fg_tmp, W, H, ((float)W - dbw) * 0.5f, 240.0f * k, db_s, 13.5f * k, 1.20f * k, font, txt_lo, 0.90f);

                g3h_draw_capsule(c->fg_tmp, W, H, 30.0f * k, 266.0f * k, (float)W - 30.0f * k, 266.0f * k, 0.7f, 0xffffffu, 0.24f);
                float btw = g3h_measure_text_font(bat_s, 23.0f * k, font);
                g3h_draw_text_font(c->fg_tmp, W, H, ((float)W - btw) * 0.5f, 280.0f * k, bat_s, 23.0f * k, 1.95f * k, font, bcol, 1.0f);

                g3h_bake_shadow(c->fg_tmp, c->main_px, c->sh_a, c->sh_b, W, H);
                c->main_w = W;
                c->main_h = H;
                c->main_x = (side == G3H_SIDE_LEFT) ? ((240 - W) / 2) : (1680 + (240 - W) / 2);
                c->main_y = (1080 - H) / 2; /* Centered in the middle of the left/right 4:3 side! */
            } else {
                /* Original Stock DJI Goggles 3 Horizontal Bar (Bottom-Right or Bottom-Left) */
                static const float HSC[4] = { 0.82f, 1.00f, 1.18f, 1.32f };
                const float k = HSC[sz_i];
                int W = (int)(424.0f * k + 0.5f);
                int H = (int)(72.0f  * k + 0.5f);
                if (W > 564) W = 564;
                if (H > 96)  H = 96;
                memset(c->fg_tmp, 0, (size_t)W * (size_t)H * 4u);

                g3h_draw_text_font(c->fg_tmp, W, H, 14.0f * k, 16.0f * k, n1, 14.0f * k, 1.25f * k, font, on1 ? acc : txt_hi, on1 ? 1.0f : 0.34f);
                g3h_draw_signal_bars(c->fg_tmp, W, H, 48.0f * k, 30.0f * k, 7.5f * k, 4.5f * k, 17.0f * k, bars, on1, font, acc, on1 ? 1.0f : 0.34f);

                g3h_draw_text_font(c->fg_tmp, W, H, 14.0f * k, 42.0f * k, n2, 14.0f * k, 1.25f * k, font, on2 ? acc : txt_hi, on2 ? 1.0f : 0.34f);
                g3h_draw_signal_bars(c->fg_tmp, W, H, 48.0f * k, 56.0f * k, 7.5f * k, 4.5f * k, 17.0f * k, bars, on2, font, acc, on2 ? 1.0f : 0.34f);

                float ch_w = g3h_draw_text_font(c->fg_tmp, W, H, 118.0f * k, 14.0f * k, ch_s, 23.0f * k, 2.0f * k, font, txt_hi, 1.0f);
                float pill_x = 118.0f * k + ch_w + 7.0f * k;
                float tag_w  = g3h_measure_text_font(mtag, 11.5f * k, font);
                float pill_w = tag_w + 10.0f * k;
                float pill_pts[4][2] = {
                    { pill_x,          17.0f * k },
                    { pill_x + pill_w, 17.0f * k },
                    { pill_x + pill_w, 35.0f * k },
                    { pill_x,          35.0f * k }
                };
                g3h_draw_poly(c->fg_tmp, W, H, pill_pts, 4, 0x050a10u, 0.56f, acc, 0.55f, 0.65f * k);
                g3h_draw_text_font(c->fg_tmp, W, H, pill_x + 4.5f * k, 20.5f * k, mtag, 11.5f * k, 1.05f * k, font, acc, 1.0f);

                g3h_draw_text_font(c->fg_tmp, W, H, 118.0f * k, 44.5f * k, db_s, 13.0f * k, 1.15f * k, font, txt_lo, 0.90f);

                g3h_draw_design4_goggles(c->fg_tmp, W, H, 238.0f * k, 6.0f * k, 66.0f * k, mask, is_dual, acc, bcol);
                g3h_draw_text_font(c->fg_tmp, W, H, 314.0f * k, 22.0f * k, bat_s, 26.0f * k, 2.25f * k, font, bcol, 1.0f);

                g3h_bake_shadow(c->fg_tmp, c->main_px, c->sh_a, c->sh_b, W, H);
                c->main_w = W;
                c->main_h = H;
                if (side == G3H_SIDE_LEFT) {
                    c->main_x = p->is_4_3 ? 256 : 52;
                } else {
                    c->main_x = p->is_4_3 ? (1664 - W) : (1868 - W);
                }
                c->main_y = 1044 - H;
            }
            c->last_main  = *p;
            c->main_valid = 1;
        }
    }

    /* ---- Top-Right Stock DJI Pulsing Red REC Indicator ---- */
    if (!p->recording || side == G3H_SIDE_OFF) {
        c->rec_valid = 0;
    } else {
        int need_rec = (!c->rec_valid ||
                        c->last_rec_on     != p->recording   ||
                        c->last_rec_is43   != p->is_4_3      ||
                        c->last_rec_banner != p->show_banner ||
                        c->last_rec_font   != font           ||
                        c->last_rec_sec    != p->dvr_sec);
        if (need_rec) {
            const int W = G3H_REC_W, H = G3H_REC_H;
            memset(c->fg_tmp, 0, (size_t)W * (size_t)H * 4u);

            float dot_a = ((p->dvr_sec & 1u) == 0u) ? 1.0f : 0.35f;
            g3h_draw_circle(c->fg_tmp, W, H, 18.0f, 24.0f, 8.2f, 0xff3b30u, dot_a);

            uint32_t mm = (p->dvr_sec / 60u) % 100u;
            uint32_t ss = p->dvr_sec % 60u;
            char ts[8];
            ts[0] = (char)('0' + (mm / 10u));
            ts[1] = (char)('0' + (mm % 10u));
            ts[2] = ':';
            ts[3] = (char)('0' + (ss / 10u));
            ts[4] = (char)('0' + (ss % 10u));
            ts[5] = '\0';
            g3h_draw_text_font(c->fg_tmp, W, H, 38.0f, 12.0f, ts, 24.0f, 2.15f, font, 0xffffffu, 1.0f);

            g3h_bake_shadow(c->fg_tmp, c->rec_px, c->sh_a, c->sh_b, W, H);
            c->rec_x = p->is_4_3 ? (1660 - W) : (1868 - W);
            c->rec_y = p->show_banner ? 80 : 48;
            c->last_rec_on     = p->recording;
            c->last_rec_is43   = p->is_4_3;
            c->last_rec_banner = p->show_banner;
            c->last_rec_font   = font;
            c->last_rec_sec    = p->dvr_sec;
            c->rec_valid       = 1;
        }
    }
}

/* ---- Single-Pass L1-Cache Row Blend for Zero-Flicker OLED Output ---- */

static inline int g3h_row_hits(const g3h_cache_t *c, int oy0, int oy1)
{
    if (!c) return 0;
    if (c->main_valid && c->main_y < oy1 && (c->main_y + c->main_h) > oy0) return 1;
    if (c->rec_valid  && c->rec_y  < oy1 && (c->rec_y  + G3H_REC_H) > oy0) return 1;
    return 0;
}

static inline void g3h_blend_sprite_row(uint32_t *line_1920, int x0, int x1,
                                        const uint32_t *sprite, int sw, int ox, int sy)
{
    int lx0 = ox > x0 ? ox : x0;
    int lx1 = (ox + sw) < x1 ? (ox + sw) : x1;
    if (lx1 <= lx0) return;
    const uint32_t *srow = sprite + (size_t)sy * (size_t)sw + (size_t)(lx0 - ox);
    uint32_t *dst = line_1920 + lx0;
    int n = lx1 - lx0;
    for (int i = 0; i < n; i++) {
        uint32_t sp = srow[i];
        uint32_t a = sp >> 24;
        if (a == 0u) continue;
        if (a == 255u) { dst[i] = sp; continue; }
        uint32_t bg = dst[i];
        if ((bg >> 24) == 0u) { dst[i] = sp; continue; }   /* over a transparent UI pixel (HYBRID video plane) */
        uint32_t ia = 255u - a;
        uint32_t r = ((sp >> 16) & 0xffu) + ((((bg >> 16) & 0xffu) * ia + 128u) >> 8);
        uint32_t g = ((sp >>  8) & 0xffu) + ((((bg >>  8) & 0xffu) * ia + 128u) >> 8);
        uint32_t b = ( sp        & 0xffu) + ((( bg        & 0xffu) * ia + 128u) >> 8);
        if (r > 255u) r = 255u;
        if (g > 255u) g = 255u;
        if (b > 255u) b = 255u;
        dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
    }
}

static inline void g3h_blend_row_1080p(const g3h_cache_t *c, uint32_t *line_1920,
                                       int oy, int x0, int x1)
{
    if (!c) return;
    if (c->main_valid && oy >= c->main_y && oy < (c->main_y + c->main_h)) {
        g3h_blend_sprite_row(line_1920, x0, x1, c->main_px, c->main_w, c->main_x, oy - c->main_y);
    }
    if (c->rec_valid && oy >= c->rec_y && oy < (c->rec_y + G3H_REC_H)) {
        g3h_blend_sprite_row(line_1920, x0, x1, c->rec_px, G3H_REC_W, c->rec_x, oy - c->rec_y);
    }
}

static inline void g3h_composite_sprite(uint32_t **surfs, int nsurf, const uint32_t *shm_px,
                                        const uint32_t *sprite, int sw, int sh, int ox, int oy,
                                        int bg_is_black)
{
    if (!sprite || nsurf <= 0) return;
    int y0 = oy < 0 ? 0 : oy;
    int y1 = oy + sh; if (y1 > 1080) y1 = 1080;
    int x0 = ox < 0 ? 0 : ox;
    int x1 = ox + sw; if (x1 > 1920) x1 = 1920;

    uint32_t row_buf[G3H_MAX_ROW_W];
    for (int y = y0; y < y1; y++) {
        const uint32_t *srow = sprite + (size_t)(y - oy) * (size_t)sw + (size_t)(x0 - ox);
        const uint32_t *bgrow = (!bg_is_black && shm_px) ? (shm_px + (size_t)(y / 3) * 640u) : NULL;
        int span = x1 - x0;
        if (span > G3H_MAX_ROW_W) span = G3H_MAX_ROW_W;
        for (int dx = 0; dx < span; dx++) {
            uint32_t sp = srow[dx];
            uint32_t a = sp >> 24;
            if (a == 255u) {
                row_buf[dx] = sp;
            } else if (a == 0u) {
                row_buf[dx] = bgrow ? bgrow[(x0 + dx) / 3] : 0xff000000u;
            } else {
                uint32_t bg = bgrow ? bgrow[(x0 + dx) / 3] : 0xff000000u;
                uint32_t ia = 255u - a;
                uint32_t r = ((sp >> 16) & 0xffu) + ((((bg >> 16) & 0xffu) * ia + 128u) >> 8);
                uint32_t g = ((sp >>  8) & 0xffu) + ((((bg >>  8) & 0xffu) * ia + 128u) >> 8);
                uint32_t b = ( sp        & 0xffu) + ((( bg        & 0xffu) * ia + 128u) >> 8);
                if (r > 255u) r = 255u;
                if (g > 255u) g = 255u;
                if (b > 255u) b = 255u;
                row_buf[dx] = 0xff000000u | (r << 16) | (g << 8) | b;
            }
        }
        for (int i = 0; i < nsurf; i++) {
            memcpy(surfs[i] + (size_t)y * 1920u + (size_t)x0, row_buf, (size_t)span * 4u);
        }
    }
}

/* Blend the HUD in place over output rows [oy0..oy1) of a 1920-wide frame that already
 * holds the final video (presenter-scaled SHM3 frames: no 640x360 source to re-sample). */
static inline void g3h_blend_band_inplace(const g3h_cache_t *c, uint32_t *fb, int oy0, int oy1)
{
    if (!c || !fb) return;
    if (oy0 < 0) oy0 = 0;
    if (oy1 > 1080) oy1 = 1080;
    for (int oy = oy0; oy < oy1; oy++) {
        if (g3h_row_hits(c, oy, oy + 1)) g3h_blend_row_1080p(c, fb + (size_t)oy * 1920u, oy, 0, 1920);
    }
}

static inline void g3h_composite_band(g3h_cache_t *c, uint32_t **surfs, int nsurf,
                                      const uint32_t *shm_px, int band_y0, int band_y1)
{
    int by0 = band_y0 * 3;
    int by1 = band_y1 * 3;
    if (by1 <= by0 || by0 < 0 || by1 > 1080) { by0 = 0; by1 = 1080; }

    if (c->main_valid) {
        int use_side = (c->last_main.is_4_3 &&
                        c->last_main.hud_side != G3H_SIDE_OFF &&
                        c->last_main.hud_layout == G3H_LAY_SIDE_MID);
        if (c->main_y + c->main_h > by0 && c->main_y < by1) {
            g3h_composite_sprite(surfs, nsurf, shm_px, c->main_px,
                                 c->main_w, c->main_h, c->main_x, c->main_y, use_side);
        }
    }
    if (c->rec_valid) {
        if (c->rec_y + G3H_REC_H > by0 && c->rec_y < by1) {
            g3h_composite_sprite(surfs, nsurf, shm_px, c->rec_px,
                                 G3H_REC_W, G3H_REC_H, c->rec_x, c->rec_y, 0);
        }
    }
}

/* Scaled preview blit into an arbitrary menu preview box (used by analog_menu.c!).
 * Uses fixed target_zoom (clamped only if sprite exceeds box) so SMALL/MEDIUM/LARGE/XLARGE
 * visibly grow and shrink right inside the big preview box! */
static inline void g3h_blit_preview_centered(const g3h_cache_t *c, uint32_t *fb, int stride,
                                             int bx, int by, int bw, int bh, float target_zoom)
{
    if (!c || !c->main_valid || c->main_w <= 0 || c->main_h <= 0 || bw <= 8 || bh <= 8) return;
    float zx = (float)(bw - 20) / (float)c->main_w;
    float zy = (float)(bh - 20) / (float)c->main_h;
    float zmax = zx < zy ? zx : zy;
    float z = target_zoom < zmax ? target_zoom : zmax;
    if (z < 0.25f) z = 0.25f;
    int dw = (int)((float)c->main_w * z + 0.5f);
    int dh = (int)((float)c->main_h * z + 0.5f);
    int ox = bx + (bw - dw) / 2;
    int oy = by + (bh - dh) / 2;

    for (int y = 0; y < dh; y++) {
        int dy = oy + y;
        if (dy < 0 || dy >= 1080) continue;
        int sy = (int)((float)y / z);
        if (sy >= c->main_h) sy = c->main_h - 1;
        const uint32_t *srow = c->main_px + (size_t)sy * (size_t)c->main_w;
        uint32_t *drow = fb + (size_t)dy * (size_t)stride;
        for (int x = 0; x < dw; x++) {
            int dx = ox + x;
            if (dx < 0 || dx >= 1920) continue;
            int sx = (int)((float)x / z);
            if (sx >= c->main_w) sx = c->main_w - 1;
            uint32_t sp = srow[sx];
            uint32_t a = sp >> 24;
            if (a == 0u) continue;
            if (a == 255u) { drow[dx] = sp; continue; }
            uint32_t bg = drow[dx];
            uint32_t ia = 255u - a;
            uint32_t r = ((sp >> 16) & 0xffu) + ((((bg >> 16) & 0xffu) * ia + 128u) >> 8);
            uint32_t g = ((sp >>  8) & 0xffu) + ((((bg >>  8) & 0xffu) * ia + 128u) >> 8);
            uint32_t b = ( sp        & 0xffu) + ((( bg        & 0xffu) * ia + 128u) >> 8);
            if (r > 255u) r = 255u;
            if (g > 255u) g = 255u;
            if (b > 255u) b = 255u;
            drow[dx] = 0xff000000u | (r << 16) | (g << 8) | b;
        }
    }
}

#endif /* ODJI_G3_ANALOG_HUD_H */
