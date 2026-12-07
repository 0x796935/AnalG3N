/*
 * mod_sdr_view — Live Full-Screen Analog FPV Video Overlay, Volatile RF Setup/Revert
 * Modal Popup, and Hardware Button Controls for OpenDJI on DJI Goggles 3 & N3.
 *
 * Works alongside mod_analog_menu.so and mod_display_hook.so with ZERO hook
 * collision:
 *   - NEVER overwrites odji_display_hook_set_pre_push (reserved for analog-menu).
 *   - Discovers exact 1920x1080 ARGB8888 dmabuf surfaces via /proc/self/maps.
 *   - Renders a centered modal status popup whenever /tmp/odji-rf-popup.txt exists
 *     ("SETTING UP ANALOG RF..." / "REVERTING TO STOCK DIGITAL RF..." / "RESTORED"),
 *     with pixel-exact background save/restore.
 *   - Blits /tmp/odji-sdr-canvas.bin (640x360 -> exact 3x 1920x1080 full-screen;
 *     4:3 renders 1440x1080 centered, 16:9 fills 1920x1080 edge-to-edge) at 125 Hz
 *     poll cadence when ANALOG mode is active, and restores original stock UI pixels
 *     when cancelling out or returning to DIGITAL.
 *   - Hardware BACK button controls (event0 / event2 / event3):
 *       * Long-press BACK (>1.2 s): open/close ODJI Analog Source menu (analog-on)
 *       * Short-press BACK while watching live Analog video: cancel out & revert
 *         to stock DJI O4 digital RF ("set-mode digital" -> revert popup)
 *
 * License: MIT. Original code for OpenDJI.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <errno.h>
#include <dlfcn.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "../../api.h"

#define SV_FRAME_W      1920
#define SV_FRAME_H      1080
#define SV_FRAME_BYTES  ((size_t)SV_FRAME_W * SV_FRAME_H * 4u)
#define SV_MAX_SURF     8

#define SV_CANVAS_MAGIC 0x5244534fu /* "OSDR" */
#define SV_SHM_MAGIC    0x53484d32u /* "2MHS" */
#define SV_CANVAS_W     640u
#define SV_CANVAS_H     360u

#define SV_POP_W        960
#define SV_POP_H        280
#define SV_POP_X        ((SV_FRAME_W - SV_POP_W) / 2)
#define SV_POP_Y        ((SV_FRAME_H - SV_POP_H) / 2)

#define SV_DIR          "/data/local/tmp/odji"
#define SV_CANVAS_PATH  "/tmp/odji-sdr-canvas.bin"
#define SV_SHM_PATH     "/tmp/odji-sdr-shm.bin"
#define SV_POPUP_PATH   "/tmp/odji-rf-popup.txt"
#define SV_ANALOG_ON    SV_DIR "/analog-on"
#define SV_ANALOG_CMD   SV_DIR "/analog.cmd"
#define SV_DISABLE_FLAG SV_DIR "/sdr-view-off"
#define SV_LOG_PATH     SV_DIR "/sdr-view.log"

typedef struct {
    uint32_t magic;
    uint32_t w;
    uint32_t h;
    uint32_t seq;
    uint32_t mode;        /* 0=digital, 1=analog, 2=scanning */
    uint32_t freq_mhz;
    int32_t  signal_db;
    uint32_t ant_sel;
    uint32_t hsync_score;
    uint32_t reserved[7];
} sv_canvas_hdr_t;

typedef struct {
    uint32_t magic;
    uint32_t w;
    uint32_t h;
    volatile uint32_t seq;
    volatile uint32_t active_idx;
    uint32_t mode;        /* 0=digital, 1=analog, 2=scanning */
    uint32_t freq_mhz;
    int32_t  signal_db;
    uint32_t ant_sel;
    uint32_t hsync_score;
    uint64_t frame_ts_us;
    uint32_t reserved[4];
    uint32_t pixels[2][SV_CANVAS_W * SV_CANVAS_H];
} sv_shm_buf_t;

enum {
    SV_POP_SETUP  = 0,
    SV_POP_REVERT = 1,
    SV_POP_DONE   = 2,
    SV_POP_ERROR  = 3
};

typedef struct {
    int  active;
    int  kind;
    int  pct;
    char line1[96];
    char line2[96];
} sv_popup_t;

/* ---- Minimal self-contained 5x7 uppercase/digit/symbol font ---- */
static uint8_t sv_font5x7_row(char c, int r)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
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
    if (r < 0 || r >= 7) return 0;
    if (c >= '0' && c <= '9') return DIG[c - '0'][r];
    if (c >= 'A' && c <= 'Z') return LET[c - 'A'][r];
    switch (c) {
    case '-': return (r == 3) ? 0x0e : 0;
    case ':': return (r == 2 || r == 5) ? 0x04 : 0;
    case '.': return (r == 6) ? 0x04 : 0;
    case '/': {
        static const uint8_t sl[7] = {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
        return sl[r];
    }
    case '|': return 0x04;
    case '(': return (r == 0 || r == 6) ? 0x04 : ((r == 1 || r == 5) ? 0x08 : 0x10);
    case ')': return (r == 0 || r == 6) ? 0x04 : ((r == 1 || r == 5) ? 0x02 : 0x01);
    case '!': return (r == 5) ? 0 : ((r == 6) ? 0x04 : 0x04);
    case '%':
        if (r == 0 || r == 1) return 0x19;
        if (r == 2) return 0x02;
        if (r == 3) return 0x04;
        if (r == 4) return 0x08;
        return 0x13;
    default: return 0;
    }
}

static void sv_fill_rect(uint32_t *fb, int dst_w, int dst_h,
                         int x, int y, int w, int h, uint32_t col)
{
    if (!fb || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > dst_w ? dst_w : x + w;
    int y1 = y + h > dst_h ? dst_h : y + h;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = fb + (size_t)py * (size_t)dst_w;
        for (int px = x0; px < x1; px++) row[px] = col;
    }
}

static void sv_blend_rect(uint32_t *fb, int dst_w, int dst_h,
                          int x, int y, int w, int h, uint32_t rgb, int alpha)
{
    if (!fb || w <= 0 || h <= 0) return;
    if (alpha >= 255) { sv_fill_rect(fb, dst_w, dst_h, x, y, w, h, 0xff000000u | rgb); return; }
    if (alpha <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > dst_w ? dst_w : x + w;
    int y1 = y + h > dst_h ? dst_h : y + h;
    uint32_t a  = (uint32_t)alpha;
    uint32_t ia = 256u - a;
    uint32_t s_rb = (rgb & 0x00ff00ffu) * a;
    uint32_t s_g  = (rgb & 0x0000ff00u) * a;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = fb + (size_t)py * (size_t)dst_w;
        for (int px = x0; px < x1; px++) {
            uint32_t d = row[px];
            uint32_t rb = ((s_rb + (d & 0x00ff00ffu) * ia) >> 8) & 0x00ff00ffu;
            uint32_t g  = ((s_g  + (d & 0x0000ff00u) * ia) >> 8) & 0x0000ff00u;
            row[px] = 0xff000000u | rb | g;
        }
    }
}

