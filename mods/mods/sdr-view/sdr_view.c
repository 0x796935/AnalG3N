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
 * License: GPL-3.0-or-later; contains MIT code (c) 2026 LAP87 (OpenDJI), see LICENSE.MIT.
 * Original code for OpenDJI.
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
#include <sched.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <errno.h>
#include <dlfcn.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "../../api.h"
#include "g3_analog_hud.h"
#include "sdr_shm3.h"
#include "sdr_scale.h"
#include "sv_vplane.h"
#include "sdr_scale_nv12.h"
#include "sv_race.h"
#include "../../analg3n_version.h"

/* Presenter-side scaler state for an SHM3 native frame (NULL = legacy exact 3x path).
 * Adapted from HaloG3N (https://codeberg.org/tchomes/HaloG3N). */
typedef struct {
    sdr_scale_t     sc;
    const uint32_t *ovl;     /* SHM3 640x16 overlay band (alpha 0 = transparent) or NULL */
    unsigned        epoch;   /* bumped per prepared frame: invalidates per-thread row caches */
} sv_scaler_t;

static sv_scaler_t g_scl_live __attribute__((unused));
static sv_scaler_t g_scl_menu __attribute__((unused));
static sv_scaler_t g_scl_pre  __attribute__((unused));
static volatile unsigned g_scl_epoch = 1u;

typedef struct {
    sdr_scale_cache_t c;
    unsigned epoch;
    const sv_scaler_t *owner;
} sv_tls_cache_t;
static __thread sv_tls_cache_t *t_scl_cache = NULL;

static sdr_scale_cache_t *sv_scl_cache(const sv_scaler_t *s)
{
    sv_tls_cache_t *t = t_scl_cache;
    if (!t) {
        t = (sv_tls_cache_t *)calloc(1, sizeof(*t));
        if (!t) return NULL;
        t_scl_cache = t;
        t->epoch = 0u;
    }
    if (t->epoch != s->epoch || t->owner != s) {
        sdr_scale_cache_reset(&t->c);
        t->epoch = s->epoch;
        t->owner = s;
    }
    return &t->c;
}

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
    uint32_t dirty_y0;    /* dirty canvas start row [0..360) */
    uint32_t dirty_y1;    /* dirty canvas end row (0..360]; 0 -> full [0..360] */
    uint32_t flags;       /* bit0=4:3, bit1=beam-racing strips, bit2=NTSC, bit3=field_end, bit4=4:3 left HUD, bit5=4:3 right HUD, bit6=native HUD active */
    uint32_t hud_meta;    /* packed G3H telemetry metadata (G3H_META_VALID_BIT in bit 27) */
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

/* ---- Minimal self-contained 5x7 mixed-case ASCII/digit/symbol font ---- */
static uint8_t sv_font5x7_row(char c, int r)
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
    static const uint8_t LOW[26][7] = {
        {0x00,0x00,0x0e,0x01,0x0f,0x11,0x0f}, {0x10,0x10,0x1e,0x11,0x11,0x11,0x1e},
        {0x00,0x00,0x0e,0x10,0x10,0x10,0x0e}, {0x01,0x01,0x0f,0x11,0x11,0x11,0x0f},
        {0x00,0x00,0x0e,0x11,0x1f,0x10,0x0e}, {0x06,0x08,0x1e,0x08,0x08,0x08,0x08},
        {0x00,0x0f,0x11,0x11,0x0f,0x01,0x0e}, {0x10,0x10,0x1e,0x11,0x11,0x11,0x11},
        {0x04,0x00,0x0c,0x04,0x04,0x04,0x0e}, {0x02,0x00,0x06,0x02,0x02,0x12,0x0c},
        {0x10,0x10,0x12,0x14,0x18,0x14,0x12}, {0x0c,0x04,0x04,0x04,0x04,0x04,0x06},
        {0x00,0x00,0x1a,0x15,0x15,0x15,0x11}, {0x00,0x00,0x16,0x19,0x11,0x11,0x11},
        {0x00,0x00,0x0e,0x11,0x11,0x11,0x0e}, {0x00,0x1e,0x11,0x11,0x1e,0x10,0x10},
        {0x00,0x0f,0x11,0x11,0x0f,0x01,0x01}, {0x00,0x00,0x16,0x19,0x10,0x10,0x10},
        {0x00,0x00,0x0f,0x10,0x0e,0x01,0x1e}, {0x08,0x08,0x1e,0x08,0x08,0x09,0x06},
        {0x00,0x00,0x11,0x11,0x11,0x13,0x0d}, {0x00,0x00,0x11,0x11,0x11,0x0a,0x04},
        {0x00,0x00,0x11,0x11,0x15,0x15,0x0a}, {0x00,0x00,0x11,0x0a,0x04,0x0a,0x11},
        {0x00,0x11,0x11,0x0f,0x01,0x02,0x0c}, {0x00,0x00,0x1f,0x02,0x04,0x08,0x1f}
    };
    if (r < 0 || r >= 7) return 0;
    if (c >= '0' && c <= '9') return DIG[c - '0'][r];
    if (c >= 'A' && c <= 'Z') return LET[c - 'A'][r];
    if (c >= 'a' && c <= 'z') return LOW[c - 'a'][r];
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

    /* Clean 1 px uniform outer border (no fat left stripe) */
    sv_fill_rect(dst_fb, dst_w, dst_h, x, y, w, 1, accent);
    sv_fill_rect(dst_fb, dst_w, dst_h, x, y + h - 1, w, 1, accent);
    sv_fill_rect(dst_fb, dst_w, dst_h, x, y, 1, h, accent);
    sv_fill_rect(dst_fb, dst_w, dst_h, x + w - 1, y, 1, h, accent);
    sv_fill_rect(dst_fb, dst_w, dst_h, x + 1, y + 48, w - 2, 1, 0xff1f3b52u);

    /* Header title & right badge */
    sv_draw_text(dst_fb, dst_w, dst_h, x + 28, y + 17, "AnalG3N ANALOG SOURCE", 2, accent, x + w - 220);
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

/* 64-byte NEON write-combining burst copy for DMA-BUF rows (eliminates libc memcpy
 * call overhead and saturates ARM64 WC fill buffers across 3 cores!). */
static inline void sv_wc_copy_u32(uint32_t *__restrict__ dst,
                                  const uint32_t *__restrict__ src,
                                  size_t count_u32)
{
    size_t i = 0u;
#ifdef __ARM_NEON
    for (; i + 16u <= count_u32; i += 16u) {
        uint32x4_t v0 = vld1q_u32(src + i + 0u);
        uint32x4_t v1 = vld1q_u32(src + i + 4u);
        uint32x4_t v2 = vld1q_u32(src + i + 8u);
        uint32x4_t v3 = vld1q_u32(src + i + 12u);
        vst1q_u32(dst + i + 0u,  v0);
        vst1q_u32(dst + i + 4u,  v1);
        vst1q_u32(dst + i + 8u,  v2);
        vst1q_u32(dst + i + 12u, v3);
    }
    for (; i + 4u <= count_u32; i += 4u) {
        vst1q_u32(dst + i, vld1q_u32(src + i));
    }
#endif
    if (i < count_u32) {
        memcpy(dst + i, src + i, (count_u32 - i) * sizeof(uint32_t));
    }
}

/* Direct L1-row NEON 3x upscaler over source rows [y0..y1) straight into DMA-BUF surfaces.
 * Thread-safe across disjoint [y0..y1) slices for 3-core parallel blitting (~1.8 ms/half-field!).
 * When hud != NULL, composites native 1080p HUD pixels in L1 cache BEFORE the single WC copy
 * to DMA-BUF -> 100% flicker-free & tear-free on 100 Hz OLED and USB mirror!
 * is_4_3 bitmask: bit0 = 4:3 pillarbox skip, bit1 = left 4:3 HUD [238..352), bit2 = right 4:3 HUD [238..352). */
/* SHM3 scaled rows: output rows [3*y0 .. 3*y1) from the one-pass NEON presenter scaler,
 * overlay band (rows 0..47), native 1080p HUD, then one WC copy per row. */
/* HYBRID: 1 while the hardware VIDEO plane shows the picture; the UI plane then carries only the
 * overlay band, HUD and menu over transparent pixels. */
static int g_vp_live = 0;
static uint32_t g_vp_fill = 0u;        /* UI pixel over the video (dev: hex in SV_DIR/vp-fill) */

static void sv_blit_scaled_rows_hud(uint32_t **surfs, int nsurf, const sv_scaler_t *scl,
                                    int y0, int y1, int is_4_3, int full_clear_bars,
                                    const g3h_cache_t *hud)
{
    sdr_scale_cache_t *cache = sv_scl_cache(scl);
    if (!cache) return;
    uint32_t row_buf[SV_FRAME_W] __attribute__((aligned(64)));
    uint32_t tmp[SV_FRAME_W] __attribute__((aligned(64)));
    int skip_bars = (is_4_3 & 1) && !full_clear_bars;
    int left_hud  = (is_4_3 & 2) != 0;
    int right_hud = (is_4_3 & 4) != 0;
    const sdr_scale_t *sc = &scl->sc;
    const int vx0 = sc->out_x0, vx1 = sc->out_x0 + sc->out_w;

    for (int y = y0; y < y1; y++) {
        int in_hud_y = (y >= 112 && y < 248);
        int ox0 = (skip_bars && y >= 16 && !(left_hud  && in_hud_y)) ? 240 : 0;
        int ox1 = (skip_bars && y >= 16 && !(right_hud && in_hud_y)) ? 1680 : (int)SV_FRAME_W;
        for (int r = 0; r < 3; r++) {
            int oy = y * 3 + r;
            if (__atomic_load_n(&g_vp_live, __ATOMIC_ACQUIRE)) {
                for (int x = ox0; x < ox1; x++) row_buf[x] = g_vp_fill;
            } else {
                const uint32_t *v = sdr_scale_out_row(sc, cache, oy, tmp);
                for (int x = ox0; x < vx0 && x < ox1; x++) row_buf[x] = 0xff000000u;
                int cx0 = ox0 > vx0 ? ox0 : vx0;
                int cx1 = ox1 < vx1 ? ox1 : vx1;
                if (cx1 > cx0) memcpy(row_buf + cx0, v + (cx0 - vx0), (size_t)(cx1 - cx0) * sizeof(uint32_t));
                for (int x = (vx1 > ox0 ? vx1 : ox0); x < ox1; x++) row_buf[x] = 0xff000000u;
            }
            if (scl->ovl && oy < (int)(SHM3_OVL_H * 3u)) {
                const uint32_t *orow = scl->ovl + (size_t)(oy / 3) * SHM3_OVL_W;
                for (int x = ox0; x < ox1; x++) {
                    uint32_t p = orow[x / 3];
                    if (p >> 24) row_buf[x] = p;
                }
            }
            if (hud && g3h_row_hits(hud, oy, oy + 1)) g3h_blend_row_1080p(hud, row_buf, oy, ox0, ox1);
            for (int i = 0; i < nsurf; i++) {
                sv_wc_copy_u32(surfs[i] + (size_t)oy * (size_t)SV_FRAME_W + ox0, row_buf + ox0,
                               (size_t)(ox1 - ox0));
            }
        }
    }
}

static void sv_blit_3x_direct_rows_hud(uint32_t **surfs, int nsurf, const uint32_t *src_px,
                                       int y0, int y1, int is_4_3, int full_clear_bars,
                                       const g3h_cache_t *hud, const sv_scaler_t *scl)
{
    if (!surfs || nsurf <= 0 || (!src_px && !scl)) return;
    if (y0 < 0) y0 = 0;
    if (y1 > (int)SV_CANVAS_H) y1 = (int)SV_CANVAS_H;
    if (scl) {
        sv_blit_scaled_rows_hud(surfs, nsurf, scl, y0, y1, is_4_3, full_clear_bars, hud);
        return;
    }
    uint32_t row_buf[SV_FRAME_W] __attribute__((aligned(64)));
    uint32_t hud_buf[SV_FRAME_W] __attribute__((aligned(64)));
    int skip_bars = (is_4_3 & 1) && !full_clear_bars;
    int left_hud  = (is_4_3 & 2) != 0;
    int right_hud = (is_4_3 & 4) != 0;

    for (int y = y0; y < y1; y++) {
        const uint32_t *srow = src_px + (size_t)y * (size_t)SV_CANVAS_W;
        int in_hud_y = (y >= 112 && y < 248); /* 4:3 SIDE MIDDLE spans OLED y=336..744 */
        int sx0 = (skip_bars && y >= 16 && !(left_hud  && in_hud_y)) ? 80 : 0;
        int sx1 = (skip_bars && y >= 16 && !(right_hud && in_hud_y)) ? 560 : (int)SV_CANVAS_W;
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
        int ox0 = sx0 * 3;
        int ox1 = sx1 * 3;
        size_t dx0 = (size_t)ox0;
        size_t span_u32 = (size_t)(ox1 - ox0);
        int oy_base = y * 3;
        if (g3h_row_hits(hud, oy_base, oy_base + 3)) {
            for (int r = 0; r < 3; r++) {
                memcpy(hud_buf + dx0, row_buf + dx0, span_u32 * sizeof(uint32_t));
                g3h_blend_row_1080p(hud, hud_buf, oy_base + r, ox0, ox1);
                for (int i = 0; i < nsurf; i++) {
                    uint32_t *dr = surfs[i] + (size_t)(oy_base + r) * (size_t)SV_FRAME_W + dx0;
                    sv_wc_copy_u32(dr, hud_buf + dx0, span_u32);
                }
            }
        } else {
            const uint32_t *src_span = row_buf + dx0;
            for (int i = 0; i < nsurf; i++) {
                uint32_t *d0 = surfs[i] + (size_t)oy_base * (size_t)SV_FRAME_W + dx0;
                sv_wc_copy_u32(d0,                  src_span, span_u32);
                sv_wc_copy_u32(d0 + SV_FRAME_W,     src_span, span_u32);
                sv_wc_copy_u32(d0 + SV_FRAME_W * 2, src_span, span_u32);
            }
        }
    }
}

void sv_blit_3x_direct_rows(uint32_t **surfs, int nsurf, const uint32_t *src_px,
                            int y0, int y1, int is_4_3, int full_clear_bars)
{
    sv_blit_3x_direct_rows_hud(surfs, nsurf, src_px, y0, y1, is_4_3, full_clear_bars, NULL, NULL);
}

/* Exact 3x integer full-screen upscale (640x360 -> 1920x1080) over source rows [y0..y1) into cached RAM. */
static void sv_blit_3x_fullscreen_rows(uint32_t *dst_fb, int dst_w, int dst_h,
                                       const uint32_t *src_px, int src_w, int src_h,
                                       int y0, int y1)
{
    if (!dst_fb || !src_px || dst_w < src_w * 3 || dst_h < src_h * 3) return;
    if (y0 < 0) y0 = 0;
    if (y1 > src_h) y1 = src_h;
    int ox = (dst_w - src_w * 3) / 2;
    int oy = (dst_h - src_h * 3) / 2;
    size_t row_bytes = (size_t)src_w * 3u * sizeof(uint32_t);
    for (int y = y0; y < y1; y++) {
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

void sv_blit_3x_fullscreen(uint32_t *dst_fb, int dst_w, int dst_h,
                           const uint32_t *src_px, int src_w, int src_h)
{
    sv_blit_3x_fullscreen_rows(dst_fb, dst_w, dst_h, src_px, src_w, src_h, 0, src_h);
}

int sv_validate_canvas(const sv_canvas_hdr_t *h, size_t file_size)
{
    if (!h || h->magic != SV_CANVAS_MAGIC) return 0;
    if (h->w != SV_CANVAS_W || h->h != SV_CANVAS_H) return 0;
    size_t need = sizeof(*h) + (size_t)h->w * (size_t)h->h * 4u;
    return file_size >= need ? 1 : 0;
}

/* Black-band detector (full / staged / reserved / pre-push, adapted from HaloG3N). */
static volatile unsigned long g_blk_ev[4] = { 0UL, 0UL, 0UL, 0UL };

static void sv_black_probe(const uint32_t *surf, const sv_scaler_t *scl, int path)
{
    if (!surf || !scl) return;
    const sdr_scale_t *sc = &scl->sc;
    if (!sc->src || sc->out_w <= 0 || sc->src_w <= 0) return;
    const int x0 = sc->out_x0, w = sc->out_w;
    const int cols[3] = { x0 + w / 6, x0 + w / 2, x0 + (w * 5) / 6 };
    const int y0 = sc->win_y0, y1 = sc->win_y0 + sc->win_h;
    int run = 0, hit = 0;
    for (int oy = y0 + 4; oy < y1 && oy < (int)SV_FRAME_H; oy += 8) {
        int s0 = 0, wv = 0;
        sdr_scale_vmap(sc, oy, &s0, &wv);
        if (s0 < 0 || s0 >= sc->src_h) { run = 0; continue; }
        const uint32_t *srow = sc->src + (size_t)s0 * (size_t)sc->src_stride;
        const uint8_t *yrow = (const uint8_t *)sc->src + (size_t)s0 * (size_t)sc->src_stride * 2u;   /* yuv */
        int bad = 0;
        for (int c = 0; c < 3; c++) {
            uint32_t o = surf[(size_t)oy * SV_FRAME_W + (size_t)cols[c]];
            int sx = (int)(((int64_t)(cols[c] - x0) * sc->src_w) / w);
            if (sx < 0) sx = 0;
            if (sx >= sc->src_w) sx = sc->src_w - 1;
            int o_blk = ((o & 0x00f8f8f8u) == 0u);
            int s_lit;
            if (sc->yuv) {
                s_lit = yrow[sx] > 56u;
            } else {
                uint32_t s = srow[sx];
                s_lit = (((s >> 16) & 0xffu) > 40u || ((s >> 8) & 0xffu) > 40u || (s & 0xffu) > 40u);
            }
            if (o_blk && s_lit) bad++;
        }
        if (bad >= 2) {
            if (++run == 6) hit = 1;
        } else {
            run = 0;
        }
    }
    if (hit) __atomic_add_fetch(&g_blk_ev[path & 3], 1UL, __ATOMIC_RELAXED);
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
static int (*g_push_sync)(void (*)(void *), void *) = NULL;
static int (*g_push_flip)(void (*)(uint32_t *, int, void *), void *) = NULL;
static void (*g_set_sdr_pre_push)(void (*)(void)) = NULL;
static void (*g_notify_analog_present)(uint64_t, int, int, int) = NULL;
static uint32_t *(*g_get_active_surf)(void) = NULL;
static uint32_t *g_last_blit_surf = NULL;
static unsigned long (*g_menu_ver)(void) = NULL;
static int (*g_menu_composite)(uint32_t *fb, int stride) = NULL;
static int (*g_menu_composite_rect)(uint32_t *fb, int stride, int *rx, int *ry, int *rw, int *rh) = NULL;

/* Lock-free double-buffered cached RAM backbuffers (2 x 1920x1080 ARGB8888):
 * sv_worker_main upscales video + composites the menu into g_framebuf[back]
 * with ZERO locks held, then atomically flips g_fb_front. sv_pre_push() reads
 * g_framebuf[front] with ZERO trylock failures — eliminating ALL stock-UI and
 * menu flicker when dji_glasses ticks on its own thread! */
static uint32_t *g_framebuf[2] = { NULL, NULL };
static uint32_t *g_popup_fb[2] = { NULL, NULL };
static volatile int g_fb_front = 0;
static volatile int g_fb_valid = 0;        /* 1 = g_framebuf[g_fb_front] has a fresh full frame */
static volatile int g_fb_has_menu = 0;     /* 1 = g_framebuf[g_fb_front] has composited menu */
static volatile int g_fb_direct_live = 0;  /* 1 = live video active in menu-closed fast path */
static volatile int g_video_live = 0;      /* 1 = analog video owns panel (pre-push fallback) */
static volatile unsigned long g_stock_through = 0UL;
static volatile int g_popup_front = 0;
static volatile int g_popup_ready = 0;
static volatile unsigned long g_stock_push_gen = 0;
static volatile unsigned long g_prepush_blits = 0;
static volatile unsigned long g_prepush_us_sum = 0;
static const sv_shm_buf_t *g_shm = NULL;
static const sdr_shm3_t *g_shm3 = NULL;    /* SHM v3 (native slots) when daemon publishes it */
static size_t g_shm_map_len = 0;
static uint32_t g_pub_seen = 0u;           /* futex word observed by last poll */
static const sv_scaler_t *g_cur_scl = NULL;
static unsigned g_cur_slot = 0u;
static uint32_t g_cur_gen = 0u;
static void sv_scaler_prepare(sv_scaler_t *scl, const sdr_shm3_t *m, unsigned s, uint32_t flags);
static long g_shm_last_stat_ms = 0;

/* Native 1080p DJI Goggles 3 style Analog HUD cache + live battery reader */
static g3h_cache_t      g_hud_cache;
static pthread_mutex_t  g_hud_mtx = PTHREAD_MUTEX_INITIALIZER;
/* Guards the g_shm mapping against sv_pre_push (UI thread) blitting from it while the
 * worker unmaps it: that was a use-after-munmap SIGSEGV window in dji_glasses. */
static pthread_mutex_t  g_shm_mtx = PTHREAD_MUTEX_INITIALIZER;

typedef void *(*sv_ew_get_auto_fn)(const void *desc, const void *vmt);
typedef void  (*sv_ew_lock_obj_fn)(void *obj);
typedef int   (*sv_ew_get_int_fn)(void *obj);

static sv_ew_get_auto_fn g_ew_get_auto   = NULL;
static sv_ew_lock_obj_fn g_ew_lock_obj   = NULL;
static const void       *g_bat_desc      = NULL;
static const void       *g_bat_vmt       = NULL;
static sv_ew_get_int_fn  g_bat_get_pct   = NULL;
static void             *g_bat_obj       = NULL;
static volatile int      g_bat_pct       = -1;
static long              g_bat_last_ms   = 0;

static void sv_log(const char *fmt, ...);

static void sv_resolve_battery_api(void)
{
    g_ew_get_auto = (sv_ew_get_auto_fn)dlsym(RTLD_DEFAULT, "EwGetAutoObject");
    g_ew_lock_obj = (sv_ew_lock_obj_fn)dlsym(RTLD_DEFAULT, "EwLockObject");
    g_bat_desc    = dlsym(RTLD_DEFAULT, "DeviceMiscgGlassBattery");
    g_bat_vmt     = dlsym(RTLD_DEFAULT, "__vmt_DeviceMiscGlassBattery");
    g_bat_get_pct = (sv_ew_get_int_fn)dlsym(RTLD_DEFAULT, "DeviceMiscGlassBattery_OnGetPercent");
}

/* Called strictly on dji_glasses's EW main thread (inside sv_pre_push) to bind & pin
 * the live DeviceMiscgGlassBattery singleton once, then read live battery %. */
static void sv_battery_poll_ew_thread(void)
{
    void *obj = __atomic_load_n(&g_bat_obj, __ATOMIC_ACQUIRE);
    if (!obj) {
        if (!g_ew_get_auto || !g_bat_desc || !g_bat_vmt || !g_bat_get_pct) return;
        obj = g_ew_get_auto(g_bat_desc, g_bat_vmt);
        if (!obj) return;
        if (g_ew_lock_obj) g_ew_lock_obj(obj); /* pin autoobject against EW GC */
        __atomic_store_n(&g_bat_obj, obj, __ATOMIC_RELEASE);
        int pct = g_bat_get_pct(obj);
        if (pct >= 0 && pct <= 100) __atomic_store_n(&g_bat_pct, pct, __ATOMIC_RELAXED);
        sv_log("live goggles battery telemetry bound (obj=%p pct=%d%%)", obj, pct);
        return;
    }
    if (g_bat_get_pct) {
        int pct = g_bat_get_pct(obj);
        if (pct >= 0 && pct <= 100) __atomic_store_n(&g_bat_pct, pct, __ATOMIC_RELAXED);
    }
}

/* Lock-free worker-thread read of the pinned DeviceMiscGlassBattery::Percent field
 * (DeviceMiscGlassBattery_OnGetPercent is a 2-instruction leaf load: ldr w0, [x0, #0x2c]). */
static int sv_battery_read_pct(long now_ms)
{
    if (now_ms - g_bat_last_ms >= 500L) {
        g_bat_last_ms = now_ms;
        void *obj = __atomic_load_n(&g_bat_obj, __ATOMIC_ACQUIRE);
        if (obj && g_bat_get_pct) {
            int pct = g_bat_get_pct(obj);
            if (pct >= 0 && pct <= 100) __atomic_store_n(&g_bat_pct, pct, __ATOMIC_RELAXED);
        }
    }
    return __atomic_load_n(&g_bat_pct, __ATOMIC_RELAXED);
}

static long sv_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

/* ---- Adaptive 2/3-Thread Zero-Livelock NEON Blit Pool ----
 * Uses 2 threads (sv_worker + 1 helper) on quarter-strips (<200 rows) so s2_sdr_daemon(2) +
 * mod_sdr_view(2) fit cleanly inside E3T's 4 Cortex-A55 cores with ZERO oversubscription, and
 * 3 threads on full-frame copies. Per-helper futex kicks + atomic completion futex eliminate
 * spin-wait livelock completely under Linux CFS preemption! */
#define SV_FUTEX_WAIT         0
#define SV_FUTEX_WAIT_PRIVATE 128
#define SV_FUTEX_WAKE_PRIVATE 129

typedef void (*sv_par_fn_t)(int y0, int y1, void *ctx);
static pthread_mutex_t  g_par_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t        g_par_thr[2];
static volatile int     g_par_alive = 0;
static volatile int     g_par_stop  = 0;
static volatile uint32_t g_par_kick[2] = { 0u, 0u };
static volatile uint32_t g_par_active  = 1u;
static volatile uint32_t g_par_rem     = 0u;
static volatile uint32_t g_par_waiter  = 0u;
static int              g_par_y0 = 0, g_par_y1 = 0;
static sv_par_fn_t      g_par_fn = NULL;
static void            *g_par_ctx = NULL;

#ifndef SCHED_RESET_ON_FORK
#define SCHED_RESET_ON_FORK 0x40000000
#endif
static volatile int g_sv_rt_want = 0;

/* Dynamic SCHED_FIFO for the blit threads (calling thread only), same priority as demod.
 * Active ONLY during the fast menu-closed live video path (~3.4 ms/field). When the menu
 * is open (or video is idle), all 3 presenter threads step down to SCHED_OTHER so they
 * never saturate all 4 Cortex-A55 cores at RT priority and starve dji_sys's 1 Hz fan PWM
 * controller (TID 1678) or s2_sdr_daemon's strip demodulator. */
static void sv_apply_rt_mode(int want_rt, int *cur_rt)
{
    if (cur_rt && *cur_rt == want_rt) return;
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    if (want_rt) {
        setpriority(PRIO_PROCESS, 0, -10);
        sp.sched_priority = 2;
        if (sched_setscheduler(0, SCHED_FIFO | SCHED_RESET_ON_FORK, &sp) == 0) {
            if (cur_rt) *cur_rt = 1;
            return;
        }
    } else {
        sp.sched_priority = 0;
        sched_setscheduler(0, SCHED_OTHER, &sp);
        setpriority(PRIO_PROCESS, 0, -5);
    }
    if (cur_rt) *cur_rt = want_rt;
}

static void *sv_par_helper(void *arg)
{
    int id = (int)(intptr_t)arg;
    int my_rt = -1;
    sv_apply_rt_mode(__atomic_load_n(&g_sv_rt_want, __ATOMIC_ACQUIRE), &my_rt);
    uint32_t seen = 0u;
    for (;;) {
        uint32_t g = __atomic_load_n(&g_par_kick[id], __ATOMIC_ACQUIRE);
        if (g == seen) {
            if (__atomic_load_n(&g_par_stop, __ATOMIC_ACQUIRE)) break;
            uint32_t spin = 0u;
            while (g == seen && ++spin < 600u) {
#if defined(__aarch64__)
                __asm__ volatile("yield" ::: "memory");
#endif
                g = __atomic_load_n(&g_par_kick[id], __ATOMIC_ACQUIRE);
            }
            if (g == seen) {
                if (__atomic_load_n(&g_par_stop, __ATOMIC_ACQUIRE)) break;
#ifdef SYS_futex
                syscall(SYS_futex, (uint32_t *)&g_par_kick[id], SV_FUTEX_WAIT_PRIVATE, seen, NULL, NULL, 0);
#else
                usleep(200);
#endif
                continue;
            }
        }
        seen = g;
        if (__atomic_load_n(&g_par_stop, __ATOMIC_ACQUIRE)) break;
        sv_apply_rt_mode(__atomic_load_n(&g_sv_rt_want, __ATOMIC_ACQUIRE), &my_rt);
        int base = g_par_y0;
        int span = g_par_y1 - base;
        uint32_t nhelp = g_par_active;
        sv_par_fn_t fn = g_par_fn;
        void *ctx = g_par_ctx;
        int a, b;
        if (nhelp <= 1u) {
            a = base + span / 2;
            b = base + span;
        } else {
            a = base + ((id == 0) ? (span / 3) : ((span * 2) / 3));
            b = base + ((id == 0) ? ((span * 2) / 3) : span);
        }
        if (fn && b > a) fn(a, b, ctx);
        if (__atomic_sub_fetch(&g_par_rem, 1u, __ATOMIC_ACQ_REL) == 0u) {
            if (__atomic_load_n(&g_par_waiter, __ATOMIC_ACQUIRE) != 0u) {
#ifdef SYS_futex
                syscall(SYS_futex, (uint32_t *)&g_par_rem, SV_FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#endif
            }
        }
    }
    return NULL;
}

static void sv_par_init(void)
{
    g_par_stop = 0;
    g_par_kick[0] = g_par_kick[1] = 0u;
    g_par_rem = 0u;
    g_par_waiter = 0u;
    int ok0 = (pthread_create(&g_par_thr[0], NULL, sv_par_helper, (void *)(intptr_t)0) == 0);
    int ok1 = (pthread_create(&g_par_thr[1], NULL, sv_par_helper, (void *)(intptr_t)1) == 0);
    if (ok0 && ok1) {
        g_par_alive = 1;
    } else {
        __atomic_store_n(&g_par_stop, 1, __ATOMIC_RELEASE);
        for (int i = 0; i < 2; i++) {
            __atomic_store_n(&g_par_kick[i], 1u, __ATOMIC_RELEASE);
#ifdef SYS_futex
            syscall(SYS_futex, (uint32_t *)&g_par_kick[i], SV_FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#endif
        }
        if (ok0) pthread_join(g_par_thr[0], NULL);
        if (ok1) pthread_join(g_par_thr[1], NULL);
        g_par_alive = 0;
    }
}

static void sv_par_shutdown(void)
{
    if (!g_par_alive) return;
    __atomic_store_n(&g_par_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 2; i++) {
        uint32_t nk = __atomic_load_n(&g_par_kick[i], __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_par_kick[i], nk, __ATOMIC_RELEASE);
#ifdef SYS_futex
        syscall(SYS_futex, (uint32_t *)&g_par_kick[i], SV_FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#endif
    }
    pthread_join(g_par_thr[0], NULL);
    pthread_join(g_par_thr[1], NULL);
    g_par_alive = 0;
}

static void sv_par_dispatch(int y0, int y1, sv_par_fn_t fn, void *ctx, int all3)
{
    int span = y1 - y0;
    if (!g_par_alive || span < 24 || pthread_mutex_trylock(&g_par_mtx) != 0) {
        fn(y0, y1, ctx);
        return;
    }
    uint32_t nhelp = ((all3 || span >= 200) && __atomic_load_n(&g_sv_rt_want, __ATOMIC_ACQUIRE)) ? 2u : 1u;
    g_par_y0     = y0;
    g_par_y1     = y1;
    g_par_active = nhelp;
    g_par_fn     = fn;
    g_par_ctx    = ctx;
    __atomic_store_n(&g_par_waiter, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_par_rem, nhelp, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < nhelp; i++) {
        uint32_t nk = __atomic_load_n(&g_par_kick[i], __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_par_kick[i], nk, __ATOMIC_RELEASE);
#ifdef SYS_futex
        syscall(SYS_futex, (uint32_t *)&g_par_kick[i], SV_FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#endif
    }
    fn(y0, y0 + ((nhelp <= 1u) ? (span / 2) : (span / 3)), ctx);
    uint32_t spin = 0u;
    while (__atomic_load_n(&g_par_rem, __ATOMIC_ACQUIRE) != 0u) {
        if (++spin < 600u) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#endif
        } else {
            __atomic_store_n(&g_par_waiter, 1u, __ATOMIC_RELEASE);
            uint32_t rem = __atomic_load_n(&g_par_rem, __ATOMIC_ACQUIRE);
            if (rem != 0u) {
#ifdef SYS_futex
                syscall(SYS_futex, (uint32_t *)&g_par_rem, SV_FUTEX_WAIT_PRIVATE, rem, NULL, NULL, 0);
#else
                sched_yield();
#endif
            }
            __atomic_store_n(&g_par_waiter, 0u, __ATOMIC_RELAXED);
            spin = 0u;
        }
    }
    pthread_mutex_unlock(&g_par_mtx);
}

typedef struct {
    uint32_t **surfs;
    int nsurf;
    const uint32_t *src_px;
    int is_4_3;
    int full_clear_bars;
    const g3h_cache_t *hud;
    const sv_scaler_t *scl;
} sv_direct_par_t;

static void sv_direct_par_slice(int y0, int y1, void *arg)
{
    const sv_direct_par_t *p = (const sv_direct_par_t *)arg;
    sv_blit_3x_direct_rows_hud(p->surfs, p->nsurf, p->src_px, y0, y1, p->is_4_3, p->full_clear_bars,
                               p->hud, p->scl);
}

/* Ultra-low-latency 3-core parallel direct L1-row NEON upscaler straight into DMA-BUF surfaces!
 * Blits ONLY the dirty source band [dirty_y0..dirty_y1) with HUD fused in L1 cache! */
static void sv_blit_3x_direct_surfs_band(uint32_t **surfs, int nsurf, const uint32_t *src_px,
                                         int dirty_y0, int dirty_y1, uint32_t shm_flags,
                                         int *io_pillar_cleared, const g3h_cache_t *hud,
                                         const sv_scaler_t *scl)
{
    /* The daemon always sets bit 0 for 4:3; guessing from black pixels froze the side
     * strips of dark 16:9 scenes. */
    int is_4_3 = (shm_flags & 1u) ? 1 : 0;
    int bar_mask = is_4_3 ? (1 | ((shm_flags & 16u) ? 2 : 0) | ((shm_flags & 32u) ? 4 : 0)) : 0;
    int full_clear_bars = (is_4_3 && !(*io_pillar_cleared));
    if (!is_4_3) *io_pillar_cleared = 0;

    int y0 = dirty_y0, y1 = dirty_y1;
    if (full_clear_bars || y1 <= y0 || y0 < 0 || y1 > (int)SV_CANVAS_H) {
        y0 = 0;
        y1 = (int)SV_CANVAS_H;
    }
    sv_direct_par_t ctx = { surfs, nsurf, src_px, bar_mask, full_clear_bars, hud, scl };
    sv_par_dispatch(y0, y1, sv_direct_par_slice, &ctx, 0);
    if (is_4_3 && y0 == 0 && y1 == (int)SV_CANVAS_H) *io_pillar_cleared = 1;
}

/* Validate the exact active scanout surface exported by mod_display_hook against our
 * known 1920x1080 dmabuf table. Returns that single pointer when valid (2x faster DMA-BUF!),
 * or NULL to fall back safely to updating all g_nsurf surfaces. */
static uint32_t *sv_get_verified_active_surf(void)
{
    if (!g_get_active_surf) return NULL;
    uint32_t *act = g_get_active_surf();
    if (!act) return NULL;
    for (int i = 0; i < g_nsurf; i++) {
        if (g_surfs[i] == act) return act;
    }
    return NULL;
}

typedef struct {
    const uint32_t *src;
    uint32_t **surfs;
    int nsurf;
    int y0;
    int y1;
    int used_single;
} sv_copy_ctx_t;

static void sv_copy_par_slice(int y0, int y1, void *arg)
{
    const sv_copy_ctx_t *c = (const sv_copy_ctx_t *)arg;
    size_t off = (size_t)y0 * (size_t)SV_FRAME_W;
    size_t cnt = (size_t)(y1 - y0) * (size_t)SV_FRAME_W;
    for (int i = 0; i < c->nsurf; i++) {
        sv_wc_copy_u32(c->surfs[i] + off, c->src + off, cnt);
    }
}

static int sv_surf_index(const uint32_t *va)
{
    if (!va) return -1;
    for (int i = 0; i < g_nsurf; i++) {
        if (g_surfs[i] == va) return i;
    }
    return -1;
}

static void sv_sync_copy_flip_cb(uint32_t *dst_surf, int is_backbuf, void *arg)
{
    sv_copy_ctx_t *c = (sv_copy_ctx_t *)arg;
    int sidx = sv_surf_index(dst_surf);
    uint32_t *one[1];
    int y0 = c->y0, y1 = c->y1;
    if (sidx >= 0) {
        if (is_backbuf || dst_surf != g_last_blit_surf) {
            y0 = 0;
            y1 = SV_FRAME_H;
            g_last_blit_surf = dst_surf;
        }
        one[0] = dst_surf;
        c->surfs = one;
        c->nsurf = 1;
        c->used_single = is_backbuf ? 2 : 1;
    } else {
        c->surfs = g_surfs;
        c->nsurf = g_nsurf;
        c->used_single = 0;
        g_last_blit_surf = NULL;
    }
    sv_par_dispatch(y0, y1, sv_copy_par_slice, (void *)c, 0);
}

static void sv_sync_copy_cb(void *arg)
{
    sv_sync_copy_flip_cb(sv_get_verified_active_surf(), 0, arg);
}

typedef struct {
    uint32_t *dst_fb;
    const uint32_t *src_px;
    const sv_scaler_t *scl;
} sv_up_par_t;

static void sv_up_par_slice(int y0, int y1, void *arg)
{
    const sv_up_par_t *u = (const sv_up_par_t *)arg;
    if (u->scl) {
        uint32_t *one[1] = { u->dst_fb };
        sv_blit_scaled_rows_hud(one, 1, u->scl, y0, y1, 0, 1, NULL);
        return;
    }
    sv_blit_3x_fullscreen_rows(u->dst_fb, SV_FRAME_W, SV_FRAME_H,
                               u->src_px, (int)SV_CANVAS_W, (int)SV_CANVAS_H, y0, y1);
}

typedef struct {
    const uint32_t *src_px;
    int dirty_y0;
    int dirty_y1;
    int extra_y0;
    int extra_y1;
    uint32_t shm_flags;
    int *pillar_cleared;
    int used_single;
    long blit_end_us;
    const sv_scaler_t *scl; /* SHM3 native frame scaler, NULL = 640x360 3x path */
    int stage_y0;           /* canvas rows [0..stage_y0) already staged into stage_surf */
    uint32_t *stage_surf;
    uint32_t stage_fgen;    /* display_hook flip generation when they were staged */
    int staged_used;
} sv_direct_ctx_t;

static uint32_t (*g_flip_gen_fn)(void) = NULL;
static int (*g_stage_back)(void (*)(uint32_t *, uint32_t, void *), void *) = NULL;
static volatile long g_last_stock_us = 0L;
static volatile unsigned long g_staged_commits = 0UL;

static void sv_sync_direct_flip_cb(uint32_t *dst_surf, int is_backbuf, void *arg)
{
    sv_direct_ctx_t *c = (sv_direct_ctx_t *)arg;
    int sidx = sv_surf_index(dst_surf);
    if (sidx >= 0) {
        int dy0 = c->dirty_y0, dy1 = c->dirty_y1;
        int ey0 = c->extra_y0, ey1 = c->extra_y1;
        int pc_local = 0;
        int sbit = (sidx < 16) ? (1 << sidx) : 0;
        if (is_backbuf) {
            /* Hardware double-buffered backbuffer: always paint complete frame off-screen (0% OLED tear!) */
            dy0 = 0;
            dy1 = (int)SV_CANVAS_H;
            ey0 = ey1 = 0;
            pc_local = (c->pillar_cleared && (*c->pillar_cleared & sbit)) ? 1 : 0;
            g_last_blit_surf = dst_surf;
            /* Staged FIELD presentation: rows [0..stage_y0) already drawn into THIS back buffer
             * while strip 3 arrived, and nothing pushed or claimed it since -> draw tail only. */
            if (c->stage_y0 > 0 && c->stage_y0 < (int)SV_CANVAS_H && dst_surf == c->stage_surf &&
                g_flip_gen_fn && g_flip_gen_fn() == c->stage_fgen) {
                dy0 = c->stage_y0;
                c->staged_used = 1;
            }
        } else {
            if (dst_surf != g_last_blit_surf) {
                dy0 = 0;
                dy1 = (int)SV_CANVAS_H;
                ey0 = ey1 = 0;
                if (c->pillar_cleared) *c->pillar_cleared &= ~sbit;
                g_last_blit_surf = dst_surf;
            }
            pc_local = (c->pillar_cleared && (*c->pillar_cleared & sbit)) ? 1 : 0;
        }
        uint32_t *one[1] = { dst_surf };
        c->used_single = is_backbuf ? 2 : 1;
        int locked = (pthread_mutex_lock(&g_hud_mtx) == 0);
        const g3h_cache_t *hud = locked ? &g_hud_cache : NULL;
        if (c->staged_used && is_backbuf) {
            int bm = (c->shm_flags & 1u) ? (1 | ((c->shm_flags & 16u) ? 2 : 0) | ((c->shm_flags & 32u) ? 4 : 0)) : 0;
            sv_direct_par_t pctx = { one, 1, c->src_px, bm, 1, hud, c->scl };
            sv_par_dispatch(dy0, dy1, sv_direct_par_slice, &pctx, 1); /* commit tail: daemon idle, use all 3 cores */
            if (locked) pthread_mutex_unlock(&g_hud_mtx);
            if (c->pillar_cleared && sbit) *c->pillar_cleared &= ~sbit;
            c->blit_end_us = sv_now_us();
            return;
        }
        if (ey1 > ey0) {
            sv_blit_3x_direct_surfs_band(one, 1, c->src_px, ey0, ey1, c->shm_flags, &pc_local, hud, c->scl);
        }
        sv_blit_3x_direct_surfs_band(one, 1, c->src_px, dy0, dy1, c->shm_flags, &pc_local, hud, c->scl);
        if (locked) pthread_mutex_unlock(&g_hud_mtx);
        if (c->pillar_cleared && sbit) {
            if (pc_local) *c->pillar_cleared |= sbit;
            else          *c->pillar_cleared &= ~sbit;
        }
    } else {
        c->used_single = 0;
        g_last_blit_surf = NULL;
        int pc_all = (c->pillar_cleared && *c->pillar_cleared == 0x0f) ? 1 : 0;
        int locked = (pthread_mutex_lock(&g_hud_mtx) == 0);
        const g3h_cache_t *hud = locked ? &g_hud_cache : NULL;
        if (c->extra_y1 > c->extra_y0) {
            sv_blit_3x_direct_surfs_band(g_surfs, g_nsurf, c->src_px, c->extra_y0, c->extra_y1, c->shm_flags, &pc_all, hud, c->scl);
        }
        sv_blit_3x_direct_surfs_band(g_surfs, g_nsurf, c->src_px, c->dirty_y0, c->dirty_y1, c->shm_flags, &pc_all, hud, c->scl);
        if (locked) pthread_mutex_unlock(&g_hud_mtx);
        if (c->pillar_cleared) *c->pillar_cleared = pc_all ? 0x0f : 0;
    }
    c->blit_end_us = sv_now_us();
}

static void sv_sync_direct_cb(void *arg)
{
    sv_sync_direct_flip_cb(sv_get_verified_active_surf(), 0, arg);
}

/* ---- Tear-free staged FIELD presentation (SHM3, adapted from HaloG3N) ----
 * Rows of the field being decoded are scaled into the inactive BACK buffer as strips 0..2
 * finish; at field end only the remaining tail is scaled before the atomic page flip.
 * Protected by BOTH our display_hook EW render gate (GfxBeginUpdate/GfxEndUpdate bumps
 * flip_gen and blocks stage_back while EW draws) AND a 1 s quiet window after stock pushes. */
typedef struct {
    uint32_t gen;
    unsigned slot;
    int done;
    uint32_t *surf;
    uint32_t fgen;
    int src_h, field, parity, nearest, out_x0, out_w;
} sv_stage_cursor_t;
static sv_stage_cursor_t g_stc;
static sv_scaler_t g_scl_stage __attribute__((unused));

typedef struct {
    const sv_scaler_t *scl;
    int y0, y1;
    uint32_t flags;
    int ok;
} sv_stage_ctx_t;

static int sv_stage_bar_mask(uint32_t flags)
{
    return (flags & 1u) ? (1 | ((flags & 16u) ? 2 : 0) | ((flags & 32u) ? 4 : 0)) : 0;
}

static void sv_stage_back_cb(uint32_t *dst_surf, uint32_t fgen, void *arg)
{
    sv_stage_ctx_t *c = (sv_stage_ctx_t *)arg;
    c->ok = 0;
    if (sv_surf_index(dst_surf) < 0) return;
    if (dst_surf != g_stc.surf || fgen != g_stc.fgen) c->y0 = 0;
    uint32_t *one[1] = { dst_surf };
    int locked = (pthread_mutex_lock(&g_hud_mtx) == 0);
    sv_direct_par_t pctx = { one, 1, NULL, sv_stage_bar_mask(c->flags), 1,
                             locked ? &g_hud_cache : NULL, c->scl };
    sv_par_dispatch(c->y0, c->y1, sv_direct_par_slice, &pctx, 0);
    if (locked) pthread_mutex_unlock(&g_hud_mtx);
    g_stc.surf = dst_surf;
    g_stc.fgen = fgen;
    c->ok = 1;
}

static void sv_try_stage(uint32_t flags)
{
    const sdr_shm3_t *m = g_shm3;
    if (!m || !g_stage_back) return;
    unsigned b = __atomic_load_n(&m->build_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
    if (b == __atomic_load_n(&m->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS) return;
    const sdr_shm3_slot_t *sl = &m->slot[b];
    uint32_t gen = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
    if (gen == 0u || (sl->fmt & SHM3_FMT_UI)) return;
    unsigned rr = __atomic_load_n(&sl->rows_ready, __ATOMIC_ACQUIRE);
    if (gen != g_stc.gen || b != g_stc.slot) {
        memset(&g_stc, 0, sizeof g_stc);
        g_stc.gen = gen;
        g_stc.slot = b;
    }
    if (sv_now_us() - __atomic_load_n(&g_last_stock_us, __ATOMIC_RELAXED) < 1000000L) return;
    sv_scaler_prepare(&g_scl_stage, m, b, flags);
    if (__atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) != gen) return;
    const sdr_scale_t *sc = &g_scl_stage.sc;
    if (g_stc.done > 0 && (g_stc.src_h != sc->src_h || g_stc.field != sc->field ||
                           g_stc.parity != sc->parity || g_stc.nearest != sc->nearest ||
                           g_stc.out_x0 != sc->out_x0 || g_stc.out_w != sc->out_w)) {
        g_stc.done = 0;
        g_stc.surf = NULL;
    }
    int upto = sdr_scale_out_rows_ready(sc, (int)rr) / 3;
    if (upto >= (int)SV_CANVAS_H) upto = (int)SV_CANVAS_H - 1;
    if (upto <= g_stc.done) return;
    sv_stage_ctx_t c = { &g_scl_stage, g_stc.done, upto, flags, 0 };
    int rc = g_stage_back(sv_stage_back_cb, &c);
    if (rc != 0 || !c.ok) {
        g_stc.done = 0;
        g_stc.surf = NULL;
        return;
    }
    if (__atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) != gen) {
        memset(&g_stc, 0, sizeof g_stc);
        return;
    }
    g_stc.done = upto;
    g_stc.src_h = sc->src_h; g_stc.field = sc->field; g_stc.parity = sc->parity;
    g_stc.nearest = sc->nearest; g_stc.out_x0 = sc->out_x0; g_stc.out_w = sc->out_w;
}

static int sv_stage_matches_commit(void)
{
    if (!g_shm3 || !g_cur_scl || g_stc.done <= 0) return 0;
    const sdr_scale_t *sc = &g_cur_scl->sc;
    return g_stc.gen == g_cur_gen && g_stc.slot == g_cur_slot &&
           g_stc.src_h == sc->src_h && g_stc.field == sc->field && g_stc.parity == sc->parity &&
           g_stc.nearest == sc->nearest && g_stc.out_x0 == sc->out_x0 && g_stc.out_w == sc->out_w;
}

static void sv_sync_popup_cb(void *arg)
{
    const uint32_t *pfb = (const uint32_t *)arg;
    size_t row_bytes = (size_t)SV_POP_W * 4u;
    for (int i = 0; i < g_nsurf; i++) {
        for (int y = 0; y < SV_POP_H; y++) {
            memcpy(g_surfs[i] + (size_t)(SV_POP_Y + y) * (size_t)SV_FRAME_W + SV_POP_X,
                   pfb + (size_t)y * (size_t)SV_POP_W,
                   row_bytes);
        }
    }
}

static void sv_pre_push(void)
{
    sv_battery_poll_ew_thread();
    if (g_nsurf <= 0) return;
    __atomic_add_fetch(&g_stock_push_gen, 1UL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_stock_us, sv_now_us(), __ATOMIC_RELAXED);

    int fb_valid = __atomic_load_n(&g_fb_valid, __ATOMIC_ACQUIRE);
    int fb_has_menu = __atomic_load_n(&g_fb_has_menu, __ATOMIC_ACQUIRE);
    int direct_live = __atomic_load_n(&g_fb_direct_live, __ATOMIC_ACQUIRE);
    int video_live = __atomic_load_n(&g_video_live, __ATOMIC_ACQUIRE);

    uint32_t *act = sv_get_verified_active_surf();
    uint32_t *one[1] = { act };
    uint32_t **dst_surfs = act ? one : g_surfs;
    int dst_nsurf = act ? 1 : g_nsurf;
    long tp0 = sv_now_us();

    /* Case 1: Menu is open (or composited backbuffer is active) -> lock-free copy of
     * the latest complete, already-menu-composited front buffer (ZERO trylock failure!) */
    if (fb_valid && (fb_has_menu || !direct_live)) {
        int front = __atomic_load_n(&g_fb_front, __ATOMIC_ACQUIRE) & 1;
        const uint32_t *src = g_framebuf[front];
        if (src) {
            for (int i = 0; i < dst_nsurf; i++) {
                sv_wc_copy_u32(dst_surfs[i], src, (size_t)SV_FRAME_W * (size_t)SV_FRAME_H);
            }
            if (act) g_last_blit_surf = act;
            __atomic_add_fetch(&g_prepush_blits, 1UL, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_prepush_us_sum, (unsigned long)(sv_now_us() - tp0), __ATOMIC_RELAXED);
            return;
        }
    }

    /* Case 2: Live Analog video -> paint active SHM3/SHM2 slot guarded by g_shm_mtx so
     * stock UI pushes never flash black AND unmap never races with pre-push. */
    if ((direct_live || video_live) && pthread_mutex_trylock(&g_shm_mtx) == 0) {
        const sdr_shm3_t *shm3 = g_shm3;
        if (shm3 && __atomic_load_n(&shm3->magic, __ATOMIC_ACQUIRE) == SDR_SHM3_MAGIC &&
            (shm3->mode == 1u || shm3->mode == 2u)) {
            int dummy = 0;
            unsigned s = __atomic_load_n(&shm3->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
            const sdr_shm3_slot_t *sl = &shm3->slot[s];
            uint32_t gen = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
            const sv_scaler_t *scl = NULL;
            if (gen != 0u && !(sl->fmt & SHM3_FMT_UI)) {
                sv_scaler_prepare(&g_scl_pre, shm3, s, shm3->flags);
                scl = &g_scl_pre;
            }
            if (gen != 0u && (scl || (sl->w == SHM3_UI_W && sl->h == SHM3_UI_H))) {
                int locked = (pthread_mutex_lock(&g_hud_mtx) == 0);
                sv_blit_3x_direct_surfs_band(dst_surfs, dst_nsurf, shm3->pixels[s], 0, (int)SV_CANVAS_H,
                                             shm3->flags, &dummy, locked ? &g_hud_cache : NULL, scl);
                if (locked) pthread_mutex_unlock(&g_hud_mtx);
                if (act) { g_last_blit_surf = act; if (scl && !g_vp_live) sv_black_probe(act, scl, 3); }
                pthread_mutex_unlock(&g_shm_mtx);
                __atomic_add_fetch(&g_prepush_blits, 1UL, __ATOMIC_RELAXED);
                __atomic_add_fetch(&g_prepush_us_sum, (unsigned long)(sv_now_us() - tp0), __ATOMIC_RELAXED);
                return;
            }
        }
        const sv_shm_buf_t *shm = g_shm;
        if (direct_live && shm && shm->magic == SV_SHM_MAGIC && (shm->mode == 1u || shm->mode == 2u)) {
            int dummy = 0;
            uint32_t idx = __atomic_load_n(&shm->active_idx, __ATOMIC_ACQUIRE) & 1u;
            int locked = (pthread_mutex_lock(&g_hud_mtx) == 0);
            sv_blit_3x_direct_surfs_band(dst_surfs, dst_nsurf, shm->pixels[idx], 0, (int)SV_CANVAS_H,
                                         shm->flags, &dummy, locked ? &g_hud_cache : NULL, NULL);
            if (locked) pthread_mutex_unlock(&g_hud_mtx);
            pthread_mutex_unlock(&g_shm_mtx);
            if (act) g_last_blit_surf = act;
            __atomic_add_fetch(&g_prepush_blits, 1UL, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_prepush_us_sum, (unsigned long)(sv_now_us() - tp0), __ATOMIC_RELAXED);
            return;
        }
        pthread_mutex_unlock(&g_shm_mtx);
    }

    /* Case 3: Modal RF setup / revert status popup */
    if (__atomic_load_n(&g_popup_ready, __ATOMIC_ACQUIRE)) {
        int pf = __atomic_load_n(&g_popup_front, __ATOMIC_ACQUIRE) & 1;
        const uint32_t *pfb = g_popup_fb[pf];
        if (pfb) {
            sv_sync_popup_cb((void *)pfb);
            return;
        }
    }
    if (video_live)
        __atomic_add_fetch(&g_stock_through, 1UL, __ATOMIC_RELAXED);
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
    __atomic_store_n(&g_video_live, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fb_direct_live, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_shm_mtx);
    if (g_shm || g_shm3) {
        munmap(g_shm ? (void *)g_shm : (void *)g_shm3, g_shm_map_len);
        g_shm = NULL;
        g_shm3 = NULL;
        g_shm_map_len = 0;
        g_cur_scl = NULL;
    }
    pthread_mutex_unlock(&g_shm_mtx);
}

static int sv_shm_mapped(void) { return g_shm != NULL || g_shm3 != NULL; }

static volatile uint32_t *sv_pub_word(void)
{
    if (g_shm3) return (volatile uint32_t *)&g_shm3->pub_seq;
    if (g_shm)  return (volatile uint32_t *)&g_shm->seq;
    return NULL;
}

static uint32_t sv_pub_seq(void)
{
    volatile uint32_t *w = sv_pub_word();
    return w ? __atomic_load_n(w, __ATOMIC_ACQUIRE) : 0u;
}

/* Configure a scaler for SHM3 slot `s`: 4:3 -> 1440 px centred (or 1280x960 NATIVE 2X for NTSC),
 * 16:9 / ZOOM -> 1920 px full width. */
static void sv_scaler_prepare(sv_scaler_t *scl, const sdr_shm3_t *m, unsigned s, uint32_t flags)
{
    const sdr_shm3_slot_t *sl = &m->slot[s % SHM3_NSLOTS];
    unsigned w = sl->w, h = sl->h, stride = sl->stride;
    if (w < 2u || w > SHM3_MAX_W) w = SHM3_MAX_W;
    if (h < 1u || h > SHM3_MAX_H) h = 1u;
    if (stride < w || stride > SHM3_MAX_W) stride = SHM3_MAX_W;
    int is43 = (flags & 1u) ? 1 : 0;
    unsigned fh = (sl->fmt & SHM3_FMT_FIELD) ? 2u * h : h;
    int native = (is43 && m->scaler_mode == SHM3_SCALER_NATIVE2X && w == 640u &&
                  fh >= 440u && fh <= 540u) ? 1 : 0;
    if (native) {
        sdr_scale_setup(&scl->sc, m->pixels[s % SHM3_NSLOTS], (int)w, (int)h, (int)stride,
                        (sl->fmt & SHM3_FMT_FIELD) ? 1 : 0, (sl->fmt & SHM3_FMT_PARITY) ? 1 : 0,
                        1, (int)(SV_FRAME_W - 2u * w) / 2, (int)(2u * w), (int)SV_FRAME_H);
        sdr_scale_set_window(&scl->sc, ((int)SV_FRAME_H - 2 * (int)fh) / 2, 2 * (int)fh);
    } else {
        sdr_scale_setup(&scl->sc, m->pixels[s % SHM3_NSLOTS], (int)w, (int)h, (int)stride,
                        (sl->fmt & SHM3_FMT_FIELD) ? 1 : 0, (sl->fmt & SHM3_FMT_PARITY) ? 1 : 0,
                        (sl->fmt & SHM3_FMT_NEAREST) ? 1 : 0,
                        is43 ? 240 : 0, is43 ? 1440 : (int)SV_FRAME_W, (int)SV_FRAME_H);
    }
    sdr_scale_set_yuv(&scl->sc, (sl->fmt & SHM3_FMT_YUV) != 0u);
    scl->ovl = m->ovl;
    unsigned e = __atomic_add_fetch(&g_scl_epoch, 1u, __ATOMIC_RELAXED);
    scl->epoch = e ? e : __atomic_add_fetch(&g_scl_epoch, 1u, __ATOMIC_RELAXED);
}

/* Flash append can stall: log off the RT worker (RESET_ON_FORK -> child is SCHED_OTHER). */
static void *sv_log_thr(void *m)
{
    sv_log("%s", (const char *)m);
    return NULL;
}

static long sv_now_ms(void);
static int sv_file_exists(const char *p);
static int sv_read_canvas(uint32_t last_seq, int *seq_changed);

/* Zero-copy lock-free mmap() reader for /tmp/odji-sdr-shm.bin (SHM3 native slots or legacy SHM2). */
static const uint32_t *sv_poll_video(uint32_t last_seq, uint32_t *out_seq,
                                     uint64_t *out_ts_us, int *out_dy0, int *out_dy1,
                                     uint32_t *out_flags, g3h_params_t *out_hud,
                                     int *seq_changed)
{
    if (seq_changed) *seq_changed = 0;
    if (out_ts_us) *out_ts_us = 0ULL;
    if (out_dy0) *out_dy0 = 0;
    if (out_dy1) *out_dy1 = (int)SV_CANVAS_H;
    if (out_flags) *out_flags = 8u; /* full-frame default -> field_end=1 */
    if (out_hud) memset(out_hud, 0, sizeof(*out_hud));
    g_cur_scl = NULL;
    long now = sv_now_ms();

    if (!sv_shm_mapped()) {
        int fd = open(SV_SHM_PATH, O_RDONLY);
        if (fd >= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0) {
                size_t want = 0;
                int v3 = 0;
                if ((size_t)st.st_size >= sizeof(sdr_shm3_t)) { want = sizeof(sdr_shm3_t); v3 = 1; }
                else if ((size_t)st.st_size >= sizeof(sv_shm_buf_t)) want = sizeof(sv_shm_buf_t);
                if (want) {
                    void *m = mmap(NULL, want, PROT_READ, MAP_SHARED, fd, 0);
                    if (m != MAP_FAILED) {
                        pthread_mutex_lock(&g_shm_mtx);
                        if (v3) g_shm3 = (const sdr_shm3_t *)m;
                        else    g_shm  = (const sv_shm_buf_t *)m;
                        g_shm_map_len = want;
                        pthread_mutex_unlock(&g_shm_mtx);
                        g_shm_last_stat_ms = now;
                        sv_log("mapped zero-copy SHM%s %s (%zu B)", v3 ? "3" : "2", SV_SHM_PATH, want);
                    }
                }
            }
            close(fd);
        }
    }

    if (sv_shm_mapped()) {
        if (now - g_shm_last_stat_ms >= 250L) {
            g_shm_last_stat_ms = now;
            if (!sv_file_exists(SV_SHM_PATH)) {
                sv_unmap_shm();
                return NULL;
            }
        }
    }

    if (g_shm3) {
        const sdr_shm3_t *m = g_shm3;
        g_pub_seen = __atomic_load_n(&m->pub_seq, __ATOMIC_ACQUIRE);
        uint32_t seq;
        unsigned s;
        do {   /* the daemon stores active_slot then commit_seq: reread so slot and seq match */
            seq = __atomic_load_n(&m->commit_seq, __ATOMIC_ACQUIRE);
            s = __atomic_load_n(&m->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
        } while (seq != __atomic_load_n(&m->commit_seq, __ATOMIC_ACQUIRE));
        if (__atomic_load_n(&m->magic, __ATOMIC_ACQUIRE) != SDR_SHM3_MAGIC || (m->mode != 1u && m->mode != 2u)) {
            sv_unmap_shm();
            return NULL;
        }
        const sdr_shm3_slot_t *sl = &m->slot[s];
        uint32_t gen = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
        if (gen == 0u) return NULL;
        g_cur_slot = s;
        g_cur_gen = gen;
        if (out_seq) *out_seq = seq;
        if (out_ts_us) *out_ts_us = m->frame_ts_us;
        if (out_flags) *out_flags = m->flags;
        if (out_hud) {
            g3h_unpack_params(m->flags, m->hud_meta, m->ant_sel, m->signal_db,
                              sv_battery_read_pct(now), out_hud);
        }
        if (seq != last_seq && seq != 0u && seq_changed) *seq_changed = 1;
        if (sl->fmt & SHM3_FMT_UI) {
            if (sl->w != SHM3_UI_W || sl->h != SHM3_UI_H) return NULL;
            return m->pixels[s];
        }
        sv_scaler_prepare(&g_scl_live, m, s, m->flags);
        if (__atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) != gen) {
            s = __atomic_load_n(&m->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
            sl = &m->slot[s];
            gen = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
            if (gen == 0u || (sl->fmt & SHM3_FMT_UI)) return NULL;
            g_cur_slot = s;
            g_cur_gen = gen;
            sv_scaler_prepare(&g_scl_live, m, s, m->flags);
            if (__atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) != gen) return NULL;
        }
        g_cur_scl = &g_scl_live;
        return m->pixels[s];
    }

    if (g_shm) {
        uint32_t seq = __atomic_load_n(&g_shm->seq, __ATOMIC_ACQUIRE);
        g_pub_seen = seq;
        if (g_shm->magic != SV_SHM_MAGIC || g_shm->w != SV_CANVAS_W || g_shm->h != SV_CANVAS_H ||
            (g_shm->mode != 1u && g_shm->mode != 2u)) {
            sv_unmap_shm();
            return NULL;
        }
        uint32_t idx = __atomic_load_n(&g_shm->active_idx, __ATOMIC_ACQUIRE) & 1u;
        uint32_t dy0 = g_shm->dirty_y0;
        uint32_t dy1 = g_shm->dirty_y1;
        if (dy1 == 0u || dy1 > SV_CANVAS_H || dy0 >= dy1) { dy0 = 0u; dy1 = SV_CANVAS_H; }
        if (out_seq) *out_seq = seq;
        if (out_ts_us) *out_ts_us = g_shm->frame_ts_us;
        if (out_dy0) *out_dy0 = (int)dy0;
        if (out_dy1) *out_dy1 = (int)dy1;
        if (out_flags) *out_flags = g_shm->flags;
        if (out_hud) {
            g3h_unpack_params(g_shm->flags, g_shm->hud_meta,
                              g_shm->ant_sel, g_shm->signal_db,
                              sv_battery_read_pct(now), out_hud);
        }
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

static void sv_vp_stop(void);
static void sv_restore_video_bg(void)
{
    sv_vp_stop();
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
            /* Short-press 5D Center (KEY_ENTER = 28) while watching unobstructed live
             * Analog video immediately opens the Analog Quick HUD (zero delay!). */
            if (ev.code == 28u && ev.value == 1) {
                int cooled_down = (menu_closed_ms == 0L) || ((now - menu_closed_ms) >= 350L);
                if (video_active && !popup_active && !menu_open && cooled_down &&
                    !sv_file_exists(SV_ANALOG_ON)) {
                    int fd = open(SV_ANALOG_ON, O_WRONLY | O_CREAT | O_TRUNC, 0666);
                    if (fd >= 0) close(fd);
                    sv_log("5D OK press in live analog view -> opened analog-on");
                }
            }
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

/* ---- HYBRID presenter: the decoded YUV field goes to the hardware VIDEO plane as NV12 (Catmull-Rom, sv_vplane.h /
 * sdr_scale_nv12.h); the UI plane above it is transparent there and is pushed only for HUD / menu changes.
 * Any failure falls back to the ARGB path for this video session. Off switch: SV_DIR/vplane-off. */
static sv_vplane_t g_vp = { .plane = -1 };
static sn_scale_t g_sn[2];             /* per field parity (geometry alternates every field) */
static int g_sn_key[2] = { -1, -1 };
static sn_cache_t g_snc[3];             /* one per parallel band (sv_par_dispatch: 2 or 3 contiguous bands) */
typedef struct { const sn_scale_t *s; const uint8_t *src; int pitch, k, base, span; } sv_vp_par_t;
static void sv_vp_par_slice(int y0, int y1, void *arg)
{
    const sv_vp_par_t *p = (const sv_vp_par_t *)arg;
    /* sv_par_dispatch bands start at base, base + span/3 (or span/2), base + 2*span/3: rounding up maps them to
     * 0, 1, 2 for any span >= 3, so concurrent bands never share a row cache */
    int b = p->span > 0 ? ((y0 - p->base) * 3 + p->span - 1) / p->span : 0;
    if (b > 2) b = 2;
    /* even bounds: a band edge on an odd row renders that row pair twice, identical bytes (benign) */
    sn_render_rows(p->s, &g_snc[b], p->src, p->pitch, sv_vp_y(&g_vp, p->k), g_vp.ystride, sv_vp_uv(&g_vp, p->k),
                   g_vp.uvstride, y0, y1);
}
static int g_vp_failed = 0;
static long g_vp_us_sum = 0, g_vp_us_max = 0, g_vp_n = 0;

/* ---- Panel genlock (HYBRID, G3) ----
 * The panel runs at the field rate (display-hook: NTSC 0x780 = 59.94 Hz 1:1, PAL 0x78d = 100 Hz 2:1), but its
 * vsync phase against the decoded fields is luck: a push waits 0..1 refresh for the plane to latch it. Measured
 * on the goggles (2026-12-12): one duss_hal_display_timing_set_sync() of the CURRENT timing (a ~24 ms mode-set,
 * one blank) restarts the frame timing, the new vsync falling at call + ~7.7 ms (+-0.8) modulo the refresh, and
 * the phase then holds (panel and source rates match). The first new vsync is the moment the call returns (+-0.4 ms
 * over 8 attempts); the call takes 23.7-23.9 ms from a SCHED_FIFO thread but 25-36 ms from a SCHED_OTHER one under
 * load, so it is made at the presenter's RT priority. Once per video session: average 64 push phases; if pushes do
 * not land GL_LEAD_US before vsync, time one re-apply to put them there; take the real offset from the call's return
 * time; give up (free-run, no more blanks) after 3 tries. display_sync=free in analog.conf turns it off.
 * Stock timing restore stays with display-hook (the same timing is re-applied, its state does not change). */
#define GL_LEAD_US      3500L   /* push -> latch target: push jitter is ~+-2 ms, the late tail must still latch */
#define GL_TOL_US       1500L
#define GL_TRIES        3
#define GL_C0_US        7700L
enum { GL_OFF, GL_WAIT, GL_MEASURE, GL_SETTLE, GL_DONE, GL_FAILED };
static volatile long g_vs_last_us = 0L, g_vs_period_x16 = 0L;   /* period in 1/16 us (EMA) */
static volatile int g_vs_run = 0;
static pthread_t g_vs_thr;
static int g_gl_state = GL_OFF, g_gl_tries = 0, g_gl_log_hist = 0;
static long g_gl_c_us = GL_C0_US;
/* worker -> thread: push times and 64-push phase means */
static volatile unsigned g_push_seq = 0u;
static volatile long g_push_last_us = 0L;
static volatile int g_gl_collect = 0;
static volatile unsigned g_gl_batch_seq = 0u;
static volatile long g_gl_batch_mean = 0L;
static long g_gl_ref = 0L, g_gl_acc = 0L, g_gl_n = 0L;
static unsigned long g_ph_hist[16];
static long g_ph_sum = 0, g_ph_n = 0;

static long sv_gl_wrap(long v, long per)        /* to (-per/2, per/2] */
{
    v %= per;
    if (v > per / 2) v -= per;
    if (v <= -per / 2) v += per;
    return v;
}

static int sv_gl_timing_ok(uint32_t t) { return t == 0x780u || t == 0x78du; }

static void sv_gl_step(void *h, int (*tget)(void *, uint32_t *), int (*tset)(void *, const uint32_t *))
{
    static long wait_since = 0L, settle_until = 0L;
    static unsigned batch_seen = 0u, done_batches = 0u;
    const long now = sv_now_us(), per = g_vs_period_x16 / 16L;
    if (g_gl_state == GL_WAIT) {                  /* display-hook must have applied the analog timing, 1.5 s ago */
        static unsigned tick = 0u;
        if (++tick % 30u) return;
        uint32_t cur[4] = { 0, 0, 0, 0 };
        if (tget(h, cur) != 0 || !sv_gl_timing_ok(cur[0])) { wait_since = 0L; return; }
        if (!wait_since) wait_since = now;
        if (now - wait_since < 1500000L || per < 5000L) return;
        batch_seen = __atomic_load_n(&g_gl_batch_seq, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_gl_collect, 1, __ATOMIC_RELEASE);
        g_gl_state = GL_MEASURE;
        return;
    }
    if (g_gl_state == GL_SETTLE) {
        if (now < settle_until) return;
        batch_seen = __atomic_load_n(&g_gl_batch_seq, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_gl_collect, 1, __ATOMIC_RELEASE);
        g_gl_state = GL_MEASURE;
        return;
    }
    if (g_gl_state != GL_MEASURE && g_gl_state != GL_DONE) return;
    const unsigned bs = __atomic_load_n(&g_gl_batch_seq, __ATOMIC_ACQUIRE);
    if (bs == batch_seen || per < 5000L) return;
    batch_seen = bs;
    const long m = __atomic_load_n(&g_gl_batch_mean, __ATOMIC_ACQUIRE);   /* push, us after vsync */
    const long e = sv_gl_wrap(m - (per - GL_LEAD_US), per);
    if (g_gl_state == GL_DONE) {                  /* hold: log the drift now and then, never re-align */
        if (++done_batches % 8u == 0u) sv_log("[gl] holding: push->latch %ldus (err %+ldus)", per - m, e);
        return;
    }
    if (e <= GL_TOL_US && e >= -GL_TOL_US) {
        g_gl_state = GL_DONE;
        done_batches = 0u;
        sv_log("[gl] locked: push->latch %ldus after %d mode-set(s), offset %ldus", per - m, g_gl_tries, g_gl_c_us);
        return;
    }
    if (g_gl_tries >= GL_TRIES) {
        __atomic_store_n(&g_gl_collect, 0, __ATOMIC_RELEASE);
        g_gl_state = GL_FAILED;
        sv_log("[gl] gave up after %d mode-sets (err %+ldus): free-run", g_gl_tries, e);
        return;
    }
    /* re-apply the current timing at push + d so the new vsync lands GL_LEAD_US after the pushes */
    uint32_t cur[4] = { 0, 0, 0, 0 };
    if (tget(h, cur) != 0 || !sv_gl_timing_ok(cur[0])) { g_gl_state = GL_WAIT; wait_since = 0L; return; }
    const long d = ((GL_LEAD_US - g_gl_c_us) % per + per) % per;
    const unsigned ps = __atomic_load_n(&g_push_seq, __ATOMIC_ACQUIRE);
    for (int i = 0; i < 100 && __atomic_load_n(&g_push_seq, __ATOMIC_ACQUIRE) == ps; i++) usleep(500);
    const long tp = __atomic_load_n(&g_push_last_us, __ATOMIC_ACQUIRE), wake = tp + d - sv_now_us();
    if (__atomic_load_n(&g_push_seq, __ATOMIC_ACQUIRE) == ps || wake < 0L) return;   /* no fresh push: next batch */
    int rt = 0;
    sv_apply_rt_mode(1, &rt);                     /* a SCHED_OTHER caller stretches the mode-set by up to 12 ms */
    usleep((useconds_t)wake);
    uint32_t chk[4] = { 0, 0, 0, 0 };
    /* ponytail: display-hook could still switch the standard between this check and the call; it only does that
     * on a PAL/NTSC change (8-field hysteresis), and its own next mode-set then wins. */
    if (tget(h, chk) != 0 || chk[0] != cur[0]) {
        sv_apply_rt_mode(0, &rt);
        g_gl_state = GL_WAIT; wait_since = 0L;
        return;
    }
    uint32_t req[4] = { cur[0], cur[1], cur[2], 0u };
    const long tc = sv_now_us(), vs_age = tc - __atomic_load_n(&g_vs_last_us, __ATOMIC_ACQUIRE);
    const int rc = tset(h, req);
    const long tr = sv_now_us();
    sv_apply_rt_mode(0, &rt);
    g_gl_tries++;
    if (rc == 0) g_gl_c_us = (tr - tc) % per;     /* the new vsync is the return: next try uses this offset */
    sv_log("[gl] err %+ldus -> mode-set %d (0x%x) %ldus after push, %ldus after vsync, rc=%d, took %ldus", e, g_gl_tries,
           cur[0], tc - tp, vs_age, rc, tr - tc);
    __atomic_store_n(&g_gl_collect, 0, __ATOMIC_RELEASE);
    settle_until = sv_now_us() + 1500000L;
    g_gl_state = GL_SETTLE;
}

static volatile int g_rc_want;                 /* FAST preset (below) */
static volatile unsigned g_rc_epoch;
static void sv_rc_step(void *h, long t);
static int (*g_rc_dget)(void *, uint32_t *), (*g_rc_dset)(void *, uint32_t *);
static int (*g_rc_tget)(void *, uint32_t *), (*g_rc_tset)(void *, const uint32_t *);
static int (*g_rc_out)(void *, int), (*g_rc_wait)(void *);

static void *sv_vs_thread(void *arg)
{
    int (*wait_vs)(void *) = (int (*)(void *))sv_vp_sym("libduml_hal.so", "duss_hal_display_wait_sync_signal");
    int (*tget)(void *, uint32_t *) = (int (*)(void *, uint32_t *))sv_vp_sym("libduml_hal.so", "duss_hal_display_timing_get");
    int (*tset)(void *, const uint32_t *) =
        (int (*)(void *, const uint32_t *))sv_vp_sym("libduml_hal.so", "duss_hal_display_timing_set_sync");
    void *h = arg;
    long prev = 0L;
    if (!tget || !tset) g_gl_state = GL_OFF;
    g_rc_tget = tget;
    g_rc_tset = tset;
    g_rc_dget = (int (*)(void *, uint32_t *))sv_vp_sym("libduml_hal.so", "duss_hal_display_timing_detail_get");
    g_rc_dset = (int (*)(void *, uint32_t *))sv_vp_sym("libduml_hal.so", "duss_hal_display_timing_detail_set");
    g_rc_out  = (int (*)(void *, int))sv_vp_sym("libduml_hal.so", "duss_hal_display_output_ctrl");
    g_rc_wait = wait_vs;
    while (wait_vs && __atomic_load_n(&g_vs_run, __ATOMIC_ACQUIRE)) {
        if (wait_vs(h) != 0) { usleep(5000); continue; }
        const long t = sv_now_us();
        if (prev) {
            const long d = t - prev;
            if (d > 5000L && d < 25000L) {
                long p = g_vs_period_x16;
                g_vs_period_x16 = p ? p + ((d * 16L - p) >> 5) : d * 16L;
            }
        }
        prev = t;
        __atomic_store_n(&g_vs_last_us, t, __ATOMIC_RELEASE);
        sv_rc_step(h, t);
        if (g_gl_state != GL_OFF && !__atomic_load_n(&g_rc_want, __ATOMIC_ACQUIRE)) sv_gl_step(h, tget, tset);
    }
    return NULL;
}

/* display_sync= in analog.conf (analog-menu): "free" turns the genlock off; default genlock */
static int sv_gl_wanted(void)
{
    char buf[4096];
    FILE *f = fopen(SV_DIR "/analog.conf", "r");
    if (!f) return 1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *k = strstr(buf, "\ndisplay_sync=");
    return !(k && !strncmp(k + 14, "free", 4));
}

static void sv_vs_start(void *h)
{
    if (g_vs_run) return;
    g_gl_log_hist = sv_file_exists(SV_DIR "/vp-phase");   /* dev: phase histogram every 256 pushes */
    g_gl_state = sv_gl_wanted() ? GL_WAIT : GL_OFF;   /* the thread runs anyway: FAST paces the panel from it */
    g_gl_tries = 0;
    g_gl_c_us = GL_C0_US;
    __atomic_store_n(&g_gl_collect, 0, __ATOMIC_RELEASE);
    g_gl_n = 0L;
    memset(g_ph_hist, 0, sizeof g_ph_hist);
    g_ph_sum = g_ph_n = 0;
    g_vs_period_x16 = 0L;
    g_vs_last_us = 0L;
    g_vs_run = 1;
    if (pthread_create(&g_vs_thr, NULL, sv_vs_thread, h) != 0) g_vs_run = 0;
    else sv_log("[gl] vsync thread on (genlock %s)", g_gl_state == GL_OFF ? "off" : "on");
}
static void sv_vs_stop(void)
{
    if (!g_vs_run) return;
    __atomic_store_n(&g_vs_run, 0, __ATOMIC_RELEASE);
    pthread_join(g_vs_thr, NULL);
}
static void sv_vs_sample(long t)       /* worker, t: push returned */
{
    __atomic_store_n(&g_push_last_us, t, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_push_seq, 1u, __ATOMIC_ACQ_REL);
    const long last = __atomic_load_n(&g_vs_last_us, __ATOMIC_ACQUIRE), per = g_vs_period_x16 / 16L;
    if (!g_vs_run || !last || per < 5000L) return;
    long ph = (t - last) % per;        /* us since the last vsync: next latch in per - ph */
    if (ph < 0) ph += per;
    if (__atomic_load_n(&g_gl_collect, __ATOMIC_ACQUIRE)) {   /* circular mean: unwrap around the first sample */
        if (g_gl_n == 0L) { g_gl_ref = ph; g_gl_acc = 0L; }
        g_gl_acc += sv_gl_wrap(ph - g_gl_ref, per);
        if (++g_gl_n == 64L) {
            __atomic_store_n(&g_gl_batch_mean, ((g_gl_ref + g_gl_acc / 64L) % per + per) % per, __ATOMIC_RELEASE);
            __atomic_add_fetch(&g_gl_batch_seq, 1u, __ATOMIC_ACQ_REL);
            g_gl_n = 0L;
        }
    } else g_gl_n = 0L;
    if (!g_gl_log_hist) return;
    g_ph_hist[ph * 16L / per]++;
    g_ph_sum += ph;
    if (++g_ph_n == 256) {
        char hb[160], *q = hb;
        for (int i = 0; i < 16; i++) q += snprintf(q, (size_t)(hb + sizeof hb - q), "%lu ", g_ph_hist[i]);
        sv_log("[vp] phase: vsync %ld.%02ldus push->latch mean %ldus | hist(1/16 frame) %s",
               g_vs_period_x16 / 16L, (g_vs_period_x16 % 16L) * 100L / 16L, per - g_ph_sum / g_ph_n, hb);
        memset(g_ph_hist, 0, sizeof g_ph_hist);
        g_ph_sum = g_ph_n = 0;
    }
}

static int sv_vp_start(void)
{
    if (g_vp.plane >= 0) return 1;
    if (g_vp_failed) return 0;
    g_vp_failed = 1;
    if (sv_file_exists(SV_DIR "/vplane-off")) return 0;
    FILE *ff = fopen(SV_DIR "/vp-fill", "r");
    if (ff) { unsigned v = 0; if (fscanf(ff, "%x", &v) == 1) g_vp_fill = v; fclose(ff); }
    void *(*geth)(int *) = (void *(*)(int *))dlsym(RTLD_DEFAULT, "odji_display_hook_get_handle");
    int ui_plane = -1, rc = 0;
    void *h = geth ? geth(&ui_plane) : NULL;
    int st = h ? sv_vp_open(&g_vp, h, &rc) : -1;
    sv_log("[vp] video plane open: step=%d rc=%d plane=%d ui_plane=%d ystride=%d uvstride=%d uvoff=%d", st, rc, g_vp.plane,
           ui_plane, g_vp.ystride, g_vp.uvstride, g_vp.uvoff);
    if (st) { sv_vp_close(&g_vp); return 0; }
    g_vp_failed = 0;
    sv_vs_start(h);
    g_sn_key[0] = g_sn_key[1] = -1;
    g_vp_us_sum = g_vp_us_max = g_vp_n = 0;
    return 1;
}

static void sv_rc_shutdown(void);
static void sv_vp_stop(void)
{
    __atomic_store_n(&g_vp_live, 0, __ATOMIC_RELEASE);
    sv_rc_shutdown();
    sv_vs_stop();
    if (g_vp.plane < 0) return;
    sv_log("[vp] video plane released after %lu pushes (%lu errors)", g_vp.pushes, g_vp.push_err);
    sv_vp_close(&g_vp);
}

/* Scaler geometry of slot s (YUV, 640 wide) into g_sn[par]: key (> 0) and parity, or -1 */
static int sv_vp_geom(const sdr_shm3_t *m, unsigned s, uint32_t flags, int *par_out, int *pitch_out)
{
    const sdr_shm3_slot_t *sl = &m->slot[s % SHM3_NSLOTS];
    unsigned h = sl->h, stride = sl->stride;
    if (!(sl->fmt & SHM3_FMT_YUV) || (sl->fmt & SHM3_FMT_UI) || sl->w != SN_SRC_W || h < 2u || h > SHM3_MAX_H ||
        stride < sl->w || stride > SHM3_MAX_W) return -1;
    const int field = (sl->fmt & SHM3_FMT_FIELD) ? 1 : 0, par = (sl->fmt & SHM3_FMT_PARITY) ? 1 : 0;
    const unsigned fh = field ? 2u * h : h;
    const int asp = !(flags & 1u) ? SN_AR_169
                  : (m->scaler_mode == SHM3_SCALER_NATIVE2X && fh >= 440u && fh <= 540u) ? SN_AR_NATIVE2X : SN_AR_43;
    const int key = (int)h | field << 12 | par << 13 | asp << 14;
    if (g_sn_key[par] != key) { sn_setup(&g_sn[par], (int)h, field, par, asp); g_sn_key[par] = key; }
    *par_out = par;
    *pitch_out = (int)(2u * stride);
    return key;
}

static void sv_vp_render(const sdr_shm3_t *m, unsigned s, int par, int pitch, int k, int y0, int y1)
{
    sv_vp_par_t pc = { &g_sn[par], (const uint8_t *)m->pixels[s % SHM3_NSLOTS], pitch, k, y0, y1 - y0 };
    sv_par_dispatch(y0, y1, sv_vp_par_slice, &pc, 1);
}

/* Strip staging (HYBRID): while the daemon decodes the field in build_slot, its final rows are scaled into the
 * buffer the next push will use (g_vp.next: 4 buffers, so never one that can still be on screen). At commit only
 * the tail is left. Reset whenever the slot, its gen or the geometry changes. */
static struct { uint32_t gen; unsigned slot; int key, k, done; } g_vst = { 0u, 0u, -1, -1, 0 };

static void sv_vp_try_stage(uint32_t flags)
{
    const sdr_shm3_t *m = g_shm3;
    if (!m || g_vp.plane < 0) return;
    unsigned b = __atomic_load_n(&m->build_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
    if (b == __atomic_load_n(&m->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS) return;
    const sdr_shm3_slot_t *sl = &m->slot[b];
    uint32_t gen = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
    if (gen == 0u) return;
    int par = 0, pitch = 0, key = sv_vp_geom(m, b, flags, &par, &pitch);
    if (key < 0) return;
    if (gen != g_vst.gen || b != g_vst.slot || key != g_vst.key || g_vst.k != g_vp.next) {
        for (int i = 0; i < 3; i++) sn_cache_reset(&g_snc[i]);
        g_vst.gen = gen; g_vst.slot = b; g_vst.key = key; g_vst.k = g_vp.next; g_vst.done = 0;
    }
    const unsigned rr = __atomic_load_n(&sl->rows_ready, __ATOMIC_ACQUIRE);
    const int upto = sn_out_rows_ready(&g_sn[par], (int)rr);
    if (upto <= g_vst.done) return;
    sv_vp_render(m, b, par, pitch, g_vst.k, g_vst.done, upto);
    if (__atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) != gen) { g_vst.key = -1; return; }   /* torn: start over */
    g_vst.done = upto;
}

/* Slot s (SHM3_FMT_YUV, 640 wide, committed as gen) -> next NV12 buffer -> queued on the VIDEO plane. 0 = ok. */
static unsigned long g_vp_staged_rows = 0UL, g_vp_rows = 0UL;
static int sv_vp_present(const sdr_shm3_t *m, unsigned s, uint32_t gen, uint32_t flags)
{
    int par = 0, pitch = 0, key = sv_vp_geom(m, s, flags, &par, &pitch);
    if (key < 0) return -1;
    const long t0 = sv_now_us();
    const int k = g_vp.next;
    g_vp.next = (k + 1) % SV_VP_NBUF;
    int y0 = 0;
    if (g_vst.gen == gen && g_vst.slot == s % SHM3_NSLOTS && g_vst.key == key && g_vst.k == k) y0 = g_vst.done;
    else for (int i = 0; i < 3; i++) sn_cache_reset(&g_snc[i]);
    g_vst.key = -1;
    g_vp_staged_rows += (unsigned long)y0;
    g_vp_rows += SN_OUT_H;
    if (y0 < SN_OUT_H) sv_vp_render(m, s, par, pitch, k, y0, SN_OUT_H);
    const int rc = sv_vp_push(&g_vp, k);
    const long t1 = sv_now_us(), dt = t1 - t0;
    sv_vs_sample(t1);
    g_vp_us_sum += dt;
    if (dt > g_vp_us_max) g_vp_us_max = dt;
    if (++g_vp_n == 256) {
        sv_log("[vp] nv12 tail scale+push avg %ldus max %ldus, staged %lu%%, pushes %lu errors %lu", g_vp_us_sum / g_vp_n,
               g_vp_us_max, g_vp_rows ? g_vp_staged_rows * 100UL / g_vp_rows : 0UL, g_vp.pushes, g_vp.push_err);
        g_vp_staged_rows = g_vp_rows = 0UL;
        g_vp_us_sum = g_vp_us_max = g_vp_n = 0;
    }
    return rc;
}

/* ---- FAST preset (G3): race the panel beam ----
 * HYBRID hands the panel finished fields: a row waits for the rest of its field, then for the next refresh, then for
 * the scan to reach it (~20 ms in the middle of the picture). FAST writes every row into the NV12 buffer that is on
 * the panel the moment the decoder has it, and the panel refreshes exactly once per camera field just after those
 * writes, so a row is shown about RC_LEAD_US after it is decoded.
 *
 * Racer thread: scales the build slot's rows as they become final. Before the panel is paced it stages them into the
 * next buffer and pushes the finished field (HYBRID-like); while racing it writes them into the buffer already on the
 * panel and cleans the cache lines, no pushes. Either way each field gives an anchor (sv_race.h: the latest vsync
 * that still shows every row at least RC_LEAD_US after it was written).
 * Pacer (vsync thread): learns the camera's field period from 10 s of anchors, sets the panel's own timing once
 * (duss_hal_display_timing_detail_set: h/v totals at the fixed pixel clock, one blink) so it refreshes at that rate
 * with its vsync on the anchors, checks where the vsync landed, then lets the racer race. A drift out of
 * [-RC_LEAD_US, RC_FAR_US] sets it again; after RC_SETS sets it gives up: whole fields, the analog mode back.
 * The panel's own timing reads as a mode of its own (timing_get): restored here when FAST ends, by display-hook on
 * analog exit and after a crash (dh_is_analog_timing). */
#define RC_LEAD_US     1000.0
#define RC_OBS_FIELDS  600
#define RC_LOOK        30
#define RC_FAR_US      4000.0
#define RC_SETS        2
/* A detail timing set while the panel runs keeps the old phase (2026-12-12: three sets landed -2.5, -8.1, -1.4 ms off).
 * The phase is placed by stopping the output, setting, and starting it again at the right moment: the first vsync then
 * comes one old period plus RC_START_US after the start call (RC_START_NEW_US when the timing changed), or, on some
 * starts, only RC_START_FAST_US after the old period (numbers as measured by tinkerglass, screen.h). */
#define RC_START_US     7870.0
#define RC_START_NEW_US 8670.0
#define RC_START_FAST_US 100.0
#define RC_STARTS       2       /* starts per set (keep <= 2 to avoid repeated black blinks) */
#define RC_SYNCS        7       /* vsyncs measured after a start (median) */
#define RC_MARGIN_US   300.0    /* the vsync this much after the 3rd-tightest anchor */
enum { RC_OFF, RC_WAIT, RC_OBSERVE, RC_SET, RC_SETTLE, RC_VERIFY, RC_RACE, RC_FAILED };
static const char *const RC_NAMES[] = { "off", "wait", "observe", "set", "settle", "verify", "race", "failed" };

static volatile int g_rc_want = 0;        /* worker: FAST preset, YUV fields, plane open (declared above) */
static volatile int g_rc_racing = 0;      /* racer writes into g_rc_front, no pushes */
static volatile int g_rc_setting = 0;     /* pacer is toggling output_ctrl(0/1): pause sv_vp_push */
static volatile int g_rc_front = -1;
static volatile int g_rc_last_pushed = -1;
static volatile int g_rc_idle = 1;        /* racer touches no buffer */
static volatile unsigned long g_rc_pushes = 0UL;
static volatile double g_rc_row = 14.123; /* us per panel row the anchors use */
static volatile int g_rc_lines = 0, g_rc_pal = 0;
#define RC_Q 64
static double g_rc_q[RC_Q];
static volatile unsigned g_rc_qw = 0u;
static unsigned g_rc_qr = 0u;
static pthread_t g_rc_thr;
static volatile int g_rc_run = 0;
static sn_scale_t g_rc_sn[2];
static int g_rc_key[2] = { -1, -1 };
static sn_cache_t g_rc_cache[3];
static pthread_mutex_t g_rc_mtx = PTHREAD_MUTEX_INITIALIZER;   /* panel timing changes */
static int g_rc_custom = 0;
static uint32_t g_rc_own_mode = 0u, g_rc_saved_mode = 0u;
static uint32_t g_rc_detail[64];

typedef struct { const sn_scale_t *s; const uint8_t *src; int pitch, k, base, span; } sv_rc_par_t;
static void sv_rc_par_slice(int y0, int y1, void *arg)
{
    const sv_rc_par_t *p = (const sv_rc_par_t *)arg;
    int b = p->span > 0 ? ((y0 - p->base) * 3 + p->span - 1) / p->span : 0;   /* as sv_vp_par_slice */
    if (b > 2) b = 2;
    sn_render_rows(p->s, &g_rc_cache[b], p->src, p->pitch, sv_vp_y(&g_vp, p->k), g_vp.ystride, sv_vp_uv(&g_vp, p->k),
                   g_vp.uvstride, y0, y1);
}

/* the rows reach memory before the panel reads them (dc cvac, as the HAL's own sync does for the whole buffer) */
static void sv_rc_clean(int k, int y0, int y1)
{
#if defined(__aarch64__)
    for (int r = y0; r < y1; r++) {
        const uint8_t *p = sv_vp_y(&g_vp, k) + (size_t)g_vp.ystride * r;
        for (int x = 0; x < SV_VP_W; x += 64) __asm__ volatile("dc cvac, %0" :: "r"(p + x) : "memory");
    }
    for (int r = y0 / 2; r < (y1 + 1) / 2; r++) {
        const uint8_t *p = sv_vp_uv(&g_vp, k) + (size_t)g_vp.uvstride * r;
        for (int x = 0; x < SV_VP_W; x += 64) __asm__ volatile("dc cvac, %0" :: "r"(p + x) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)k; (void)y0; (void)y1;
#endif
}

/* geometry of slot s into the racer's own scalers (as sv_vp_geom) */
static int sv_rc_geom(const sdr_shm3_t *m, unsigned s, int *par_out, int *pitch_out)
{
    const sdr_shm3_slot_t *sl = &m->slot[s % SHM3_NSLOTS];
    const unsigned h = sl->h, stride = sl->stride;
    if (!(sl->fmt & SHM3_FMT_YUV) || (sl->fmt & SHM3_FMT_UI) || !(sl->fmt & SHM3_FMT_FIELD) || sl->w != SN_SRC_W ||
        h < 200u || h > SHM3_MAX_H || stride < sl->w || stride > SHM3_MAX_W) return -1;
    const int par = (sl->fmt & SHM3_FMT_PARITY) ? 1 : 0;
    const int asp = !(m->flags & 1u) ? SN_AR_169
                  : (m->scaler_mode == SHM3_SCALER_NATIVE2X && 2u * h >= 440u && 2u * h <= 540u) ? SN_AR_NATIVE2X : SN_AR_43;
    const int key = (int)h | 1 << 12 | par << 13 | asp << 14;
    if (g_rc_key[par] != key) { sn_setup(&g_rc_sn[par], (int)h, 1, par, asp); g_rc_key[par] = key; }
    g_rc_lines = (int)h;
    g_rc_pal = h > 260u;
    *par_out = par;
    *pitch_out = (int)(2u * stride);
    return key;
}

static void sv_rc_anchor_out(double a)
{
    const unsigned w = g_rc_qw;
    g_rc_q[w % RC_Q] = a;
    __atomic_store_n(&g_rc_qw, w + 1u, __ATOMIC_RELEASE);
}

static void *sv_rc_thread(void *arg)
{
    (void)arg;
    int rt = -1;
    sv_apply_rt_mode(1, &rt);
    uint32_t gen_cur = 0u, seen = 0u;
    unsigned slot_cur = 0u;
    int done = 0, k = -1, par = 0, pitch = 0, live = 0, racing = 0;
    double A = -1e18;
    while (__atomic_load_n(&g_rc_run, __ATOMIC_ACQUIRE)) {
#ifdef SYS_futex
        struct timespec fts = { 0, 10000000L };
        syscall(SYS_futex, (uint32_t *)sv_pub_word(), SV_FUTEX_WAIT, seen, &fts, NULL, 0);
#else
        usleep(500);
#endif
        seen = *sv_pub_word();
        sv_apply_rt_mode(__atomic_load_n(&g_sv_rt_want, __ATOMIC_ACQUIRE), &rt);
        const sdr_shm3_t *m = g_shm3;
        if (!m || !__atomic_load_n(&g_rc_want, __ATOMIC_ACQUIRE) || g_vp.plane < 0) {
            gen_cur = 0u; live = 0;
            __atomic_store_n(&g_rc_idle, 1, __ATOMIC_RELEASE);
            continue;
        }
        __atomic_store_n(&g_rc_idle, 0, __ATOMIC_RELEASE);
        const unsigned b = __atomic_load_n(&m->build_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
        const sdr_shm3_slot_t *sl = &m->slot[b];
        const uint32_t gen = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
        if (gen == 0u) continue;
        if (gen != gen_cur || b != slot_cur) {         /* a new field */
            gen_cur = gen; slot_cur = b; done = 0; A = -1e18;
            live = sv_rc_geom(m, b, &par, &pitch) >= 0;
            for (int i = 0; i < 3; i++) sn_cache_reset(&g_rc_cache[i]);
            racing = __atomic_load_n(&g_rc_racing, __ATOMIC_ACQUIRE) && g_rc_front >= 0;
            k = racing ? g_rc_front : g_vp.next;
        }
        if (!live) continue;
        const unsigned rr = __atomic_load_n(&sl->rows_ready, __ATOMIC_ACQUIRE);
        const int upto = sn_out_rows_ready(&g_rc_sn[par], (int)rr);
        if (upto <= done) continue;
        sv_rc_par_t pc = { &g_rc_sn[par], (const uint8_t *)m->pixels[b], pitch, k, done, upto - done };
        sv_par_dispatch(done, upto, sv_rc_par_slice, &pc, 1);
        if (__atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) != gen) { live = 0; continue; }   /* overtaken: drop it */
        if (racing) sv_rc_clean(k, done, upto);
        const double a = rc_anchor((double)sv_now_us(), done, RC_LEAD_US, g_rc_row);
        if (a > A) A = a;
        done = upto;
        if (done < SN_OUT_H) continue;
        if (!racing && !__atomic_load_n(&g_rc_setting, __ATOMIC_ACQUIRE)) {
            if (sv_vp_push(&g_vp, k) == 0) {
                __atomic_store_n(&g_rc_last_pushed, k, __ATOMIC_RELEASE);
                __atomic_add_fetch(&g_rc_pushes, 1UL, __ATOMIC_RELAXED);
            }
            g_vp.next = (k + 1) % SV_VP_NBUF;
        }
        sv_rc_anchor_out(A);
        live = 0;                                     /* finished: wait for the next field */
    }
    __atomic_store_n(&g_rc_idle, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* back to the analog mode it had before (only if our own timing is still on the panel) */
static void sv_rc_restore(void *h, const char *why)
{
    pthread_mutex_lock(&g_rc_mtx);
    if (g_rc_custom && h && g_rc_tget && g_rc_tset) {
        uint32_t cur[4] = { 0, 0, 0, 0 };
        if (g_rc_tget(h, cur) == 0 && cur[0] == g_rc_own_mode) {
            uint32_t req[4] = { g_rc_saved_mode, cur[1], cur[2], 0u };
            const int rc = g_rc_tset(h, req);
            sv_log("[rc] panel timing back to 0x%x (%s) rc=%d", g_rc_saved_mode, why, rc);
        } else sv_log("[rc] panel timing already 0x%x (%s), not touched", cur[0], why);
    }
    g_rc_custom = 0;
    pthread_mutex_unlock(&g_rc_mtx);
}

static void sv_rc_stop_racing(void)
{
    if (!__atomic_load_n(&g_rc_racing, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_rc_racing, 0, __ATOMIC_RELEASE);
    if (g_rc_front >= 0) g_vp.next = (g_rc_front + 1) % SV_VP_NBUF;   /* never stage into the buffer on the panel */
}

/* pacer: called by the vsync thread on every vsync (t: its time) */
static void sv_rc_step(void *h, long t)
{
    static int st = RC_OFF, sets = 0, n = 0, look_n = 0, bad = 0, looks = 0;
    static long since = 0L, settle_until = 0L;
    static double T = 16683.333, tcam = 0, a0 = 0, last_a = 0, phase = 0;
    static double fx[RC_OBS_FIELDS], fy[RC_OBS_FIELDS], look[RC_LOOK];
    static long idx = 0;
    static int hv_h = 0, hv_v = 0;
    static unsigned epoch = 0u;
    const double tnow = (double)t;
    if (epoch != g_rc_epoch) { epoch = g_rc_epoch; st = RC_OFF; }   /* a new plane session */
    if (!__atomic_load_n(&g_rc_want, __ATOMIC_ACQUIRE)) {
        if (st != RC_OFF) {
            sv_rc_stop_racing();
            sv_rc_restore(h, "FAST off");
            sv_log("[rc] off (was %s, %d set(s))", RC_NAMES[st], sets);
            st = RC_OFF;
        }
        g_rc_qr = __atomic_load_n(&g_rc_qw, __ATOMIC_ACQUIRE);
        return;
    }
    if (st == RC_OFF) {
        if (!sv_gl_wanted()) { st = RC_FAILED; return; }   /* display_sync=free: whole fields, zero blanks */
        st = RC_WAIT; since = 0L; sets = 0;
    }
    /* anchors of the fields finished since the last vsync */
    double an[8];
    int na = 0;
    const unsigned qw = __atomic_load_n(&g_rc_qw, __ATOMIC_ACQUIRE);
    if (qw - g_rc_qr > RC_Q) g_rc_qr = qw - RC_Q;
    while (g_rc_qr != qw && na < 8) an[na++] = g_rc_q[g_rc_qr++ % RC_Q];

    if (st == RC_WAIT) {                       /* display-hook's analog mode on for 1.5 s, the detail readable */
        static unsigned tick = 0u;
        if (++tick % 30u) return;
        uint32_t cur[4] = { 0, 0, 0, 0 };
        if (!g_rc_tget || g_rc_tget(h, cur) != 0 || !(cur[0] == 0x780u || cur[0] == 0x78du) || !g_rc_lines) {
            since = 0L; return;
        }
        if (!since) since = t;
        if (t - since < 1500000L) return;
        memset(g_rc_detail, 0, sizeof g_rc_detail);
        if (!g_rc_dget || !g_rc_dset || !g_rc_out || !g_rc_wait || g_rc_dget(h, g_rc_detail) != 0 || g_rc_detail[0] < 100000u ||
            g_rc_detail[1] != 1920u || g_rc_detail[6] != 1080u || g_rc_detail[4] < 2000u || g_rc_detail[9] < 1100u) {
            sv_log("[rc] panel detail timing unreadable or unknown (%u kHz %u/%u %u/%u): FAST = whole fields",
                   g_rc_detail[0], g_rc_detail[1], g_rc_detail[4], g_rc_detail[6], g_rc_detail[9]);
            st = RC_FAILED; return;
        }
        g_rc_saved_mode = cur[0];
        T = g_rc_pal ? 20000.0 : 1e6 * 1001.0 / 60000.0;
        g_rc_row = rc_in_row_us(g_rc_lines, g_rc_pal);
        sv_log("[rc] observing: mode 0x%x, detail %u kHz h %u/%u/%u/%u v %u/%u/%u/%u, field %d lines", cur[0],
               g_rc_detail[0], g_rc_detail[1], g_rc_detail[2], g_rc_detail[3], g_rc_detail[4], g_rc_detail[6],
               g_rc_detail[7], g_rc_detail[8], g_rc_detail[9], g_rc_lines);
        n = 0; idx = 0;
        st = RC_OBSERVE;
        return;
    }
    if (st == RC_OBSERVE) {                    /* field index from the anchors' spacing, then a line through them */
        for (int i = 0; i < na && n < RC_OBS_FIELDS; i++) {
            if (n == 0) { a0 = last_a = an[i]; idx = 0; }
            else {
                const long d = lround((an[i] - last_a) / T);
                if (d < 1 || d > 30) { n = 0; continue; }          /* a gap or a hiccup: start again */
                idx += d; last_a = an[i];
            }
            fx[n] = (double)idx; fy[n] = an[i] - a0 - idx * T; n++;
        }
        if (n < RC_OBS_FIELDS) return;
        /* blocks of RC_LOOK: the 3rd largest residual (two late fields of 30 may tear), one point each */
        double bx[RC_OBS_FIELDS / RC_LOOK], by[RC_OBS_FIELDS / RC_LOOK], tmp[RC_LOOK];
        const int nb = RC_OBS_FIELDS / RC_LOOK;
        for (int j = 0; j < nb; j++) {
            for (int i = 0; i < RC_LOOK; i++) tmp[i] = -fy[j * RC_LOOK + i];
            by[j] = -rc_kth(tmp, RC_LOOK, 2);
            bx[j] = fx[j * RC_LOOK + RC_LOOK / 2];
        }
        double s = 0, c = 0;
        if (rc_fit(bx, by, nb, &s, &c) != 0) { n = 0; return; }
        tcam = T + s;
        const double tnom = g_rc_pal ? 20000.0 : 1e6 * 1001.0 / 60000.0;
        const double ppm_nom = (tcam / tnom - 1.0) * 1e6;
        double max_res = 0.0;
        for (int j = 0; j < nb; j++) {
            const double r = fabs(by[j] - (c + s * bx[j]));
            if (r > max_res) max_res = r;
        }
        /* Reject unlocked/free-running fits (e.g. saturated/lost VTX) so we never blink the OLED on noise. */
        if (fabs(ppm_nom) > 300.0 || max_res > 1500.0) {
            sv_log("[rc] unstable field cadence (%+.1f ppm, res %.0fus): waiting for clean lock", ppm_nom, max_res);
            n = 0; return;
        }
        const double want = tcam * (1.0 + RC_SLOWER);
        const double ppm = rc_pick_hv(want, g_rc_detail[0] / 1000.0, rc_in_row_us(g_rc_lines, g_rc_pal), &hv_h, &hv_v);
        phase = a0 + c + (double)idx * tcam;    /* anchor to latest field (not 600 fields ago) */
        T = tcam;
        sv_log("[rc] camera field %.3f us (%+.1f ppm vs nominal, res %.0fus) -> panel h %d v %d (%.3f us, +%.1f ppm), row %.3f us",
               tcam, ppm_nom, max_res, hv_h, hv_v,
               rc_period_us(hv_h, hv_v, g_rc_detail[0] / 1000.0), ppm + RC_SLOWER * 1e6, rc_row_us(hv_h, g_rc_detail[0] / 1000.0));
        st = RC_SET;
        return;
    }
    if (st == RC_SET) {                        /* stop, set, and start so that the first vsync lands on an anchor */
        if (sets >= RC_SETS) {
            sv_rc_stop_racing();
            sv_rc_restore(h, "gave up");
            sv_log("[rc] gave up after %d set(s): whole fields", sets);
            st = RC_FAILED; return;
        }
        const double pix = g_rc_detail[0] / 1000.0, per = rc_period_us(hv_h, hv_v, pix);
        uint32_t w[64], old[64];
        memcpy(w, g_rc_detail, sizeof w);
        w[4] = (uint32_t)hv_h; w[9] = (uint32_t)hv_v; w[7] = (uint32_t)hv_v - 16u; w[8] = (uint32_t)hv_v - 14u;
        int rt = 0, rc = 0, tries = 0, fast = 0;
        double missed = 0, first = 0;
        __atomic_store_n(&g_rc_setting, 1, __ATOMIC_RELEASE);
        sv_apply_rt_mode(1, &rt);
        pthread_mutex_lock(&g_rc_mtx);
        do {
            memset(old, 0, sizeof old);
            if (g_rc_dget(h, old) != 0 || old[4] < 2000u || old[9] < 1000u) { rc = -1; break; }
            const int same = old[4] == w[4] && old[9] == w[9];
            const double D = rc_period_us((int)old[4], (int)old[9], pix) +
                             (fast ? RC_START_FAST_US : same ? RC_START_US : RC_START_NEW_US);
            g_rc_wait(h);                           /* stop right after a vsync */
            if ((rc = g_rc_out(h, 0)) != 0 || (rc = g_rc_dset(h, w)) != 0) break;
            g_rc_custom = 1;
            const double soon = (double)sv_now_us() + 300.0;
            const double tstart = soon + rc_mod(phase + RC_MARGIN_US - D - soon, per);
            for (double d; (d = tstart - (double)sv_now_us()) > 0;) if (d > 200) usleep((useconds_t)(d - 100));
            for (int i = 0; i < 5 && (rc = g_rc_out(h, 1)) != 0; i++) usleep(2000);
            if (rc != 0) break;
            double e[RC_SYNCS];
            int ne = 0;
            g_rc_wait(h);                           /* the first one is not always one */
            for (int i = 0; i < 2 * RC_SYNCS && ne < RC_SYNCS; i++)
                if (g_rc_wait(h) == 0) e[ne++] = rc_wrap((double)sv_now_us() - phase - RC_MARGIN_US, per);
            if (ne < RC_SYNCS) { rc = -1; break; }
            missed = rc_kth(e, ne, ne / 2);         /* > 0: later than wanted */
            if (!tries) first = missed;
            const double took = D - rc_period_us((int)old[4], (int)old[9], pix) + missed;
            fast = fabs(rc_wrap(took - RC_START_FAST_US, per)) < 300.0;   /* the next start rather alike */
            tries++;
        } while (tries < RC_STARTS &&
                 (missed < -400.0 || (missed > 900.0 && (tries < 2 || missed > 2500.0))));
        uint32_t cur[4] = { 0, 0, 0, 0 };
        if (rc == 0 && g_rc_tget(h, cur) == 0) g_rc_own_mode = cur[0];
        pthread_mutex_unlock(&g_rc_mtx);
        sv_apply_rt_mode(0, &rt);
        if (rc != 0) g_rc_out(h, 1);                /* never leave the panel off */
        __atomic_store_n(&g_rc_setting, 0, __ATOMIC_RELEASE);
        sets++;
        g_rc_row = rc_row_us(hv_h, pix);
        sv_log("[rc] set %d: h %d v %d rc=%d, %d start(s), vsync %.0fus after the wanted one (first %.0fus), mode 0x%x",
               sets, hv_h, hv_v, rc, tries, missed, first, cur[0]);
        if (rc != 0) { st = RC_FAILED; sv_rc_restore(h, "set failed"); return; }
        settle_until = sv_now_us() + 600000L;
        look_n = 0;
        st = RC_SETTLE;
        return;
    }
    if (st == RC_SETTLE) { if (t >= settle_until) { look_n = 0; st = RC_VERIFY; } return; }
    if (st == RC_VERIFY || st == RC_RACE) {
        /* e = vsync - anchor for each field: >= 0 every row on time (e is extra latency), < -RC_LEAD_US torn */
        const double per = rc_period_us(hv_h, hv_v, g_rc_detail[0] / 1000.0);
        for (int i = 0; i < na && look_n < RC_LOOK; i++) look[look_n++] = rc_wrap(tnow - an[i], per);
        if (look_n < RC_LOOK) return;
        look_n = 0;
        double srt[RC_LOOK], sum = 0;
        int tears = 0;
        for (int i = 0; i < RC_LOOK; i++) { srt[i] = look[i]; sum += look[i]; if (look[i] < -RC_LEAD_US) tears++; }
        const double e3 = rc_kth(srt, RC_LOOK, 2), emax = srt[RC_LOOK - 1];
        double drift = 0, dc = 0;                /* us per field: e over the look (look[] still in field order) */
        { double ix[RC_LOOK]; for (int i = 0; i < RC_LOOK; i++) ix[i] = i; rc_fit(ix, look, RC_LOOK, &drift, &dc); }
        const double pmeas = g_vs_period_x16 / 16.0;
        if (st == RC_VERIFY) {
            if (e3 >= -300.0 && e3 <= RC_FAR_US) {
                g_rc_front = g_rc_last_pushed;
                __atomic_store_n(&g_rc_racing, 1, __ATOMIC_RELEASE);
                sv_log("[rc] racing: vsync %.0fus after the tightest anchor (3rd), mean %.0fus, after %d set(s)",
                       e3, sum / RC_LOOK, sets);
                st = RC_RACE; bad = 0; looks = 0;
                return;
            }
            phase = tnow - e3;                       /* where the anchors are now (3rd latest), then start again */
            sv_log("[rc] vsync landed %.0fus off the anchors (drift %+.1fus/field, panel %.1fus vs set %.1fus): set again",
                   e3, drift, pmeas, per);
            st = RC_SET;
            return;
        }
        looks++;
        if (looks % 4 == 0) {                    /* display-hook switched the standard: our timing is gone */
            uint32_t cur[4] = { 0, 0, 0, 0 };
            if (g_rc_tget(h, cur) == 0 && cur[0] != g_rc_own_mode) {
                sv_log("[rc] panel mode 0x%x is not ours any more: observe again", cur[0]);
                sv_rc_stop_racing();
                g_rc_custom = 0;
                st = RC_WAIT; since = 0L;
                return;
            }
        }
        if (looks % 16 == 1)
            sv_log("[rc] racing: lead e3 %.0fus mean %.0fus max %.0fus, torn fields %d/%d, drift %+.1fus/field, panel %.1fus",
                   e3, sum / RC_LOOK, emax, tears, RC_LOOK, drift, pmeas);
        bad = (e3 < -RC_LEAD_US || e3 > RC_FAR_US) ? bad + 1 : 0;
        if (bad >= 3) {
            sv_log("[rc] drifted (e3 %.0fus): set again", e3);
            sv_rc_stop_racing();
            phase = tnow - e3;                   /* the anchors now: e3 before this vsync */
            if (looks > 600) sets = 0;           /* 5 min of racing since the last set: a drift, not a failure */
            st = RC_SET;
        }
    }
}

static void sv_rc_start(void)
{
    __atomic_store_n(&g_rc_want, 1, __ATOMIC_RELEASE);
    if (g_rc_run) return;
    g_rc_qr = g_rc_qw;
    g_rc_racing = 0; g_rc_front = -1; g_rc_last_pushed = -1; g_rc_pushes = 0UL;
    g_rc_key[0] = g_rc_key[1] = -1;
    __atomic_store_n(&g_rc_run, 1, __ATOMIC_RELEASE);
    if (pthread_create(&g_rc_thr, NULL, sv_rc_thread, NULL) != 0) {
        g_rc_run = 0;
        __atomic_store_n(&g_rc_want, 0, __ATOMIC_RELEASE);
        sv_log("[rc] racer thread failed: FAST off");
    } else sv_log("[rc] FAST: racer on");
}

/* FAST -> another preset: the racer lets go of the buffers before the worker pushes again */
static void sv_rc_leave(void)
{
    if (!__atomic_load_n(&g_rc_want, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_rc_want, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < 60 && !__atomic_load_n(&g_rc_idle, __ATOMIC_ACQUIRE); i++) usleep(500);
    sv_rc_stop_racing();                          /* the pacer restores the panel at its next vsync */
}

static void sv_rc_shutdown(void)
{
    __atomic_store_n(&g_rc_want, 0, __ATOMIC_RELEASE);
    if (g_rc_run) {
        __atomic_store_n(&g_rc_run, 0, __ATOMIC_RELEASE);
        pthread_join(g_rc_thr, NULL);
    }
    sv_rc_stop_racing();
    sv_rc_restore(g_vp.disp, "plane closed");
    __atomic_add_fetch(&g_rc_epoch, 1u, __ATOMIC_ACQ_REL);
}

static void *sv_worker_main(void *arg)
{
    (void)arg;
    int worker_rt = -1;
    __atomic_store_n(&g_sv_rt_want, 0, __ATOMIC_RELEASE);
    sv_apply_rt_mode(0, &worker_rt);
    sleep(3); /* allow dji_glasses + display-hook to settle */
    g_repush = (int (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_repush");
    g_push_sync = (int (*)(void (*)(void *), void *))dlsym(RTLD_DEFAULT, "odji_display_hook_push_sync");
    g_push_flip = (int (*)(void (*)(uint32_t *, int, void *), void *))dlsym(RTLD_DEFAULT, "odji_display_hook_push_flip");
    g_flip_gen_fn = (uint32_t (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_flip_gen");
    g_stage_back = (int (*)(void (*)(uint32_t *, uint32_t, void *), void *))dlsym(RTLD_DEFAULT, "odji_display_hook_stage_back");
    if (!g_flip_gen_fn) g_stage_back = NULL;
    g_set_sdr_pre_push = (void (*)(void (*)(void)))dlsym(RTLD_DEFAULT, "odji_display_hook_set_sdr_pre_push");
    g_notify_analog_present = (void (*)(uint64_t, int, int, int))dlsym(RTLD_DEFAULT, "odji_display_hook_notify_analog_present");
    g_get_active_surf = (uint32_t *(*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_get_active_surface");
    if (g_set_sdr_pre_push) {
        g_set_sdr_pre_push(sv_pre_push);
        sv_log("registered lock-free sdr pre-push hook (push_flip=%p push_sync=%p genlock=%p act=%p)",
               (void *)g_push_flip, (void *)g_push_sync, (void *)g_notify_analog_present, (void *)g_get_active_surf);
    }
    for (int b = 0; b < 2; b++) {
        if (posix_memalign((void **)&g_framebuf[b], 64, SV_FRAME_BYTES) != 0) g_framebuf[b] = NULL;
        if (posix_memalign((void **)&g_popup_fb[b], 64, (size_t)SV_POP_W * (size_t)SV_POP_H * 4u) != 0) g_popup_fb[b] = NULL;
    }
    sv_par_init();
    sv_resolve_menu_api();
    sv_resolve_battery_api();
    int ns = sv_find_surfaces();
    sv_log("online: surfaces=%d par3=%d repush=%p push_sync=%p fb0=%p fb1=%p",
           ns, g_par_alive, (void *)g_repush, (void *)g_push_sync, (void *)g_framebuf[0], (void *)g_framebuf[1]);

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
    int prev_dy1 = 0;
    int pillar_cleared = 0;
    uint32_t prev_layout_flags = 0xffffffffu;
    unsigned long last_stock_gen = 0;
    long last_hk_us = 0;
    long t_wake_us = 0;
    long perf_sum_wake_us = 0, perf_wake_cnt = 0, perf_sum_pre_us = 0, perf_pre_cnt = 0;
    unsigned long perf_seq_gaps = 0, perf_torn = 0;
    unsigned long perf_lat_hist[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    unsigned long perf_stock0 = __atomic_load_n(&g_stock_push_gen, __ATOMIC_RELAXED);
    unsigned long perf_pp0 = __atomic_load_n(&g_prepush_blits, __ATOMIC_RELAXED);
    unsigned long perf_ppus0 = __atomic_load_n(&g_prepush_us_sum, __ATOMIC_RELAXED);
    int32_t hud_sig_shown = -1000000;
    long last_frame_ms = 0L;
    long last_vp_ui_us = 0L;

    while (g_run) {
        /* If a committed frame is waiting, present it FIRST and defer housekeeping syscalls
         * to <= 50 Hz so poll/stat overhead never adds wake-to-push jitter. */
        long hk_now_us = sv_now_us();
        int frame_pending = (video_active && !popup_active && sv_shm_mapped() &&
                             sv_pub_seq() != g_pub_seen);
        if (!frame_pending || hk_now_us - last_hk_us >= 20000L) {
        last_hk_us = hk_now_us;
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
                __atomic_store_n(&g_video_live, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_fb_valid, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_fb_has_menu, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_fb_direct_live, 0, __ATOMIC_RELEASE);
                if (g_notify_analog_present) g_notify_analog_present(0ULL, 0, 0, 0);
                sv_restore_video_bg();
                video_active = 0;
                last_seq = 0;
                last_menu_ver = 0;
                prev_my0 = prev_my1 = 0;
            }
            if (!popup_active) {
                sv_save_popup_bg();
                popup_active = 1;
            }
            /* Render popup into lock-free back buffer (zero DMA-BUF reads!), then sync push */
            int pback = (__atomic_load_n(&g_popup_front, __ATOMIC_ACQUIRE) ^ 1) & 1;
            if (g_popup_fb[pback] && g_pop_have[0] && g_pop_bak[0]) {
                memcpy(g_popup_fb[pback], g_pop_bak[0], (size_t)SV_POP_W * (size_t)SV_POP_H * 4u);
                sv_draw_popup(g_popup_fb[pback], SV_POP_W, SV_POP_H, &pop);
                __atomic_store_n(&g_popup_front, pback, __ATOMIC_RELEASE);
                __atomic_store_n(&g_popup_ready, 1, __ATOMIC_RELEASE);
                if (g_push_sync) {
                    g_push_sync(sv_sync_popup_cb, g_popup_fb[pback]);
                } else {
                    sv_sync_popup_cb(g_popup_fb[pback]);
                    if (g_repush) g_repush();
                }
            } else {
                for (int i = 0; i < g_nsurf; i++) {
                    sv_draw_popup(g_surfs[i], SV_FRAME_W, SV_FRAME_H, &pop);
                }
                if (g_repush) g_repush();
            }
            usleep(30000); /* 33 Hz smooth progress bar update */
            continue;
        } else if (popup_active) {
            __atomic_store_n(&g_popup_ready, 0, __ATOMIC_RELEASE);
            sv_restore_popup_bg();
            popup_active = 0;
        }

        /* 2. Explicitly disabled -> restore stock surface */
        if (sv_file_exists(SV_DISABLE_FLAG)) {
            if (video_active) {
                __atomic_store_n(&g_video_live, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_fb_valid, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_fb_has_menu, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_fb_direct_live, 0, __ATOMIC_RELEASE);
                if (g_notify_analog_present) g_notify_analog_present(0ULL, 0, 0, 0);
                sv_restore_video_bg();
                video_active = 0;
                last_seq = 0;
                last_menu_ver = 0;
                prev_my0 = prev_my1 = 0;
            }
            usleep(50000);
            continue;
        }
        } /* housekeeping gate */

        /* 3. Live full-screen 3x NEON Analog FPV video from zero-copy mmap() SHM
         *    + 3-thread dirty-band beam-racing blit + lock-free menu compositing */
        int seq_changed = 0;
        uint32_t cur_seq = 0;
        uint64_t frame_ts_us = 0ULL;
        uint32_t shm_flags = 8u;
        g3h_params_t hud_params;
        int dirty_y0 = 0, dirty_y1 = (int)SV_CANVAS_H;
        const uint32_t *src_px = (g_nsurf > 0 && g_framebuf[0] && g_framebuf[1])
                                     ? sv_poll_video(last_seq, &cur_seq, &frame_ts_us,
                                                     &dirty_y0, &dirty_y1, &shm_flags,
                                                     &hud_params, &seq_changed)
                                     : NULL;
        /* Frozen daemon: poll still returns the last slot, so require a new commit_seq.
         * Longer window + menu exemption so a brief commit pause never tears live video
         * down (O03: that unmapped shm, hid the menu and double-blanked the panel). */
        int stale = video_active && !seq_changed && !sv_file_exists(SV_ANALOG_ON) && sv_now_ms() - last_frame_ms >= 2000L;
        if (src_px && (video_active ? !stale : seq_changed)) {
            if (seq_changed || !g_cur_scl) last_frame_ms = sv_now_ms(); /* UI cards: commit-driven, exempt */
            /* +-1 dB hysteresis: RSSI jitter must not re-render HUD sprite every field */
            if (hud_params.sig_db - hud_sig_shown <= 1 && hud_sig_shown - hud_params.sig_db <= 1)
                hud_params.sig_db = hud_sig_shown;
            else
                hud_sig_shown = hud_params.sig_db;
            int hud_done = 0;
            if (!video_active) {
                pthread_mutex_lock(&g_hud_mtx);
                g3h_update_cache(&g_hud_cache, &hud_params);
                pthread_mutex_unlock(&g_hud_mtx);
                hud_done = 1;
                sv_save_video_bg();
                g_vp_failed = 0;        /* each video session may try the VIDEO plane once */
                video_active = 1;
                __atomic_store_n(&g_video_live, 1, __ATOMIC_RELEASE);
                last_seq = 0;
                last_menu_ver = 0;
                seq_changed = 1;
                dirty_y0 = 0;
                dirty_y1 = (int)SV_CANVAS_H;
                pillar_cleared = 0;
                prev_layout_flags = 0xffffffffu;
                g_last_blit_surf = NULL;
                prev_my0 = prev_my1 = 0;
                prev_dy1 = 0;
                last_stock_gen = __atomic_load_n(&g_stock_push_gen, __ATOMIC_RELAXED);
                perf_win_start_us = sv_now_us();
                perf_frames = 0;
            }
            unsigned long cur_menu_ver = g_menu_ver ? g_menu_ver() : 0UL;
            if (!seq_changed && video_active && g_cur_scl && cur_menu_ver == 0UL && prev_my1 == 0 && !g_vp_live) {
                sv_try_stage(shm_flags); /* scale decoded strips 0..2 into back buffer now */
            } else if (!seq_changed && video_active && g_vp_live && !g_rc_want) {
                sv_vp_try_stage(shm_flags);   /* HYBRID: same, into the next NV12 buffer */
            }
            if (seq_changed || cur_menu_ver != last_menu_ver) {
                if (perf_frames == 0UL) perf_win_start_us = sv_now_us();
                int menu_just_toggled = ((cur_menu_ver != 0UL) != (last_menu_ver != 0UL));
                uint32_t seq_gap = (last_seq != 0u && cur_seq > last_seq) ? (cur_seq - last_seq) : 1u;
                last_seq = cur_seq;
                last_menu_ver = cur_menu_ver;

                long t0 = sv_now_us();
                long t1 = t0, t2 = t0, t3 = t0;
                int used_single = 0;
                /* HYBRID: the field goes to the VIDEO plane; the UI plane only needs a push for the HUD (5 Hz),
                 * the menu, a layout change or the switch between planes. */
                int vp_ui_full = 0, vp_release = 0;
                static long last_yuv_us = 0L;
                if (seq_changed && g_shm3) {
                    const int want = (g_shm3->slot[g_cur_slot % SHM3_NSLOTS].fmt & SHM3_FMT_YUV) != 0u;
                    const int fast = want && g_shm3->present_mode == SHM3_PRESENT_RACE;
                    static int yuv_run = 0;     /* noise decodes a picture field now and then: open once they dominate */
                    yuv_run = want ? (yuv_run < 16 ? yuv_run + 1 : 16) : (yuv_run > 0 ? yuv_run - 1 : 0);
                    if (want && (g_vp.plane >= 0 || yuv_run >= 8) && sv_vp_start() && fast) {
                        sv_rc_start();          /* FAST: the racer thread presents (sv_rc_thread) */
                        if ((__atomic_load_n(&g_rc_pushes, __ATOMIC_ACQUIRE) || g_rc_racing) && !g_vp_live) {
                            __atomic_store_n(&g_vp_live, 1, __ATOMIC_RELEASE);
                            vp_ui_full = 1;
                        }
                    } else if (want && g_vp.plane >= 0) {
                        sv_rc_leave();
                        if (sv_vp_present(g_shm3, g_cur_slot, g_cur_gen, shm_flags) == 0) {
                            if (!g_vp_live) { __atomic_store_n(&g_vp_live, 1, __ATOMIC_RELEASE); vp_ui_full = 1; }
                        } else if (g_vp.pushes == 0UL && g_vp.push_err >= 5UL) {
                            sv_log("[vp] video plane push keeps failing: ARGB fallback");
                            g_vp_failed = 1;
                            vp_release = 1;
                        }
                    } else if ((g_vp.plane >= 0 || g_vp_live) && t0 - last_yuv_us > 2500000L) {
                        vp_release = 1;             /* preset back to QUALITY: opaque UI first, then release */
                    }                               /* (keep plane across brief RF/saturation hiccups to avoid black flashes) */
                    if (want) last_yuv_us = t0;
                    if (vp_release && g_vp_live) { __atomic_store_n(&g_vp_live, 0, __ATOMIC_RELEASE); vp_ui_full = 1; }
                    if (vp_ui_full) {
                        pillar_cleared = 0;
                        g_last_blit_surf = NULL;
                        dirty_y0 = 0;
                        dirty_y1 = (int)SV_CANVAS_H;
                    }
                }
                const int vp_skip_ui = g_vp_live && !vp_ui_full && seq_changed && cur_menu_ver == 0UL &&
                                       prev_my1 == 0 && !menu_just_toggled && t0 - last_vp_ui_us < 200000L;
                if (g_vp_live && !vp_skip_ui) last_vp_ui_us = t0;
                if (vp_skip_ui) {
                    __atomic_store_n(&g_sv_rt_want, 1, __ATOMIC_RELEASE);
                    sv_apply_rt_mode(1, &worker_rt);
                    t1 = t2 = t3 = sv_now_us();
                } else if (cur_menu_ver == 0UL && prev_my1 == 0 && seq_changed && !menu_just_toggled) {
                    __atomic_store_n(&g_sv_rt_want, 1, __ATOMIC_RELEASE);
                    sv_apply_rt_mode(1, &worker_rt);
                    __atomic_store_n(&g_fb_has_menu, 0, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_fb_direct_live, 1, __ATOMIC_RELEASE);
                    sv_direct_ctx_t dctx;
                    dctx.src_px = src_px;
                    dctx.dirty_y0 = dirty_y0;
                    dctx.dirty_y1 = dirty_y1;
                    dctx.extra_y0 = 0;
                    dctx.extra_y1 = 0;
                    if (seq_gap == 2u) {
                        if (prev_dy1 > 0 && prev_dy1 < dirty_y0) {
                            dctx.dirty_y0 = prev_dy1;
                        } else if (prev_dy1 > 0 && prev_dy1 < (int)SV_CANVAS_H && dirty_y0 == 0) {
                            dctx.extra_y0 = prev_dy1;
                            dctx.extra_y1 = (int)SV_CANVAS_H;
                        } else {
                            dctx.dirty_y0 = 0;
                            dctx.dirty_y1 = (int)SV_CANVAS_H;
                        }
                    } else if (seq_gap > 2u) {
                        dctx.dirty_y0 = 0;
                        dctx.dirty_y1 = (int)SV_CANVAS_H;
                    }
                    uint32_t layout_flags = (shm_flags & (1u | 16u | 32u | 64u | (3u << 10) | (1u << 15) | (3u << 16))) |
                                            (g_shm3 ? ((g_shm3->scaler_mode & 3u) << 24) : 0u);
                    if (layout_flags != prev_layout_flags) {
                        pillar_cleared = 0;
                        prev_layout_flags = layout_flags;
                    }
                    dctx.shm_flags = shm_flags;
                    dctx.pillar_cleared = &pillar_cleared;
                    dctx.used_single = 0;
                    dctx.blit_end_us = t0;
                    dctx.scl = g_cur_scl;
                    dctx.stage_y0 = 0;
                    dctx.stage_surf = NULL;
                    dctx.stage_fgen = 0u;
                    dctx.staged_used = 0;
                    if (sv_stage_matches_commit()) {
                        dctx.stage_y0 = g_stc.done;
                        dctx.stage_surf = g_stc.surf;
                        dctx.stage_fgen = g_stc.fgen;
                    }
                    memset(&g_stc, 0, sizeof g_stc);
                    if (g_push_flip) {
                        const long fts = g_shm3 ? (long)g_shm3->frame_ts_us : 0L;   /* the commit shown now */
                        g_push_flip(sv_sync_direct_flip_cb, &dctx);
                        if (fts) {   /* [lat] every 256 flips: daemon commit -> flip returned, and DJI's push_frame */
                            static long s_c2f, s_push, s_max;
                            static int s_n;
                            const long tf = sv_now_us(), c2f = tf - fts;
                            s_c2f += c2f;
                            s_push += tf - dctx.blit_end_us;
                            if (c2f > s_max) s_max = c2f;
                            if (++s_n == 256) {
                                sv_log("[lat] buf2flip_us=%ld (max %ld) push_us=%ld over %d flips",
                                       s_c2f / s_n, s_max, s_push / s_n, s_n);
                                s_c2f = s_push = s_max = 0;
                                s_n = 0;
                            }
                        }
                    } else if (g_push_sync) {
                        g_push_sync(sv_sync_direct_cb, &dctx);
                    } else {
                        sv_sync_direct_cb(&dctx);
                        if (g_repush) g_repush();
                    }
                    used_single = dctx.used_single;
                    if (dctx.staged_used) __atomic_add_fetch(&g_staged_commits, 1UL, __ATOMIC_RELAXED);
                    if (g_cur_scl && g_last_blit_surf && !g_vp_live)
                        sv_black_probe(g_last_blit_surf, g_cur_scl, dctx.staged_used ? 1 : 0);
                    prev_dy1 = dirty_y1;
                    t1 = t2 = t3 = (dctx.blit_end_us >= t0) ? dctx.blit_end_us : sv_now_us();
                } else {
                    __atomic_store_n(&g_sv_rt_want, 0, __ATOMIC_RELEASE);
                    sv_apply_rt_mode(0, &worker_rt);
                    pillar_cleared = 0;
                    int front = __atomic_load_n(&g_fb_front, __ATOMIC_ACQUIRE) & 1;
                    int back = front ^ 1;
                    uint32_t *dst_fb = g_framebuf[back];
                    unsigned long cur_stock_gen = __atomic_load_n(&g_stock_push_gen, __ATOMIC_RELAXED);
                    int stock_ticked = (cur_stock_gen != last_stock_gen);
                    last_stock_gen = cur_stock_gen;

                    const sv_scaler_t *mscl = NULL;
                    if (g_cur_scl && g_shm3) {
                        sv_scaler_prepare(&g_scl_menu, g_shm3, g_cur_slot, shm_flags);
                        mscl = &g_scl_menu;
                    }
                    sv_up_par_t upctx = { dst_fb, src_px, mscl };
                    sv_par_dispatch(0, (int)SV_CANVAS_H, sv_up_par_slice, &upctx, 0);
                    pthread_mutex_lock(&g_hud_mtx);
                    if (mscl) g3h_blend_band_inplace(&g_hud_cache, dst_fb, 0, (int)SV_FRAME_H);
                    else      g3h_composite_band(&g_hud_cache, &dst_fb, 1, src_px, 0, (int)SV_CANVAS_H);
                    pthread_mutex_unlock(&g_hud_mtx);
                    t1 = sv_now_us();

                    int mx = 0, my = 0, mw = 0, mh = 0;
                    int menu_drawn = 0;
                    int new_my0 = 0, new_my1 = 0;
                    if (cur_menu_ver != 0UL && g_menu_composite_rect) {
                        if (g_menu_composite_rect(dst_fb, SV_FRAME_W, &mx, &my, &mw, &mh)) {
                            new_my0 = my < 0 ? 0 : my;
                            new_my1 = my + mh > SV_FRAME_H ? SV_FRAME_H : my + mh;
                            menu_drawn = 1;
                        }
                    } else if (cur_menu_ver != 0UL && g_menu_composite) {
                        if (g_menu_composite(dst_fb, SV_FRAME_W)) {
                            new_my0 = 0;
                            new_my1 = SV_FRAME_H;
                            menu_drawn = 1;
                        }
                    }
                    t2 = sv_now_us();

                    /* Publish completed frame atomically BEFORE DMA-BUF copy so sv_pre_push()
                     * immediately sees the fresh composited frame with ZERO locks! */
                    __atomic_store_n(&g_fb_front, back, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_fb_has_menu, menu_drawn, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_fb_direct_live, menu_drawn ? 0 : 1, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_fb_valid, 1, __ATOMIC_RELEASE);

                    /* Choose DMA-BUF copy span */
                    int copy_y0 = 0, copy_y1 = SV_FRAME_H;
                    if (!seq_changed && !menu_just_toggled && !stock_ticked &&
                        prev_my1 > prev_my0 && new_my1 > new_my0) {
                        copy_y0 = (new_my0 < prev_my0) ? new_my0 : prev_my0;
                        copy_y1 = (new_my1 > prev_my1) ? new_my1 : prev_my1;
                    }
                    prev_my0 = new_my0;
                    prev_my1 = new_my1;

                    sv_copy_ctx_t cctx;
                    cctx.src = dst_fb;
                    cctx.surfs = g_surfs;
                    cctx.nsurf = g_nsurf;
                    cctx.y0 = copy_y0;
                    cctx.y1 = copy_y1;
                    cctx.used_single = 0;
                    if (g_push_flip) {
                        g_push_flip(sv_sync_copy_flip_cb, &cctx);
                    } else if (g_push_sync) {
                        g_push_sync(sv_sync_copy_cb, &cctx);
                    } else {
                        sv_sync_copy_cb(&cctx);
                        if (g_repush) g_repush();
                    }
                    used_single = cctx.used_single;
                    t3 = sv_now_us();
                }
                if (vp_release) sv_vp_stop();
                long t4 = sv_now_us();
                if (g_notify_analog_present) {
                    /* Only drive OLED genlock phase slew when CVBS sync is genuinely locked! */
                    g_notify_analog_present((uint64_t)t4,
                                            (shm_flags & 4u) ? 1 : 0,
                                            1,
                                            ((shm_flags & 8u) && hud_params.cvbs_ok) ? 1 : 0);
                }

                long tot = t4 - t0;
                perf_sum_up_us += (t1 - t0);
                perf_sum_menu_us += (t2 - t1);
                perf_sum_dma_us += (t3 - t2);
                perf_sum_repush_us += (t4 - t3);
                if (frame_ts_us > 0ULL && (uint64_t)t4 >= frame_ts_us) {
                    long lat = (long)((uint64_t)t4 - frame_ts_us);
                    if (lat < 500000L) {
                        perf_sum_lat_us += lat; perf_lat_cnt++;
                        int hb = (lat < 2000L) ? 0 : (lat < 4000L) ? 1 : (lat < 6000L) ? 2 :
                                 (lat < 8000L) ? 3 : (lat < 12000L) ? 4 : (lat < 16000L) ? 5 :
                                 (lat < 25000L) ? 6 : 7;
                        perf_lat_hist[hb]++;
                    }
                }
                if (t_wake_us > 0L && t0 >= t_wake_us && t0 - t_wake_us < 100000L) {
                    perf_sum_pre_us += t0 - t_wake_us; perf_pre_cnt++;
                    if (frame_ts_us > 0ULL && (uint64_t)t_wake_us >= frame_ts_us &&
                        (uint64_t)t_wake_us - frame_ts_us < 100000ULL) {
                        perf_sum_wake_us += (long)((uint64_t)t_wake_us - frame_ts_us); perf_wake_cnt++;
                    }
                }
                t_wake_us = 0L;
                if (seq_gap > 1u) perf_seq_gaps += seq_gap - 1u;
                if (seq_changed && g_shm &&
                    __atomic_load_n(&g_shm->seq, __ATOMIC_ACQUIRE) - cur_seq >= 2u) {
                    perf_torn++;
                }
                if (seq_changed && g_shm3 &&
                    __atomic_load_n(&g_shm3->slot[g_cur_slot].gen, __ATOMIC_ACQUIRE) != g_cur_gen) {
                    perf_torn++;
                }
                if (tot > perf_max_tot_us) perf_max_tot_us = tot;
                if (++perf_frames >= 120UL) {
                    static char perf_msg[512];
                    long win_us = t4 - perf_win_start_us;
                    long fps_x10 = (win_us > 0) ? (1200000000L / win_us) : 0L;
                    long avg_lat = perf_lat_cnt ? (perf_sum_lat_us / perf_lat_cnt) : 0L;
                    static const int hb_ms[8] = { 2, 4, 6, 8, 12, 16, 25, 999 };
                    unsigned long p95_need = (unsigned long)perf_lat_cnt - (unsigned long)perf_lat_cnt / 20UL;
                    unsigned long acc = 0UL;
                    int p95_ms = 0;
                    for (int k = 0; k < 8; k++) {
                        acc += perf_lat_hist[k];
                        if (acc >= p95_need && perf_lat_cnt > 0) { p95_ms = hb_ms[k]; break; }
                    }
                    unsigned long st_now = __atomic_load_n(&g_stock_push_gen, __ATOMIC_RELAXED);
                    unsigned long pp_now = __atomic_load_n(&g_prepush_blits, __ATOMIC_RELAXED);
                    unsigned long ppus_now = __atomic_load_n(&g_prepush_us_sum, __ATOMIC_RELAXED);
                    unsigned long pp_n = pp_now - perf_pp0;
                    long stock_x10 = (win_us > 0) ? (long)((st_now - perf_stock0) * 10000000UL / (unsigned long)win_us) : 0L;
                    snprintf(perf_msg, sizeof perf_msg, "perf (120f, %ld.%ldfps, shm->oled=%ldus p95<%dms, menu=%d, surfs=%d, 1surf=%d): up=%ldus menu=%ldus dma=%ldus repush=%ldus max=%ldus | wake=%ldus pre=%ldus gaps=%lu torn=%lu stock=%ld.%ld/s prepush=%lu(%ldus) staged=%lu shm=%d blk=%lu/%lu/%lu/%lu stk=%lu",
                           fps_x10 / 10L, fps_x10 % 10L, avg_lat, p95_ms,
                           cur_menu_ver != 0UL ? 1 : 0, g_nsurf, used_single,
                           perf_sum_up_us / 120L, perf_sum_menu_us / 120L,
                           perf_sum_dma_us / 120L, perf_sum_repush_us / 120L,
                           perf_max_tot_us,
                           perf_wake_cnt ? perf_sum_wake_us / perf_wake_cnt : 0L,
                           perf_pre_cnt ? perf_sum_pre_us / perf_pre_cnt : 0L,
                           perf_seq_gaps, perf_torn, stock_x10 / 10L, stock_x10 % 10L,
                           pp_n, pp_n ? (long)((ppus_now - perf_ppus0) / pp_n) : 0L,
                           __atomic_exchange_n(&g_staged_commits, 0UL, __ATOMIC_RELAXED),
                           g_shm3 ? 3 : (g_shm ? 2 : 0),
                           __atomic_exchange_n(&g_blk_ev[0], 0UL, __ATOMIC_RELAXED),
                           __atomic_exchange_n(&g_blk_ev[1], 0UL, __ATOMIC_RELAXED),
                           __atomic_exchange_n(&g_blk_ev[2], 0UL, __ATOMIC_RELAXED),
                           __atomic_exchange_n(&g_blk_ev[3], 0UL, __ATOMIC_RELAXED),
                           __atomic_exchange_n(&g_stock_through, 0UL, __ATOMIC_RELAXED));
                    pthread_t lt;
                    if (pthread_create(&lt, NULL, sv_log_thr, perf_msg) == 0) pthread_detach(lt);
                    perf_frames = 0;
                    perf_sum_up_us = perf_sum_menu_us = perf_sum_dma_us = perf_sum_repush_us = 0;
                    perf_sum_lat_us = perf_lat_cnt = 0;
                    perf_max_tot_us = 0;
                    perf_win_start_us = t4;
                    perf_sum_wake_us = perf_wake_cnt = perf_sum_pre_us = perf_pre_cnt = 0;
                    perf_seq_gaps = perf_torn = 0UL;
                    for (int k = 0; k < 8; k++) perf_lat_hist[k] = 0UL;
                    perf_stock0 = st_now; perf_pp0 = pp_now; perf_ppus0 = ppus_now;
                }
            }
            if (!hud_done && pthread_mutex_trylock(&g_hud_mtx) == 0) {
                g3h_update_cache(&g_hud_cache, &hud_params);
                pthread_mutex_unlock(&g_hud_mtx);
            }
        } else if (video_active && !sv_shm_mapped()) {
            /* Daemon left analog (shm unmapped): full teardown, and tell display_hook
             * analog ended so it restores stock panel timing. */
            __atomic_store_n(&g_fb_valid, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&g_fb_has_menu, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&g_fb_direct_live, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&g_video_live, 0, __ATOMIC_RELEASE);
            if (g_notify_analog_present) g_notify_analog_present(0ULL, 0, 0, 0);
            sv_restore_video_bg();
            sv_unmap_shm();
            video_active = 0;
            __atomic_store_n(&g_sv_rt_want, 0, __ATOMIC_RELEASE);
            sv_apply_rt_mode(0, &worker_rt);
            last_seq = 0;
            last_menu_ver = 0;
            prev_my0 = prev_my1 = 0;
        } else if (video_active && stale) {
            /* Frozen daemon but still mapped: keep it mapped and video_active=1 so the menu
             * and BACK/ENTER keep working and the panel stays at 100 Hz (no stock double
             * blank). The last frame stays frozen on screen; just stop calling it live. */
            __atomic_store_n(&g_video_live, 0, __ATOMIC_RELEASE);
        }

        if (video_active && sv_shm_mapped()) {
            /* Cross-process FUTEX_WAIT on publish word (SHM3 pub_seq / SHM2 seq). */
#ifdef SYS_futex
            struct timespec fts = { 0, 8000000L };
            long fr = syscall(SYS_futex, (uint32_t *)sv_pub_word(), SV_FUTEX_WAIT, g_pub_seen, &fts, NULL, 0);
            t_wake_us = sv_now_us();
            if (fr < 0 && errno != EAGAIN && errno != ETIMEDOUT && errno != EINTR) {
                usleep(500);
            }
#else
            usleep(500);
#endif
        } else {
            usleep(8000);
        }
    }

    __atomic_store_n(&g_video_live, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fb_valid, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fb_has_menu, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fb_direct_live, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_popup_ready, 0, __ATOMIC_RELEASE);
    if (g_notify_analog_present) g_notify_analog_present(0ULL, 0, 0, 0);
    sv_par_shutdown();
    sv_unmap_shm();
    if (g_set_sdr_pre_push) g_set_sdr_pre_push(NULL);
    if (popup_active) sv_restore_popup_bg();
    if (video_active) sv_restore_video_bg();
    sv_free_backups();
    for (int b = 0; b < 2; b++) {
        free(g_framebuf[b]); g_framebuf[b] = NULL;
        free(g_popup_fb[b]); g_popup_fb[b] = NULL;
    }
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
    sv_log("init: AnalG3N v" ANALG3N_VERSION);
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
    .version     = ANALG3N_VERSION,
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