static void sv_draw_text(uint32_t *fb, int dst_w, int dst_h,
                         int x, int y, const char *s, int scale, uint32_t col, int max_x)
{
    if (!fb || !s || scale <= 0) return;
    while (*s && x + 5 * scale <= max_x) {
        for (int r = 0; r < 7; r++) {
            uint8_t bits = sv_font5x7_row(*s, r);
            if (!bits) continue;
            for (int c = 0; c < 5; c++) {
                if (bits & (0x10u >> c)) {
                    sv_fill_rect(fb, dst_w, dst_h,
                                 x + c * scale, y + r * scale,
                                 scale, scale, col);
                }
            }
        }
        x += 6 * scale;
        s++;
    }
}

/* Parse "STATE|PCT|LINE1|LINE2" popup descriptor (exported for host unit testing). */
int sv_parse_popup(const char *text, sv_popup_t *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!text || !text[0]) return 0;

    const char *p1 = strchr(text, '|');
    if (!p1) return 0;
    const char *p2 = strchr(p1 + 1, '|');
    if (!p2) return 0;
    const char *p3 = strchr(p2 + 1, '|');

    size_t st_len = (size_t)(p1 - text);
    if (st_len == 5 && strncmp(text, "SETUP", 5) == 0)       out->kind = SV_POP_SETUP;
    else if (st_len == 6 && strncmp(text, "REVERT", 6) == 0) out->kind = SV_POP_REVERT;
    else if (st_len == 4 && strncmp(text, "DONE", 4) == 0)   out->kind = SV_POP_DONE;
    else if (st_len == 5 && strncmp(text, "ERROR", 5) == 0)  out->kind = SV_POP_ERROR;
    else return 0;

    int pct = atoi(p1 + 1);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    out->pct = pct;

    const char *l1_start = p2 + 1;
    const char *l1_end = p3 ? p3 : (l1_start + strlen(l1_start));
    while (l1_end > l1_start && (l1_end[-1] == '\n' || l1_end[-1] == '\r')) l1_end--;
    size_t l1_len = (size_t)(l1_end - l1_start);
    if (l1_len >= sizeof(out->line1)) l1_len = sizeof(out->line1) - 1;
    memcpy(out->line1, l1_start, l1_len);
    out->line1[l1_len] = '\0';

    if (p3) {
        const char *l2_start = p3 + 1;
        const char *l2_end = l2_start + strlen(l2_start);
        while (l2_end > l2_start && (l2_end[-1] == '\n' || l2_end[-1] == '\r')) l2_end--;
        size_t l2_len = (size_t)(l2_end - l2_start);
        if (l2_len >= sizeof(out->line2)) l2_len = sizeof(out->line2) - 1;
        memcpy(out->line2, l2_start, l2_len);
        out->line2[l2_len] = '\0';
    }

    out->active = 1;
    return 1;
}

/* Draw centered modal setup/revert popup card on 1920x1080 ARGB surface (exported for testing). */
void sv_draw_popup(uint32_t *dst_fb, int dst_w, int dst_h, const sv_popup_t *pop)
{
    if (!dst_fb || !pop || !pop->active) return;
    if (dst_w < SV_POP_W || dst_h < SV_POP_H) return;

    int x = (dst_w - SV_POP_W) / 2;
    int y = (dst_h - SV_POP_H) / 2;
    int w = SV_POP_W;
    int h = SV_POP_H;

    uint32_t accent = 0xff2fd3c8u; /* SETUP: cyan */
    const char *badge = "VOLATILE RAM";
    const char *footer = "100% VOLATILE RAM - CANCEL OR REBOOT RESTORES STOCK O4";
    if (pop->kind == SV_POP_REVERT) {
        accent = 0xffffb830u; /* REVERT: amber */
        badge  = "HW RESET";
        footer = "WIPING VOLATILE RF RAM - RESTORING STOCK DJI O4 DIGITAL";
    } else if (pop->kind == SV_POP_DONE) {
        accent = 0xffb6ff3bu; /* DONE: lime */
        badge  = "COMPLETE";
    } else if (pop->kind == SV_POP_ERROR) {
        accent = 0xffff5252u; /* ERROR: coral red */
        badge  = "AUTO REVERT";
        footer = "REBOOTING GOGGLES ALWAYS RESTORES STOCK DJI O4";
    }

    /* Dark slate modal card + subtle header bar */
    sv_blend_rect(dst_fb, dst_w, dst_h, x, y, w, h, 0x0a1622u, 238);
    sv_fill_rect(dst_fb, dst_w, dst_h, x, y, w, 48, 0xff102436u);

    /* 3 px crisp outer border + 6 px left accent stripe */
    sv_fill_rect(dst_fb, dst_w, dst_h, x, y, w, 3, accent);
    sv_fill_rect(dst_fb, dst_w, dst_h, x, y + h - 3, w, 3, accent);
    sv_fill_rect(dst_fb, dst_w, dst_h, x, y, 6, h, accent);
    sv_fill_rect(dst_fb, dst_w, dst_h, x + w - 3, y, 3, h, accent);
    sv_fill_rect(dst_fb, dst_w, dst_h, x + 6, y + 48, w - 9, 1, 0xff1f3b52u);

    /* Header title & right badge */
    sv_draw_text(dst_fb, dst_w, dst_h, x + 28, y + 17, "ODJI ANALOG SOURCE", 2, accent, x + w - 220);
    int badge_w = (int)strlen(badge) * 12;
    sv_draw_text(dst_fb, dst_w, dst_h, x + w - 28 - badge_w, y + 17, badge, 2, 0xff8ec5e8u, x + w - 12);

    /* Main headline (scale 3) + detail subtitle (scale 2) */
    sv_draw_text(dst_fb, dst_w, dst_h, x + 36, y + 74, pop->line1, 3, 0xffe8f7ffu, x + w - 36);
    if (pop->line2[0]) {
        sv_draw_text(dst_fb, dst_w, dst_h, x + 36, y + 124, pop->line2, 2, 0xff8ec5e8u, x + w - 36);
    }

    /* Progress bar + percentage readout */
    int bx = x + 36;
    int by = y + 170;
    int bw = w - 144;
    int bh = 24;
    sv_fill_rect(dst_fb, dst_w, dst_h, bx, by, bw, bh, 0xff142838u);
    sv_fill_rect(dst_fb, dst_w, dst_h, bx, by, bw, 1, 0xff284862u);
    sv_fill_rect(dst_fb, dst_w, dst_h, bx, by + bh - 1, bw, 1, 0xff284862u);
    int fill_w = ((bw - 4) * pop->pct) / 100;
    if (fill_w > 0) {
        sv_fill_rect(dst_fb, dst_w, dst_h, bx + 2, by + 2, fill_w, bh - 4, accent);
    }
    char pct_txt[16];
    snprintf(pct_txt, sizeof(pct_txt), "%3d%%", pop->pct);
    sv_draw_text(dst_fb, dst_w, dst_h, bx + bw + 18, by + 5, pct_txt, 2, 0xffe8f7ffu, x + w - 12);

    /* Footer volatile-RAM / reboot assurance */
    sv_fill_rect(dst_fb, dst_w, dst_h, x + 24, y + h - 50, w - 48, 1, 0xff1c3346u);
    sv_draw_text(dst_fb, dst_w, dst_h, x + 36, y + h - 34, footer, 2, 0xff7c93a3u, x + w - 24);
}

/* Pure 2x centered upscale blit (640x360 -> 1280x720 at x=320, y=180) into 1920x1080 ARGB.
 * Kept exported for backward compatibility and host unit tests. */
void sv_blit_2x_centered(uint32_t *dst_fb, int dst_w, int dst_h,
                         const uint32_t *src_px, int src_w, int src_h)
{
    if (!dst_fb || !src_px || dst_w < src_w * 2 || dst_h < src_h * 2) return;
    int ox = (dst_w - src_w * 2) / 2;
    int oy = (dst_h - src_h * 2) / 2;
    uint32_t border = 0xff2fd3c8u;
    if (ox >= 2 && oy >= 2) {
        for (int x = ox - 2; x < ox + src_w * 2 + 2; x++) {
            dst_fb[(oy - 2) * dst_w + x] = border;
            dst_fb[(oy - 1) * dst_w + x] = border;
            dst_fb[(oy + src_h * 2) * dst_w + x] = border;
            dst_fb[(oy + src_h * 2 + 1) * dst_w + x] = border;
        }
        for (int y = oy; y < oy + src_h * 2; y++) {
            dst_fb[y * dst_w + (ox - 2)] = border;
            dst_fb[y * dst_w + (ox - 1)] = border;
            dst_fb[y * dst_w + (ox + src_w * 2)] = border;
            dst_fb[y * dst_w + (ox + src_w * 2 + 1)] = border;
        }
    }
    for (int y = 0; y < src_h; y++) {
        const uint32_t *srow = src_px + (size_t)y * (size_t)src_w;
        uint32_t *d0 = dst_fb + (size_t)(oy + y * 2) * (size_t)dst_w + ox;
        uint32_t *d1 = d0 + dst_w;
        for (int x = 0; x < src_w; x++) {
            uint32_t p = srow[x];
            d0[x * 2]     = p;
            d0[x * 2 + 1] = p;
            d1[x * 2]     = p;
            d1[x * 2 + 1] = p;
        }
    }
}

/* Exact 3x integer full-screen upscale (640x360 -> 1920x1080) into cached RAM.
 * Uses ARM64 NEON vst3q_u32 (4 src px -> 12 dst px per store!) + memcpy for d1/d2. */
void sv_blit_3x_fullscreen(uint32_t *dst_fb, int dst_w, int dst_h,
                           const uint32_t *src_px, int src_w, int src_h)
{
    if (!dst_fb || !src_px || dst_w < src_w * 3 || dst_h < src_h * 3) return;
    int ox = (dst_w - src_w * 3) / 2;
    int oy = (dst_h - src_h * 3) / 2;
    size_t row_bytes = (size_t)src_w * 3u * sizeof(uint32_t);
    for (int y = 0; y < src_h; y++) {
        const uint32_t *srow = src_px + (size_t)y * (size_t)src_w;
        uint32_t *d0 = dst_fb + (size_t)(oy + y * 3) * (size_t)dst_w + ox;
        uint32_t *d1 = d0 + dst_w;
        uint32_t *d2 = d1 + dst_w;
        uint32_t *out = d0;
        int x = 0;
#ifdef __ARM_NEON
        for (; x + 4 <= src_w; x += 4) {
            uint32x4_t v = vld1q_u32(srow + x);
            uint32x4x3_t v3 = {{ v, v, v }};
            vst3q_u32(out, v3);
            out += 12;
        }
#endif
        for (; x < src_w; x++) {
            uint32_t p = srow[x];
            out[0] = p;
            out[1] = p;
            out[2] = p;
            out += 3;
        }
        memcpy(d1, d0, row_bytes);
        memcpy(d2, d0, row_bytes);
    }
}

int sv_validate_canvas(const sv_canvas_hdr_t *h, size_t file_size)
{
    if (!h || h->magic != SV_CANVAS_MAGIC) return 0;
    if (h->w != SV_CANVAS_W || h->h != SV_CANVAS_H) return 0;
    size_t need = sizeof(*h) + (size_t)h->w * (size_t)h->h * 4u;
    return file_size >= need ? 1 : 0;
}

#ifndef ODJI_SDR_VIEW_TEST

static volatile int g_run = 0;
static pthread_t g_worker;
static uint32_t *g_surfs[SV_MAX_SURF];
static uint32_t *g_pop_bak[SV_MAX_SURF];
static uint32_t *g_vid_bak[SV_MAX_SURF];
static int g_pop_have[SV_MAX_SURF];
static int g_vid_have[SV_MAX_SURF];
static int g_nsurf = 0;
static int (*g_repush)(void) = NULL;
static void (*g_set_sdr_pre_push)(void (*)(void)) = NULL;
static unsigned long (*g_menu_ver)(void) = NULL;
static int (*g_menu_composite)(uint32_t *fb, int stride) = NULL;
static int (*g_menu_composite_rect)(uint32_t *fb, int stride, int *rx, int *ry, int *rw, int *rh) = NULL;

/* Cached RAM backbuffer (1920x1080 ARGB8888): ALL video upscaling and menu
 * alpha-blending happens here in L2/L3-cached RAM (ZERO DMA-BUF reads!),
 * followed by a single sequential write-only streaming memcpy to DMA-BUF. */
static uint32_t *g_framebuf = NULL;
static uint32_t *g_popup_fb = NULL;
static volatile int g_framebuf_ready = 0;
static volatile int g_popup_ready = 0;
static pthread_mutex_t g_fb_mtx = PTHREAD_MUTEX_INITIALIZER;
static const sv_shm_buf_t *g_shm = NULL;
static long g_shm_last_stat_ms = 0;

static void sv_log(const char *fmt, ...);

static long sv_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

/* Called synchronously by mod_display_hook right before dji_glasses pushes any
 * stock UI frame (~2.5 Hz). Overwrites the dmabuf with our already-composited
 * cached frame so stock DJI UI ticks NEVER flash over live Analog video or popups! */
/* Ultra-low-latency direct L1-row NEON 3x upscaler straight into DMA-BUF surfaces
 * (ZERO 8.29 MB g_framebuf round-trip when menu is closed!). Detects 4:3 black pillarboxes
 * (rows 16..359, x<80 & x>=560 == 0xff000000) to skip 25% of DMA-BUF writes after first clear! */
static void sv_blit_3x_direct_surfs(uint32_t **surfs, int nsurf, const uint32_t *src_px,
                                    int *io_pillar_cleared)
{
    uint32_t row_buf[SV_FRAME_W] __attribute__((aligned(64)));
    /* Check if active video region is 4:3 pillarboxed (both sides pure black on mid-frame) */
    int is_4_3 = (src_px[180u * SV_CANVAS_W + 0u]   == 0xff000000u &&
                  src_px[180u * SV_CANVAS_W + 79u]  == 0xff000000u &&
                  src_px[180u * SV_CANVAS_W + 560u] == 0xff000000u &&
                  src_px[180u * SV_CANVAS_W + 639u] == 0xff000000u);
    int full_clear_bars = (is_4_3 && !(*io_pillar_cleared));
    if (!is_4_3) *io_pillar_cleared = 0;

    for (int y = 0; y < (int)SV_CANVAS_H; y++) {
        const uint32_t *srow = src_px + (size_t)y * (size_t)SV_CANVAS_W;
        int sx0 = (is_4_3 && !full_clear_bars && y >= 16) ? 80 : 0;
        int sx1 = (is_4_3 && !full_clear_bars && y >= 16) ? 560 : (int)SV_CANVAS_W;
        uint32_t *out = row_buf + sx0 * 3;
        int x = sx0;
#ifdef __ARM_NEON
        for (; x + 4 <= sx1; x += 4) {
            uint32x4_t v = vld1q_u32(srow + x);
            uint32x4x3_t v3 = {{ v, v, v }};
            vst3q_u32(out, v3);
            out += 12;
        }
#endif
        for (; x < sx1; x++) {
            uint32_t p = srow[x];
            out[0] = p; out[1] = p; out[2] = p;
            out += 3;
        }
        size_t dx0 = (size_t)(sx0 * 3);
        size_t span_bytes = (size_t)((sx1 - sx0) * 3) * sizeof(uint32_t);
        const uint32_t *src_span = row_buf + dx0;
        for (int i = 0; i < nsurf; i++) {
            uint32_t *d0 = surfs[i] + (size_t)(y * 3) * (size_t)SV_FRAME_W + dx0;
            memcpy(d0, src_span, span_bytes);
            memcpy(d0 + SV_FRAME_W, src_span, span_bytes);
            memcpy(d0 + SV_FRAME_W * 2, src_span, span_bytes);
        }
    }
    if (is_4_3) *io_pillar_cleared = 1;
}

static void sv_pre_push(void)
{
    if (g_nsurf <= 0) return;
    if (g_framebuf_ready) {
        if (pthread_mutex_trylock(&g_fb_mtx) == 0) {
            if (g_framebuf_ready) {
                if (g_shm && g_shm->magic == SV_SHM_MAGIC &&
                    (g_shm->mode == 1u || g_shm->mode == 2u) &&
                    (!g_menu_ver || g_menu_ver() == 0UL)) {
                    int dummy = 0;
                    uint32_t idx = __atomic_load_n(&g_shm->active_idx, __ATOMIC_ACQUIRE) & 1u;
                    sv_blit_3x_direct_surfs(g_surfs, g_nsurf, g_shm->pixels[idx], &dummy);
                } else if (g_framebuf) {
                    for (int i = 0; i < g_nsurf; i++) {
                        memcpy(g_surfs[i], g_framebuf, SV_FRAME_BYTES);
                    }
                }
            }
            pthread_mutex_unlock(&g_fb_mtx);
        }
        return;
    }
    if (g_popup_ready && g_popup_fb) {
        if (pthread_mutex_trylock(&g_fb_mtx) == 0) {
            if (g_popup_ready && g_popup_fb) {
                size_t row_bytes = (size_t)SV_POP_W * 4u;
                for (int i = 0; i < g_nsurf; i++) {
                    for (int y = 0; y < SV_POP_H; y++) {
                        memcpy(g_surfs[i] + (size_t)(SV_POP_Y + y) * (size_t)SV_FRAME_W + SV_POP_X,
                               g_popup_fb + (size_t)y * (size_t)SV_POP_W,
                               row_bytes);
                    }
                }
            }
            pthread_mutex_unlock(&g_fb_mtx);
        }
    }
}

static void sv_resolve_menu_api(void)
{
    if (g_menu_ver && g_menu_composite) return;
    void *h = dlopen("/vendor/odji/mods/mod_analog_menu.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) h = dlopen("/data/local/tmp/odji/mods/mod_analog_menu.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) h = dlopen("mod_analog_menu.so", RTLD_NOW | RTLD_NOLOAD);
    if (h) {
        g_menu_ver = (unsigned long (*)(void))dlsym(h, "odji_analog_menu_version");
        g_menu_composite = (int (*)(uint32_t *, int))dlsym(h, "odji_analog_menu_composite");
        g_menu_composite_rect = (int (*)(uint32_t *, int, int *, int *, int *, int *))dlsym(h, "odji_analog_menu_composite_rect");
    }
    if (!g_menu_ver)
        g_menu_ver = (unsigned long (*)(void))dlsym(RTLD_DEFAULT, "odji_analog_menu_version");
    if (!g_menu_composite)
        g_menu_composite = (int (*)(uint32_t *, int))dlsym(RTLD_DEFAULT, "odji_analog_menu_composite");
    if (!g_menu_composite_rect)
        g_menu_composite_rect = (int (*)(uint32_t *, int, int *, int *, int *, int *))dlsym(RTLD_DEFAULT, "odji_analog_menu_composite_rect");
    if (g_menu_ver && g_menu_composite) {
        sv_log("resolved analog-menu live composite API (%p, %p)",
               (void *)g_menu_ver, (void *)g_menu_composite);
    }
}

static struct {
    sv_canvas_hdr_t hdr;
    uint32_t pixels[SV_CANVAS_W * SV_CANVAS_H];
} g_canvas;

static void sv_unmap_shm(void)
{
    if (g_shm) {
        munmap((void *)g_shm, sizeof(sv_shm_buf_t));
        g_shm = NULL;
    }
}

static long sv_now_ms(void);
static int sv_file_exists(const char *p);
static int sv_read_canvas(uint32_t last_seq, int *seq_changed);

/* Zero-copy lock-free mmap() reader for /tmp/odji-sdr-shm.bin (10 ns atomic load, 0 I/O!) */
static const uint32_t *sv_poll_video(uint32_t last_seq, uint32_t *out_seq,
                                     uint64_t *out_ts_us, int *seq_changed)
{
    if (seq_changed) *seq_changed = 0;
    if (out_ts_us) *out_ts_us = 0ULL;
    long now = sv_now_ms();

    if (!g_shm) {
        int fd = open(SV_SHM_PATH, O_RDONLY);
        if (fd >= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0 && (size_t)st.st_size >= sizeof(sv_shm_buf_t)) {
                void *m = mmap(NULL, sizeof(sv_shm_buf_t), PROT_READ, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    g_shm = (const sv_shm_buf_t *)m;
                    g_shm_last_stat_ms = now;
                    sv_log("mapped zero-copy SHM %s (%zu B)", SV_SHM_PATH, sizeof(sv_shm_buf_t));
                }
            }
            close(fd);
        }
    }

    if (g_shm) {
        if (now - g_shm_last_stat_ms >= 250L) {
            g_shm_last_stat_ms = now;
            if (!sv_file_exists(SV_SHM_PATH)) {
                sv_unmap_shm();
                return NULL;
            }
        }
        uint32_t seq = __atomic_load_n(&g_shm->seq, __ATOMIC_ACQUIRE);
        if (g_shm->magic != SV_SHM_MAGIC || g_shm->w != SV_CANVAS_W || g_shm->h != SV_CANVAS_H ||
            (g_shm->mode != 1u && g_shm->mode != 2u)) {
            sv_unmap_shm();
            return NULL;
        }
        uint32_t idx = __atomic_load_n(&g_shm->active_idx, __ATOMIC_ACQUIRE) & 1u;
        if (out_seq) *out_seq = seq;
        if (out_ts_us) *out_ts_us = g_shm->frame_ts_us;
        if (seq != last_seq && seq != 0u) {
            if (seq_changed) *seq_changed = 1;
        }
        return g_shm->pixels[idx];
    }

    /* Fallback for legacy full canvas file */
    if (sv_read_canvas(last_seq, seq_changed) == 0 &&
        (g_canvas.hdr.mode == 1u || g_canvas.hdr.mode == 2u)) {
        if (out_seq) *out_seq = g_canvas.hdr.seq;
        return g_canvas.pixels;
    }
    return NULL;
}

static void sv_log(const char *fmt, ...)
{
    FILE *f = fopen(SV_LOG_PATH, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "[sdr-view] ");
    vfprintf(f, fmt, ap);
    fputc('\n', f);
    va_end(ap);
    fclose(f);
}

static long sv_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int sv_file_exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

static void sv_append_cmd(const char *cmd)
{
    FILE *f = fopen(SV_ANALOG_CMD, "a");
    if (!f) return;
    fprintf(f, "%s\n", cmd);
    fclose(f);
}

/* Discover exact 1920x1080 rw-s dmabuf mappings (matches analog-menu v0.3.0 safety rule) */
static int sv_find_surfaces(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    g_nsurf = 0;
    char line[512];
    while (fgets(line, sizeof line, f) && g_nsurf < SV_MAX_SURF) {
        if (!strstr(line, "dmabuf") && !strstr(line, "ion") && !strstr(line, "gralloc"))
            continue;
        unsigned long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) != 3) continue;
        if (perms[0] != 'r' || perms[1] != 'w') continue;
        size_t sz = (size_t)(hi - lo);
        if (sz != SV_FRAME_BYTES) continue; /* exact 1920x1080x4 only! */
        g_surfs[g_nsurf++] = (uint32_t *)(uintptr_t)lo;
    }
    fclose(f);
    return g_nsurf;
}

static void sv_save_popup_bg(void)
{
    size_t row_bytes = (size_t)SV_POP_W * 4u;
    for (int i = 0; i < g_nsurf; i++) {
        if (!g_pop_bak[i]) {
            g_pop_bak[i] = (uint32_t *)malloc((size_t)SV_POP_W * (size_t)SV_POP_H * 4u);
        }
        if (!g_pop_bak[i]) continue;
        for (int y = 0; y < SV_POP_H; y++) {
            memcpy(g_pop_bak[i] + (size_t)y * (size_t)SV_POP_W,
                   g_surfs[i] + (size_t)(SV_POP_Y + y) * (size_t)SV_FRAME_W + SV_POP_X,
                   row_bytes);
        }
        g_pop_have[i] = 1;
    }
}

static void sv_restore_popup_bg(void)
{
    size_t row_bytes = (size_t)SV_POP_W * 4u;
    int any = 0;
    for (int i = 0; i < g_nsurf; i++) {
        if (!g_pop_have[i] || !g_pop_bak[i]) continue;
        for (int y = 0; y < SV_POP_H; y++) {
            memcpy(g_surfs[i] + (size_t)(SV_POP_Y + y) * (size_t)SV_FRAME_W + SV_POP_X,
                   g_pop_bak[i] + (size_t)y * (size_t)SV_POP_W,
                   row_bytes);
        }
        g_pop_have[i] = 0;
        any = 1;
    }
    if (any && g_repush) g_repush();
}

static void sv_save_video_bg(void)
{
    for (int i = 0; i < g_nsurf; i++) {
        if (!g_vid_bak[i]) {
            g_vid_bak[i] = (uint32_t *)malloc(SV_FRAME_BYTES);
        }
        if (!g_vid_bak[i]) continue;
        memcpy(g_vid_bak[i], g_surfs[i], SV_FRAME_BYTES);
        g_vid_have[i] = 1;
    }
}

static void sv_restore_video_bg(void)
{
    int any = 0;
    for (int i = 0; i < g_nsurf; i++) {
        if (!g_vid_have[i] || !g_vid_bak[i]) continue;
        memcpy(g_surfs[i], g_vid_bak[i], SV_FRAME_BYTES);
        g_vid_have[i] = 0;
        any = 1;
    }
    if (any && g_repush) g_repush();
}

static void sv_free_backups(void)
{
    for (int i = 0; i < SV_MAX_SURF; i++) {
        free(g_pop_bak[i]); g_pop_bak[i] = NULL; g_pop_have[i] = 0;
        free(g_vid_bak[i]); g_vid_bak[i] = NULL; g_vid_have[i] = 0;
    }
}

static int sv_read_popup(sv_popup_t *out)
{
    memset(out, 0, sizeof(*out));
    int fd = open(SV_POPUP_PATH, O_RDONLY);
    if (fd < 0) return 0;
    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return sv_parse_popup(buf, out);
}

/* Header-first canvas read: reads ONLY 64 bytes when seq is unchanged
 * (eliminating 307 MB/s of unnecessary tmpfs polling reads). */
static int sv_read_canvas(uint32_t last_seq, int *seq_changed)
{
    if (seq_changed) *seq_changed = 0;
    int fd = open(SV_CANVAS_PATH, O_RDONLY);
    if (fd < 0) return -1;
    sv_canvas_hdr_t hdr;
    ssize_t hn = read(fd, &hdr, sizeof(hdr));
    if (hn != (ssize_t)sizeof(hdr) ||
        hdr.magic != SV_CANVAS_MAGIC ||
        hdr.w != SV_CANVAS_W || hdr.h != SV_CANVAS_H) {
        close(fd);
        return -1;
    }
    if (last_seq != 0u && hdr.seq == last_seq && g_canvas.hdr.seq == last_seq) {
        g_canvas.hdr = hdr;
        close(fd);
        return 0;
    }
    size_t need = sizeof(g_canvas.pixels);
    size_t got = 0;
    uint8_t *dst = (uint8_t *)g_canvas.pixels;
    while (got < need) {
        ssize_t n = read(fd, dst + got, need - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got < need) return -1;
    g_canvas.hdr = hdr;
    if (seq_changed) *seq_changed = 1;
    return 0;
}

/* Minimal raw Linux input_event struct for BACK button handling */
struct sv_input_event {
    long tv_sec;
    long tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

static const char *const SV_EV_PATHS[3] = {
    "/dev/input/event0", /* gpio_keys (ENTER, BACK) */
    "/dev/input/event2", /* ext_key (created ~4s after dji_glasses boot) */
    "/dev/input/event3"  /* omc_keys (5D joystick UP/DOWN/LEFT/RIGHT, created ~7s after boot!) */
};

static void sv_ensure_evfds(int *fds, int nfds)
{
    for (int i = 0; i < nfds; i++) {
        if (fds[i] >= 0) continue;
        int fd = open(SV_EV_PATHS[i], O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            fds[i] = fd;
            sv_log("opened %s (fd=%d)", SV_EV_PATHS[i], fd);
        }
    }
}

static void sv_poll_buttons(int *fds, int nfds,
                            long *back_down_ms, int *back_trig, int *back_in_menu,
                            long *up_down_ms, int *up_trig,
                            int video_active, int popup_active,
                            int menu_open, long menu_closed_ms)
{
    long now = sv_now_ms();
    for (int i = 0; i < nfds; i++) {
        if (fds[i] < 0) continue;
        struct sv_input_event ev;
        for (;;) {
            ssize_t n = read(fds[i], &ev, sizeof(ev));
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
                /* uinput device disconnected / recreated -> close so sv_ensure_evfds reopens */
                sv_log("closing %s after read errno=%d", SV_EV_PATHS[i], errno);
                close(fds[i]);
                fds[i] = -1;
                break;
            }
            if (n != (ssize_t)sizeof(ev)) break;
            if (ev.type != 1u) continue; /* EV_KEY */
            /* Verified on Goggles 3 hardware: physical 5D stick UP emits Linux code 108 */
            if (ev.code == 108u) {
                if (ev.value == 1) {
                    *up_down_ms = now;
                    *up_trig = 0;
                } else if (ev.value == 0) {
                    *up_down_ms = 0;
                    *up_trig = 0;
                }
            }
            /* Goggles 3 / N3 BACK button reports KEY_ESC (1) or KEY_BACK (158) */
            if (ev.code == 1u || ev.code == 158u) {
                if (ev.value == 1) {
                    *back_down_ms = now;
                    *back_trig = 0;
                    /* Remember if the menu was open AT PRESS TIME so releasing BACK
                     * right after analog-menu unlinked analog-on NEVER exits Analog mode! */
                    *back_in_menu = (menu_open || sv_file_exists(SV_ANALOG_ON)) ? 1 : 0;
                } else if (ev.value == 0) {
                    long held = (*back_down_ms > 0) ? (now - *back_down_ms) : 0;
                    int cooled_down = (menu_closed_ms == 0L) || ((now - menu_closed_ms) >= 450L);
                    /* Short-press BACK ONLY exits Analog mode when pressed while watching
                     * unobstructed live Analog video (menu closed before AND after press). */
                    if (!*back_trig && !*back_in_menu && cooled_down &&
                        held > 20L && held < 800L &&
                        video_active && !popup_active && !menu_open && !sv_file_exists(SV_ANALOG_ON)) {
                        sv_append_cmd("set-mode digital");
                        sv_log("short-press BACK in live analog view -> set-mode digital (revert RF)");
                    }
                    *back_down_ms = 0;
                    *back_trig = 0;
                    *back_in_menu = 0;
                }
            }
        }
    }
    /* Hold physical Stick UP (>= 600 ms) opens Analog Menu when menu is closed & no popup is running */
    if (*up_down_ms > 0 && !*up_trig && (now - *up_down_ms) >= 600L) {
        *up_trig = 1;
        if (!popup_active && !sv_file_exists(SV_ANALOG_ON)) {
            int fd = open(SV_ANALOG_ON, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd >= 0) close(fd);
            sv_log("hold Stick UP (600 ms) -> opened analog-on (video_active=%d)", video_active);
        }
    }
    /* Secondary fallback: hold BACK (>= 1200 ms) toggles analog-on */
    if (*back_down_ms > 0 && !*back_trig && (now - *back_down_ms) >= 1200L) {
        *back_trig = 1;
        if (sv_file_exists(SV_ANALOG_ON)) {
            unlink(SV_ANALOG_ON);
            sv_log("long-press BACK -> closed analog-on");
        } else if (!popup_active) {
            int fd = open(SV_ANALOG_ON, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd >= 0) close(fd);
            sv_log("long-press BACK -> opened analog-on");
        }
    }
}

/* Fast partial 3x upscale for row band [dst_y0, dst_y1) when only menu UI changed */
static void sv_blit_3x_rows(uint32_t *dst_fb, const uint32_t *src_px, int dst_y0, int dst_y1)
{
    int sy0 = dst_y0 / 3;
    int sy1 = (dst_y1 + 2) / 3;
    if (sy0 < 0) sy0 = 0;
    if (sy1 > (int)SV_CANVAS_H) sy1 = (int)SV_CANVAS_H;
    size_t row_bytes = (size_t)SV_FRAME_W * sizeof(uint32_t);
    for (int y = sy0; y < sy1; y++) {
        const uint32_t *srow = src_px + (size_t)y * (size_t)SV_CANVAS_W;
        uint32_t *d0 = dst_fb + (size_t)(y * 3) * (size_t)SV_FRAME_W;
        uint32_t *d1 = d0 + SV_FRAME_W;
        uint32_t *d2 = d1 + SV_FRAME_W;
        uint32_t *out = d0;
        for (int x = 0; x < (int)SV_CANVAS_W; x++) {
            uint32_t p = srow[x];
            out[0] = p; out[1] = p; out[2] = p;
            out += 3;
        }
        memcpy(d1, d0, row_bytes);
        memcpy(d2, d0, row_bytes);
    }
}

static void *sv_worker_main(void *arg)
{
    (void)arg;
    sleep(3); /* allow dji_glasses + display-hook to settle */
    g_repush = (int (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_repush");
    g_set_sdr_pre_push = (void (*)(void (*)(void)))dlsym(RTLD_DEFAULT, "odji_display_hook_set_sdr_pre_push");
    if (g_set_sdr_pre_push) {
        g_set_sdr_pre_push(sv_pre_push);
        sv_log("registered sdr pre-push hook (zero stock-UI flicker)");
    }
    if (posix_memalign((void **)&g_framebuf, 64, SV_FRAME_BYTES) != 0) g_framebuf = NULL;
    if (posix_memalign((void **)&g_popup_fb, 64, (size_t)SV_POP_W * (size_t)SV_POP_H * 4u) != 0) g_popup_fb = NULL;
    sv_resolve_menu_api();
    int ns = sv_find_surfaces();
    sv_log("online: surfaces=%d repush=%p framebuf=%p", ns, (void *)g_repush, (void *)g_framebuf);

    int evfds[3] = { -1, -1, -1 };
    long last_ev_scan = 0;
    long back_down = 0;
    int back_trig = 0;
    int back_in_menu = 0;
    long up_down = 0;
    int up_trig = 0;
    uint32_t last_seq = 0;
    unsigned long last_menu_ver = 0;
    int was_menu_open = 0;
    long menu_closed_ms = 0;
    int scan_tick = 0;
    int popup_active = 0;
    int video_active = 0;
    unsigned long perf_frames = 0;
    long perf_sum_up_us = 0, perf_sum_menu_us = 0, perf_sum_dma_us = 0, perf_sum_repush_us = 0;
    long perf_sum_lat_us = 0, perf_lat_cnt = 0;
    long perf_max_tot_us = 0;
    long perf_win_start_us = sv_now_us();
    int prev_my0 = 0, prev_my1 = 0;
    int pillar_cleared = 0;

    while (g_run) {
        long now = sv_now_ms();
        if ((evfds[0] < 0 || evfds[1] < 0 || evfds[2] < 0 || !g_menu_ver || !g_menu_composite) &&
            (now - last_ev_scan >= 300L)) {
            last_ev_scan = now;
            sv_ensure_evfds(evfds, 3);
            sv_resolve_menu_api();
        }
        int menu_open = sv_file_exists(SV_ANALOG_ON);
        if (was_menu_open && !menu_open) {
            menu_closed_ms = now;
        }
        was_menu_open = menu_open;

        sv_poll_buttons(evfds, 3, &back_down, &back_trig, &back_in_menu,
                        &up_down, &up_trig,
                        video_active, popup_active, menu_open, menu_closed_ms);

        if (g_nsurf == 0 && (++scan_tick % 20) == 0) {
            sv_find_surfaces();
        }

        /* 1. Highest priority: volatile RF setup / revert status popup */
        sv_popup_t pop;
        if (g_nsurf > 0 && sv_read_popup(&pop)) {
            if (video_active) {
                g_framebuf_ready = 0;
                sv_restore_video_bg();
                video_active = 0;
                last_seq = 0;
                last_menu_ver = 0;
            }
            if (!popup_active) {
                sv_save_popup_bg();
                popup_active = 1;
            }
            /* Render popup into cached RAM first (zero DMA-BUF reads!), then write-only blit */
            if (g_popup_fb && g_pop_have[0] && g_pop_bak[0]) {
                pthread_mutex_lock(&g_fb_mtx);
                memcpy(g_popup_fb, g_pop_bak[0], (size_t)SV_POP_W * (size_t)SV_POP_H * 4u);
                sv_draw_popup(g_popup_fb, SV_POP_W, SV_POP_H, &pop);
                g_popup_ready = 1;
                size_t row_bytes = (size_t)SV_POP_W * 4u;
                for (int i = 0; i < g_nsurf; i++) {
                    for (int y = 0; y < SV_POP_H; y++) {
                        memcpy(g_surfs[i] + (size_t)(SV_POP_Y + y) * (size_t)SV_FRAME_W + SV_POP_X,
                               g_popup_fb + (size_t)y * (size_t)SV_POP_W,
                               row_bytes);
                    }
                }
                pthread_mutex_unlock(&g_fb_mtx);
            } else {
                for (int i = 0; i < g_nsurf; i++) {
                    sv_draw_popup(g_surfs[i], SV_FRAME_W, SV_FRAME_H, &pop);
                }
            }
            if (g_repush) g_repush();
            usleep(30000); /* 33 Hz smooth progress bar update */
            continue;
        } else if (popup_active) {
            g_popup_ready = 0;
            sv_restore_popup_bg();
            popup_active = 0;
        }

        /* 2. Explicitly disabled -> restore stock surface */
        if (sv_file_exists(SV_DISABLE_FLAG)) {
            if (video_active) {
                g_framebuf_ready = 0;
                sv_restore_video_bg();
                video_active = 0;
                last_seq = 0;
                last_menu_ver = 0;
            }
            usleep(50000);
            continue;
        }

        /* 3. Live full-screen 3x NEON Analog FPV video from zero-copy mmap() SHM
         *    + single-pass cached-RAM composited Top Quick-Drawer / Advanced Menu */
        int seq_changed = 0;
        uint32_t cur_seq = 0;
        uint64_t frame_ts_us = 0ULL;
        const uint32_t *src_px = (g_nsurf > 0 && g_framebuf)
                                     ? sv_poll_video(last_seq, &cur_seq, &frame_ts_us, &seq_changed)
                                     : NULL;
        if (src_px) {
            if (!video_active) {
                sv_save_video_bg();
                video_active = 1;
                last_seq = 0;
                last_menu_ver = 0;
                seq_changed = 1;
                pillar_cleared = 0;
                perf_win_start_us = sv_now_us();
                perf_frames = 0;
            }
            unsigned long cur_menu_ver = g_menu_ver ? g_menu_ver() : 0UL;
            if (seq_changed || cur_menu_ver != last_menu_ver) {
                if (perf_frames == 0UL) perf_win_start_us = sv_now_us();
                last_seq = cur_seq;
                last_menu_ver = cur_menu_ver;

                long t0 = sv_now_us();
                long t1 = t0, t2 = t0, t3 = t0;
                pthread_mutex_lock(&g_fb_mtx);
                if (cur_menu_ver == 0UL && prev_my1 == 0 && seq_changed) {
                    /* FAST PATH (live flying, no menu): zero-intermediate direct L1-row NEON 3x
                     * straight to DMA-BUF (cuts 8.29 MB g_framebuf + 25% 4:3 pillarboxes!) */
                    sv_blit_3x_direct_surfs(g_surfs, g_nsurf, src_px, &pillar_cleared);
                    g_framebuf_ready = 1;
                    t1 = t2 = t3 = sv_now_us();
                } else {
                    pillar_cleared = 0;
                    int dirty_y0 = 0, dirty_y1 = SV_FRAME_H;
                    if (seq_changed || !g_framebuf_ready || prev_my1 == 0) {
                        sv_blit_3x_fullscreen(g_framebuf, SV_FRAME_W, SV_FRAME_H,
                                              src_px, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
                    } else {
                        int ry0 = (prev_my1 > prev_my0) ? prev_my0 : 0;
                        int ry1 = (prev_my1 > prev_my0) ? prev_my1 : SV_FRAME_H;
                        sv_blit_3x_rows(g_framebuf, src_px, ry0, ry1);
                        dirty_y0 = ry0;
                        dirty_y1 = ry1;
                    }
                    t1 = sv_now_us();
                    int mx = 0, my = 0, mw = 0, mh = 0;
                    if (cur_menu_ver != 0UL && g_menu_composite_rect) {
                        if (g_menu_composite_rect(g_framebuf, SV_FRAME_W, &mx, &my, &mw, &mh)) {
                            int my0 = my < 0 ? 0 : my;
                            int my1 = my + mh > SV_FRAME_H ? SV_FRAME_H : my + mh;
                            if (!seq_changed) {
                                if (my0 < dirty_y0 || my1 > dirty_y1) {
                                    int ny0 = my0 < dirty_y0 ? my0 : dirty_y0;
                                    int ny1 = my1 > dirty_y1 ? my1 : dirty_y1;
                                    sv_blit_3x_rows(g_framebuf, src_px, ny0, ny1);
                                    g_menu_composite_rect(g_framebuf, SV_FRAME_W, &mx, &my, &mw, &mh);
                                    dirty_y0 = ny0;
                                    dirty_y1 = ny1;
                                }
                            }
                            prev_my0 = my0;
                            prev_my1 = my1;
                        }
                    } else if (cur_menu_ver != 0UL && g_menu_composite) {
                        g_menu_composite(g_framebuf, SV_FRAME_W);
                        prev_my0 = 0; prev_my1 = SV_FRAME_H;
                        dirty_y0 = 0; dirty_y1 = SV_FRAME_H;
                    } else {
                        prev_my0 = 0; prev_my1 = 0;
                    }
                    t2 = sv_now_us();
                    g_framebuf_ready = 1;
                    size_t copy_off = (size_t)dirty_y0 * (size_t)SV_FRAME_W;
                    size_t copy_bytes = (size_t)(dirty_y1 - dirty_y0) * (size_t)SV_FRAME_W * 4u;
                    for (int i = 0; i < g_nsurf; i++) {
                        memcpy(g_surfs[i] + copy_off, g_framebuf + copy_off, copy_bytes);
                    }
                    t3 = sv_now_us();
                }
                pthread_mutex_unlock(&g_fb_mtx);
                if (g_repush) g_repush();
                long t4 = sv_now_us();

                long tot = t4 - t0;
                perf_sum_up_us += (t1 - t0);
                perf_sum_menu_us += (t2 - t1);
                perf_sum_dma_us += (t3 - t2);
                perf_sum_repush_us += (t4 - t3);
                if (frame_ts_us > 0ULL && (uint64_t)t4 >= frame_ts_us) {
                    long lat = (long)((uint64_t)t4 - frame_ts_us);
                    if (lat < 500000L) { perf_sum_lat_us += lat; perf_lat_cnt++; }
                }
                if (tot > perf_max_tot_us) perf_max_tot_us = tot;
                if (++perf_frames >= 120UL) {
                    long win_us = t4 - perf_win_start_us;
                    long fps_x10 = (win_us > 0) ? (1200000000L / win_us) : 0L;
                    long avg_lat = perf_lat_cnt ? (perf_sum_lat_us / perf_lat_cnt) : 0L;
                    sv_log("perf (120f, %ld.%ldfps, shm->oled=%ldus, menu=%d, surfs=%d): up=%ldus menu=%ldus dma=%ldus repush=%ldus max=%ldus",
                           fps_x10 / 10L, fps_x10 % 10L, avg_lat,
                           cur_menu_ver != 0UL ? 1 : 0, g_nsurf,
                           perf_sum_up_us / 120L, perf_sum_menu_us / 120L,
                           perf_sum_dma_us / 120L, perf_sum_repush_us / 120L,
                           perf_max_tot_us);
                    perf_frames = 0;
                    perf_sum_up_us = perf_sum_menu_us = perf_sum_dma_us = perf_sum_repush_us = 0;
                    perf_sum_lat_us = perf_lat_cnt = 0;
                    perf_max_tot_us = 0;
                    perf_win_start_us = t4;
                }
            }
        } else if (video_active) {
            g_framebuf_ready = 0;
            sv_restore_video_bg();
            sv_unmap_shm();
            video_active = 0;
            last_seq = 0;
            last_menu_ver = 0;
        }

        usleep(video_active ? 1000 : 8000);
    }

    g_framebuf_ready = 0;
    g_popup_ready = 0;
    sv_unmap_shm();
    if (g_set_sdr_pre_push) g_set_sdr_pre_push(NULL);
    if (popup_active) sv_restore_popup_bg();
    if (video_active) sv_restore_video_bg();
    sv_free_backups();
    free(g_framebuf); g_framebuf = NULL;
    free(g_popup_fb); g_popup_fb = NULL;
    for (int i = 0; i < 3; i++) {
        if (evfds[i] >= 0) close(evfds[i]);
    }
    return NULL;
}

static int sv_is_ui(void)
{
    char comm[32] = {0};
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) return 0;
    if (!fgets(comm, sizeof comm, f)) comm[0] = 0;
    fclose(f);
    return strstr(comm, "dji_glasses") != NULL;
}

static int sv_init(void)
{
    if (!sv_is_ui()) return 0;
    g_run = 1;
    if (pthread_create(&g_worker, NULL, sv_worker_main, NULL) != 0) {
        g_run = 0;
        return -1;
    }
    return 0;
}

static void sv_exit(void)
{
    if (g_run) {
        g_run = 0;
        pthread_join(g_worker, NULL);
    }
}

static const odji_mod_t g_mod = {
    .name        = "sdr-view",
    .version     = "0.2.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init        = sv_init,
    .exit        = sv_exit,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &g_mod;
}

#endif /* ODJI_SDR_VIEW_TEST */
