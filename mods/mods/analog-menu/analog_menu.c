/*
 * analog_menu.c — ODJI Analog settings menu (mature framework + DJI/Kestrel-
 * inspired GUI).
 *
 * A mod for the odji-mods loader (LD_PRELOAD into dji_glasses). It draws a
 * full settings interface into the live 1920x1080 ARGB dmabuf surfaces and
 * offers:
 *
 *   - three blades: GOGGLE / ANALOG / AIR, with tabs and rows
 *   - a DIGITAL <-> ANALOG mode switch with an armed/link interlock + trial
 *   - a channel panel (11 bands x 8), frequency editor, auto-search status
 *   - signal readout (bars + dB), link/die/temperature status
 *   - a stats page
 *   - pending-value editing ("OK sends it") and a 15 s trial for risky changes
 *   - role-based themes (text/data/accent/ground/quiet) with hot reload
 *   - settings persisted as key:value in /data/local/tmp/odji/analog.conf
 *
 * The actual SDR switch is a backend action: the mod appends lines to
 * /data/local/tmp/odji/analog.cmd and reads /data/local/tmp/odji/analog.status.
 * It never touches RF itself.
 *
 * Controls: raw 5-way + BACK, read directly from /dev/input/event0/event3.
 *   left/right  blade/tab (menu) or value (editing)
 *   up/down     row / channel panel cursor
 *   center      open/edit/apply
 *   back        step back / close
 * In the live view (panel hidden) the arrows do nothing (bump-safe).
 *
 * Show/hide: touch/rm /data/local/tmp/odji/analog-on.
 *
 * License: MIT. Original code; the 5x7 font and the surface-blit technique
 * are ours (same as mods/mods/overlay-panel). UX patterns (blades, pending,
 * trial, role-based themes) are inspired by fpvOS/Kestrel and
 * AnalogAscention (both GPL-3.0) — ideas only, no code copied.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "api.h"

#define AM_FRAME_W 1920
#define AM_FRAME_H 1080
#define AM_MAX_SURF 8

#define AM_DIR        "/data/local/tmp/odji"
#define AM_FLAG_ON    AM_DIR "/analog-on"
#define AM_FLAG_TOUCH AM_DIR "/analog-touch"
#define AM_CONF_FILE  AM_DIR "/analog.conf"
#define AM_CMD_FILE   AM_DIR "/analog.cmd"
#define AM_STATUS     AM_DIR "/analog.status"
#define AM_LOG_FILE   AM_DIR "/analog-menu.log"
#define AM_THEME_DIR  AM_DIR "/themes"
#define AM_DEFAULT_THEME "dji-dark"
#define AM_TRIAL_MS   15000
#define AM_VERSION    "0.3.0"

/* ------------------------------------------------------------- themes --- */

typedef struct { int x, y, w, h; } am_rect_t;

typedef struct {
    char     name[64];
    uint32_t text;
    uint32_t data;
    uint32_t accent;
    uint32_t ground;
    uint32_t quiet;
    uint32_t border;
    uint32_t line;
    int      bg_alpha;
    am_rect_t panel;
    int      font_scale;
    char     bg_image[128];
} am_theme_t;

typedef struct {
    int mode;          /* 0 digital, 1 analog */
    int band;          /* 0..10 A,B,E,F,R,L,D,U,O,H,X */
    int channel;       /* 0..7 */
    int freq_mhz;      /* 4900..6000 */
    int fine_tune;     /* 99 = AUTO, else -3..3 */
    int standard;      /* 0 AUTO, 1 NTSC, 2 PAL */
    int video_mode;    /* 0 QUALITY (Color ~31 FPS), 1 FAST B/W (~40 FPS), 2 RAW COLOR */
    int scan_bands;    /* 0 ALL 88, 1 COMMON 48 */
    int banner;        /* 0 OFF, 1 BRIEF, 2 ALWAYS */
    int signal_readout;/* 0 BARS, 1 DB, 2 BOTH */
    int without_signal;/* 0 STATIC, 1 BLACK, 2 LAST */
    int menu_side;     /* 0 LEFT, 1 RIGHT */
    int startup;       /* 0 ALWAYS DIGITAL, 1 REMEMBER */
    int theme_idx;
    char theme[64];
    int dvr_source;    /* 0 SCREEN, 1 FPV */
    int dvr_log;       /* 0 OFF, 1 WITH DVR, 2 ALWAYS */
    int debug;
    int brightness, contrast, saturation;
    int aspect;        /* 0 4:3, 1 16:9, 2 ZOOM */
    int mirror, flip;
    int antenna;       /* 0 AUTO, 1 ANT2, 2 ANT3, 3 RX0, 4 RX1 */
    int gain;          /* 0 AUTO, 1..10 */
    int preset_slot;   /* 0..2 */
    int dvr_quality;   /* 4/6/8 Mbit/s */
} am_settings_t;

typedef struct {
    int  link, armed, signal_db, temp_c, frames, uptime_s;
    int  recording;      /* DVR recording state, if the backend reports it */
    char die[32];
    char air_model[48], air_sw[32], air_hw[32];
    char scan_mask[32]; /* hex, 88 bits: 11 bands x 8 channels */
} am_status_t;

typedef struct {
    int blade;          /* 0 GOGGLE, 1 ANALOG, 2 AIR */
    int tab[3];
    int row[3];
    int editing;        /* changing a value */
    int pending;        /* value changed but not applied */
    int pending_val;
    int trial;          /* risky change applied, waiting for keep */
    long trial_deadline;
    int trial_prev;     /* previous mode for revert */
    int channel_panel;
    int stats;
    int quick_drawer;   /* 1 = compact top glassmorphic Quick HUD over live Analog video */
    int quick_tab;      /* 0 = TUNE & VIDEO, 1 = DISPLAY & MORE */
    int quick_row;      /* -1 = tab header focused, 0..7 = selected row inside active tab */
    int from_quick;     /* 1 = entered advanced/grid/stats from Quick HUD (BACK returns!) */
    int chan_band, chan_ch;
    int scan_running;
    long scan_start;
    char action[64];    /* backend action queued by the last OK */
    char toast[96];
    long toast_until;
    int dirty;
    int backend_dirty;  /* a backend-relevant setting changed */
    am_settings_t backup; /* snapshot for BACK/undo while editing */
} am_ui_t;

static const char *const AM_BANDS[11] = {
    "A", "B", "E", "F", "R", "L", "D", "U", "O", "H", "X"
};

/* Standard 5.8 GHz band table (MHz). The backend may correct these. */
static const int AM_BAND_FREQ[11][8] = {
    {5865,5845,5825,5805,5785,5765,5745,5725},
    {5733,5752,5771,5790,5809,5828,5847,5866},
    {5705,5685,5665,5645,5885,5905,5925,5945},
    {5740,5760,5780,5800,5820,5840,5860,5880},
    {5658,5695,5732,5769,5806,5843,5880,5917},
    {5333,5373,5413,5453,5493,5533,5573,5613},
    {5362,5399,5436,5473,5510,5547,5584,5621},
    {5325,5348,5371,5394,5417,5440,5463,5486},
    {5474,5492,5510,5528,5546,5564,5582,5600},
    {5653,5703,5753,5803,5853,5903,5953,6003},
    {4990,5020,5050,5080,5110,5140,5170,5200}
};

static int am_clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static uint32_t am_rgb(const char *s)
{
    unsigned v = 0;
    if (!s || s[0] != '#') return 0xFFFFFFFFu;
    for (int i = 1; i <= 6; i++) {
        char c = s[i];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return 0xFFFFFFFFu;
        v = (v << 4) | d;
    }
    return 0xFF000000u | v;
}

static const char *am_json_find(const char *json, const char *key)
{
    char pat[96];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != ':') return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static int am_json_str(const char *json, const char *key, char *out, size_t n)
{
    const char *p = am_json_find(json, key);
    if (!p || *p != '"') return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < n) out[i++] = *p++;
    out[i] = 0;
    return 0;
}

static int am_json_int(const char *json, const char *key, int *out)
{
    const char *p = am_json_find(json, key);
    if (!p) return -1;
    char *end = NULL;
    long v = strtol(p, &end, 0);
    if (end == p) return -1;
    *out = (int)v;
    return 0;
}

static int am_json_color(const char *json, const char *key, uint32_t *out)
{
    char s[16];
    if (am_json_str(json, key, s, sizeof s) != 0) return -1;
    *out = am_rgb(s);
    return 0;
}

static void am_theme_defaults(am_theme_t *t)
{
    memset(t, 0, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", AM_DEFAULT_THEME);
    t->text   = 0xFFE8F7FFu;
    t->data   = 0xFF7DE3FFu;
    t->accent = 0xFFB6FF3Bu;
    t->ground = 0xFF0A1A24u;
    t->quiet  = 0xFF7C93A3u;
    t->border = 0xFF2FD3C8u;
    t->line   = 0xFF1E3440u;
    t->bg_alpha = 232;
    t->panel.x = 300; t->panel.y = 90;
    t->panel.w = 1320; t->panel.h = 900;
    t->font_scale = 2;
}

int am_theme_parse(const char *json, am_theme_t *t)
{
    am_theme_defaults(t);
    am_json_str(json, "name", t->name, sizeof t->name);
    am_json_color(json, "text", &t->text);
    am_json_color(json, "border", &t->border);
    am_json_color(json, "line", &t->line);
    /* role model with legacy fallbacks */
    if (am_json_color(json, "ground", &t->ground) != 0)
        am_json_color(json, "bg", &t->ground);
    if (am_json_color(json, "quiet", &t->quiet) != 0)
        am_json_color(json, "dim", &t->quiet);
    if (am_json_color(json, "data", &t->data) != 0)
        am_json_color(json, "accent", &t->data);
    if (am_json_color(json, "accent2", &t->accent) != 0) {
        if (am_json_color(json, "accent", &t->accent) != 0)
            t->accent = t->data;
    }
    am_json_int(json, "bg_alpha", &t->bg_alpha);
    am_json_int(json, "font_scale", &t->font_scale);
    am_json_str(json, "background_image", t->bg_image, sizeof t->bg_image);

    const char *p = am_json_find(json, "panel");
    if (p && *p == '{') {
        const char *e = strchr(p, '}');
        if (e) {
            char block[256];
            size_t n = (size_t)(e - p + 1);
            if (n >= sizeof block) n = sizeof block - 1;
            memcpy(block, p, n);
            block[n] = 0;
            am_json_int(block, "x", &t->panel.x);
            am_json_int(block, "y", &t->panel.y);
            am_json_int(block, "w", &t->panel.w);
            am_json_int(block, "h", &t->panel.h);
        }
    }
    t->bg_alpha = am_clampi(t->bg_alpha, 0, 255);
    t->font_scale = am_clampi(t->font_scale, 1, 4);
    t->panel.w = am_clampi(t->panel.w, 640, AM_FRAME_W);
    t->panel.h = am_clampi(t->panel.h, 400, AM_FRAME_H);
    t->panel.x = am_clampi(t->panel.x, 0, AM_FRAME_W - t->panel.w);
    t->panel.y = am_clampi(t->panel.y, 0, AM_FRAME_H - t->panel.h);
    return 0;
}

/* --------------------------------------------------------------- font --- */

typedef struct { char ch; unsigned char rows[7]; } am_glyph_t;

static const am_glyph_t AM_GLYPHS[] = {
    {'A', {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'B', {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
    {'C', {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}},
    {'D', {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}},
    {'E', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}},
    {'F', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
    {'G', {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}},
    {'H', {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'I', {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}},
    {'J', {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}},
    {'K', {0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
    {'L', {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
    {'M', {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}},
    {'N', {0x11,0x19,0x19,0x15,0x13,0x13,0x11}},
    {'O', {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}},
    {'P', {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
    {'Q', {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}},
    {'R', {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
    {'S', {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}},
    {'T', {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
    {'U', {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}},
    {'V', {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
    {'W', {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}},
    {'X', {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
    {'Y', {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}},
    {'Z', {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
    {'0', {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}},
    {'1', {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
    {'2', {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}},
    {'3', {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}},
    {'4', {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}},
    {'5', {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
    {'6', {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}},
    {'7', {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
    {'8', {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}},
    {'9', {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}},
    {'-', {0x00,0x00,0x00,0x0E,0x00,0x00,0x00}},
    {'.', {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}},
    {':', {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}},
    {'=', {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}},
    {'/', {0x01,0x02,0x02,0x04,0x08,0x08,0x10}},
    {'>', {0x08,0x04,0x02,0x01,0x02,0x04,0x08}},
    {'<', {0x02,0x04,0x08,0x10,0x08,0x04,0x02}},
    {'+', {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}},
    {'*', {0x00,0x0A,0x04,0x1F,0x04,0x0A,0x00}},
    {'(', {0x04,0x08,0x10,0x10,0x10,0x08,0x04}},
    {')', {0x04,0x02,0x01,0x01,0x01,0x02,0x04}},
    {'&', {0x0C,0x12,0x14,0x08,0x15,0x12,0x0D}},
    {'%', {0x18,0x19,0x02,0x04,0x08,0x13,0x03}},
    {'_', {0x00,0x00,0x00,0x00,0x00,0x00,0x1F}},
    {' ', {0x00,0x00,0x00,0x00,0x00,0x00,0x00}},
};

static const unsigned char *am_glyph(char ch)
{
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    for (size_t i = 0; i < sizeof AM_GLYPHS / sizeof AM_GLYPHS[0]; i++)
        if (AM_GLYPHS[i].ch == ch) return AM_GLYPHS[i].rows;
    return AM_GLYPHS[sizeof AM_GLYPHS / sizeof AM_GLYPHS[0] - 1].rows;
}

/* ------------------------------------------------------------ drawing --- */

static void am_rect(uint32_t *fb, int stride, int x, int y, int w, int h,
                    uint32_t c)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > AM_FRAME_W ? AM_FRAME_W : x + w;
    int y1 = y + h > AM_FRAME_H ? AM_FRAME_H : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = fb + (long)py * stride;
        for (int px = x0; px < x1; px++)
            row[px] = c;
    }
}

static inline __attribute__((unused)) uint32_t am_blend(uint32_t dst, uint32_t src, int a)
{
    uint32_t ua = (uint32_t)(a < 0 ? 0 : (a > 255 ? 255 : a));
    uint32_t da = dst >> 24;
    if (da == 0u) {
        /* Rendering into transparent RGBA layer cache: store exact src color + alpha */
        return (ua << 24) | (src & 0x00ffffffu);
    }
    uint32_t ia = 256u - ua;
    uint32_t rb = (((src & 0x00ff00ffu) * ua + (dst & 0x00ff00ffu) * ia) >> 8) & 0x00ff00ffu;
    uint32_t g  = (((src & 0x0000ff00u) * ua + (dst & 0x0000ff00u) * ia) >> 8) & 0x0000ff00u;
    uint32_t oa = (da > ua) ? da : ua;
    return (oa << 24) | rb | g;
}

static void am_blend_rect(uint32_t *fb, int stride, int x, int y, int w,
                          int h, uint32_t c, int a)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > AM_FRAME_W ? AM_FRAME_W : x + w;
    int y1 = y + h > AM_FRAME_H ? AM_FRAME_H : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    uint32_t ua = (uint32_t)(a < 0 ? 0 : (a > 255 ? 255 : a));
    uint32_t ia = 256u - ua;
    uint32_t s_rb = (c & 0x00ff00ffu) * ua;
    uint32_t s_g  = (c & 0x0000ff00u) * ua;
    uint32_t empty_px = (ua << 24) | (c & 0x00ffffffu);
    for (int py = y0; py < y1; py++) {
        uint32_t *row = fb + (long)py * stride;
        for (int px = x0; px < x1; px++) {
            uint32_t d = row[px];
            uint32_t da = d >> 24;
            if (da == 0u) {
                row[px] = empty_px;
            } else {
                uint32_t rb = ((s_rb + (d & 0x00ff00ffu) * ia) >> 8) & 0x00ff00ffu;
                uint32_t g  = ((s_g  + (d & 0x0000ff00u) * ia) >> 8) & 0x0000ff00u;
                uint32_t oa = (da > ua) ? da : ua;
                row[px] = (oa << 24) | rb | g;
            }
        }
    }
}

static void am_frame_rect(uint32_t *fb, int stride, int x, int y, int w,
                          int h, int t, uint32_t c)
{
    am_rect(fb, stride, x, y, w, t, c);
    am_rect(fb, stride, x, y + h - t, w, t, c);
    am_rect(fb, stride, x, y, t, h, c);
    am_rect(fb, stride, x + w - t, y, t, h, c);
}

/* Blend two RGB colors (t256 in 0..256: 0 = c1, 256 = c2) to derive theme-matched tints */
static uint32_t am_mix_rgb(uint32_t c1, uint32_t c2, int t256)
{
    uint32_t t = (uint32_t)am_clampi(t256, 0, 256);
    uint32_t it = 256u - t;
    uint32_t rb = (((c1 & 0x00ff00ffu) * it + (c2 & 0x00ff00ffu) * t) >> 8) & 0x00ff00ffu;
    uint32_t g  = (((c1 & 0x0000ff00u) * it + (c2 & 0x0000ff00u) * t) >> 8) & 0x0000ff00u;
    return 0xFF000000u | rb | g;
}

/* Smooth chamfered-corner rounded translucent rectangle (r up to 12 px) */
static void am_round_blend_rect(uint32_t *fb, int stride, int x, int y, int w,
                                int h, int r, uint32_t c, int a)
{
    if (w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r == 0) {
        am_blend_rect(fb, stride, x, y, w, h, c, a);
        return;
    }
    /* Integer circle inset per corner row */
    for (int row = 0; row < h; row++) {
        int inset = 0;
        if (row < r) {
            int dy = r - 1 - row;
            int dx = 0;
            while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
            inset = dx;
        } else if (row >= h - r) {
            int dy = row - (h - r);
            int dx = 0;
            while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
            inset = dx;
        }
        int rw = w - 2 * inset;
        if (rw > 0) am_blend_rect(fb, stride, x + inset, y + row, rw, 1, c, a);
    }
}

/* Soft feathered translucent drop shadow behind floating glass panels */
static void am_shadow_rect(uint32_t *fb, int stride, int x, int y, int w, int h, int r)
{
    am_round_blend_rect(fb, stride, x - 6, y - 2, w + 12, h + 10, r + 4, 0xFF000000u, 36);
    am_round_blend_rect(fb, stride, x - 3, y,     w + 6,  h + 6,  r + 2, 0xFF000000u, 54);
}

/* Rounded border frame matching am_round_blend_rect */
static void am_round_frame_rect(uint32_t *fb, int stride, int x, int y, int w,
                                int h, int r, int t, uint32_t c)
{
    if (w <= 0 || h <= 0 || t <= 0) return;
    if (r <= 1) { am_frame_rect(fb, stride, x, y, w, h, t, c); return; }
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (int row = 0; row < h; row++) {
        int inset = 0;
        if (row < r) {
            int dy = r - 1 - row;
            int dx = 0;
            while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
            inset = dx;
        } else if (row >= h - r) {
            int dy = row - (h - r);
            int dx = 0;
            while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
            inset = dx;
        }
        if (row < t || row >= h - t) {
            int rw = w - 2 * inset;
            if (rw > 0) am_rect(fb, stride, x + inset, y + row, rw, 1, c);
        } else {
            int prev_in = inset;
            if (row < r) {
                int dy = r - row;
                int dx = 0;
                while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
                if (dx > prev_in) prev_in = dx;
            } else if (row >= h - r) {
                int dy = row - (h - r) + 1;
                int dx = 0;
                while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
                if (dx > prev_in) prev_in = dx;
            }
            int span = (prev_in - inset) + t;
            if (span < t) span = t;
            am_rect(fb, stride, x + inset, y + row, span, 1, c);
            am_rect(fb, stride, x + w - inset - span, y + row, span, 1, c);
        }
    }
}

/* Semantic RSSI signal color (green/accent strong -> cyan good -> amber weak -> red critical) */
static uint32_t am_rssi_color(int db, const am_theme_t *t)
{
    if (db >= -58) return t->accent;
    if (db >= -74) return t->data;
    if (db >= -84) return 0xFFFFB830u;
    return 0xFFFF5A5Au;
}

static int am_text_w(const char *s, int scale);
static void am_text(uint32_t *fb, int stride, int x, int y, const char *s,
                    int scale, uint32_t c);

/* Pill badge chip (filled tinted pill + crisp rim + centered text) */
static int am_draw_pill(uint32_t *fb, int stride, int x, int y, int h,
                        const char *label, int scale, uint32_t bg_col,
                        int bg_alpha, uint32_t rim_col, uint32_t txt_col)
{
    int tw = am_text_w(label, scale);
    int pad = (scale >= 2) ? 14 : 10;
    int pw = tw + pad * 2;
    int r = h / 3;
    if (r > 7) r = 7;
    am_round_blend_rect(fb, stride, x, y, pw, h, r, bg_col, bg_alpha);
    if (rim_col) am_round_frame_rect(fb, stride, x, y, pw, h, r, 1, rim_col);
    am_text(fb, stride, x + pad, y + (h - 7 * scale) / 2, label, scale, txt_col);
    return pw;
}

/* Inline horizontal level bar (e.g. RX gain 1..10) */
static void am_draw_slider(uint32_t *fb, int stride, int x, int y, int w, int h,
                           int val, int max_val, uint32_t fill_col, uint32_t track_col)
{
    am_round_blend_rect(fb, stride, x, y, w, h, h / 2, track_col, 160);
    if (max_val > 0 && val > 0) {
        int fw = (w * am_clampi(val, 0, max_val)) / max_val;
        if (fw < h) fw = h;
        if (fw > w) fw = w;
        am_round_blend_rect(fb, stride, x, y, fw, h, h / 2, fill_col, 235);
    }
}

static void am_text(uint32_t *fb, int stride, int x, int y, const char *s,
                    int scale, uint32_t c)
{
    for (int k = 0; s[k]; k++) {
        const unsigned char *g = am_glyph(s[k]);
        int ox = x + k * 6 * scale;
        for (int r = 0; r < 7; r++) {
            unsigned char row = g[r];
            for (int col = 0; col < 5; col++)
                if (row & (1u << (4 - col)))
                    am_rect(fb, stride, ox + col * scale, y + r * scale,
                            scale, scale, c);
        }
    }
}

static int am_text_w(const char *s, int scale)
{
    return (int)strlen(s) * 6 * scale;
}

/* ------------------------------------------------------------ images ---- */

typedef struct { int w, h; uint32_t *px; } am_image_t;

int am_ppm_load(const char *path, am_image_t *img)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char magic[3] = {0};
    int w = 0, h = 0, maxv = 0;
    if (fscanf(f, "%2s", magic) != 1 || strcmp(magic, "P6") != 0) {
        fclose(f);
        return -1;
    }
    if (fscanf(f, "%d %d %d", &w, &h, &maxv) != 3 || maxv != 255 ||
        w <= 0 || h <= 0) {
        fclose(f);
        return -1;
    }
    if (fgetc(f) == EOF) { fclose(f); return -1; }
    size_t n = (size_t)w * (size_t)h;
    unsigned char *rgb = malloc(n * 3);
    uint32_t *px = malloc(n * sizeof(uint32_t));
    if (!rgb || !px) {
        free(rgb); free(px); fclose(f);
        return -1;
    }
    if (fread(rgb, 1, n * 3, f) != n * 3) {
        free(rgb); free(px); fclose(f);
        return -1;
    }
    fclose(f);
    for (size_t i = 0; i < n; i++)
        px[i] = 0xFF000000u | ((uint32_t)rgb[i*3] << 16) |
                ((uint32_t)rgb[i*3+1] << 8) | rgb[i*3+2];
    free(rgb);
    img->w = w; img->h = h; img->px = px;
    return 0;
}

void am_image_free(am_image_t *img)
{
    free(img->px);
    img->px = NULL;
    img->w = img->h = 0;
}

static void am_image_blit(uint32_t *fb, int stride, const am_image_t *img,
                          int x, int y, int w, int h, int alpha)
{
    if (!img || !img->px || img->w <= 0 || img->h <= 0 || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > AM_FRAME_W ? AM_FRAME_W : x + w;
    int y1 = y + h > AM_FRAME_H ? AM_FRAME_H : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    uint32_t ua = (uint32_t)(alpha < 0 ? 0 : (alpha > 255 ? 255 : alpha));
    uint32_t ia = 256u - ua;
    uint32_t a_shift = ua << 24;
    uint32_t sx_step = ((uint32_t)img->w << 16) / (uint32_t)w;
    uint32_t sy_step = ((uint32_t)img->h << 16) / (uint32_t)h;
    uint32_t sy_acc = (uint32_t)(y0 - y) * sy_step;
    uint32_t sx_init = (uint32_t)(x0 - x) * sx_step;
    for (int py = y0; py < y1; py++) {
        int sy = (int)(sy_acc >> 16);
        if (sy >= img->h) sy = img->h - 1;
        sy_acc += sy_step;
        const uint32_t *srow = img->px + (long)sy * img->w;
        uint32_t *drow = fb + (long)py * stride;
        uint32_t sx_acc = sx_init;
        for (int px = x0; px < x1; px++) {
            uint32_t c = srow[sx_acc >> 16];
            sx_acc += sx_step;
            uint32_t d = drow[px];
            if ((d >> 24) == 0u) {
                drow[px] = a_shift | (c & 0x00ffffffu);
            } else {
                uint32_t rb = (((c & 0x00ff00ffu) * ua + (d & 0x00ff00ffu) * ia) >> 8) & 0x00ff00ffu;
                uint32_t g  = (((c & 0x0000ff00u) * ua + (d & 0x0000ff00u) * ia) >> 8) & 0x0000ff00u;
                drow[px] = 0xff000000u | rb | g;
            }
        }
    }
}

/* ------------------------------------------------------------ settings -- */

void am_settings_defaults(am_settings_t *s)
{
    memset(s, 0, sizeof *s);
    s->mode = 0;
    s->band = 3;              /* F */
    s->channel = 0;
    s->freq_mhz = AM_BAND_FREQ[3][0];
    s->fine_tune = 99;
    s->standard = 0;
    s->video_mode = 0;
    s->scan_bands = 0;
    s->banner = 1;
    s->signal_readout = 2;
    s->without_signal = 0;
    s->menu_side = 0;
    s->startup = 0;
    s->theme_idx = 0;
    snprintf(s->theme, sizeof s->theme, "%s", AM_DEFAULT_THEME);
    s->dvr_source = 0;
    s->dvr_log = 1;
    s->debug = 0;
    s->brightness = 0;
    s->contrast = 100;
    s->saturation = 100;
    s->aspect = 0;
    s->mirror = 0;
    s->flip = 0;
    s->antenna = 0;
    s->gain = 0;
    s->preset_slot = 0;
    s->dvr_quality = 6;
}

/* Match "key=" only at the start of a line (leading blanks allowed), so a
 * key like "link" never matches inside "air_link". */
static const char *am_find_key(const char *text, const char *key)
{
    size_t klen = strlen(key);
    const char *p = text;
    while (*p) {
        const char *ls = p;
        while (*ls == ' ' || *ls == '\t') ls++;
        if (!strncmp(ls, key, klen) && ls[klen] == '=')
            return ls + klen + 1;
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return NULL;
}

static int am_get_int(const char *text, const char *key, int *out)
{
    const char *p = am_find_key(text, key);
    if (!p) return -1;
    *out = atoi(p);
    return 0;
}

static int am_get_str(const char *text, const char *key, char *out, size_t n)
{
    const char *p = am_find_key(text, key);
    if (!p) return -1;
    size_t i = 0;
    while (*p && *p != '\n' && *p != '\r' && i + 1 < n) out[i++] = *p++;
    out[i] = 0;
    return 0;
}

void am_settings_parse(const char *text, am_settings_t *s)
{
    am_settings_defaults(s);
    char v[64];
    am_get_int(text, "mode", &s->mode);
    if (am_get_str(text, "band", v, sizeof v) == 0) {
        for (int i = 0; i < 11; i++)
            if (!strcmp(v, AM_BANDS[i])) { s->band = i; break; }
    }
    am_get_int(text, "channel", &s->channel);
    am_get_int(text, "freq_mhz", &s->freq_mhz);
    if (am_get_str(text, "fine_tune", v, sizeof v) == 0)
        s->fine_tune = !strcmp(v, "auto") ? 99 : atoi(v);
    if (am_get_str(text, "standard", v, sizeof v) == 0) {
        if (!strcmp(v, "ntsc")) s->standard = 1;
        else if (!strcmp(v, "pal")) s->standard = 2;
        else if (!strcmp(v, "auto")) s->standard = 0;
        else s->standard = atoi(v);
    }
    if (am_get_str(text, "video_mode", v, sizeof v) == 0) {
        if (!strcmp(v, "fast") || !strcmp(v, "bw")) s->video_mode = 1;
        else if (!strcmp(v, "raw")) s->video_mode = 2;
        else if (!strcmp(v, "quality")) s->video_mode = 0;
        else s->video_mode = atoi(v);
    }
    am_get_int(text, "scan_bands", &s->scan_bands);
    am_get_int(text, "banner", &s->banner);
    am_get_int(text, "signal_readout", &s->signal_readout);
    am_get_int(text, "without_signal", &s->without_signal);
    am_get_int(text, "menu_side", &s->menu_side);
    am_get_int(text, "startup", &s->startup);
    am_get_int(text, "theme_idx", &s->theme_idx);
    am_get_str(text, "theme", s->theme, sizeof s->theme);
    am_get_int(text, "dvr_source", &s->dvr_source);
    am_get_int(text, "dvr_log", &s->dvr_log);
    am_get_int(text, "debug", &s->debug);
    am_get_int(text, "brightness", &s->brightness);
    am_get_int(text, "contrast", &s->contrast);
    am_get_int(text, "saturation", &s->saturation);
    am_get_int(text, "aspect", &s->aspect);
    am_get_int(text, "mirror", &s->mirror);
    am_get_int(text, "flip", &s->flip);
    am_get_int(text, "antenna", &s->antenna);
    am_get_int(text, "gain", &s->gain);
    am_get_int(text, "preset_slot", &s->preset_slot);
    am_get_int(text, "dvr_quality", &s->dvr_quality);
    s->mode = am_clampi(s->mode, 0, 1);
    s->band = am_clampi(s->band, 0, 10);
    s->channel = am_clampi(s->channel, 0, 7);
    s->freq_mhz = am_clampi(s->freq_mhz, 4900, 6000);
    s->fine_tune = (s->fine_tune == 99) ? 99 : am_clampi(s->fine_tune, -3, 3);
    s->standard = am_clampi(s->standard, 0, 2);
    s->video_mode = am_clampi(s->video_mode, 0, 2);
    s->scan_bands = am_clampi(s->scan_bands, 0, 1);
    s->banner = am_clampi(s->banner, 0, 2);
    s->signal_readout = am_clampi(s->signal_readout, 0, 2);
    s->without_signal = am_clampi(s->without_signal, 0, 2);
    s->menu_side = am_clampi(s->menu_side, 0, 1);
    s->startup = am_clampi(s->startup, 0, 1);
    s->theme_idx = am_clampi(s->theme_idx, 0, 15);
    s->dvr_source = am_clampi(s->dvr_source, 0, 1);
    s->dvr_log = am_clampi(s->dvr_log, 0, 2);
    s->debug = am_clampi(s->debug, 0, 1);
    s->brightness = am_clampi(s->brightness, -100, 100);
    s->contrast = am_clampi(s->contrast, 0, 300);
    s->saturation = am_clampi(s->saturation, 0, 400);
    s->aspect = am_clampi(s->aspect, 0, 2);
    s->mirror = am_clampi(s->mirror, 0, 1);
    s->flip = am_clampi(s->flip, 0, 1);
    s->antenna = am_clampi(s->antenna, 0, 4);
    s->gain = am_clampi(s->gain, 0, 10);
    s->preset_slot = am_clampi(s->preset_slot, 0, 2);
    /* Only 4/6/8 are valid; snap a hand-edited value to the nearest. */
    s->dvr_quality = s->dvr_quality >= 7 ? 8 :
                     (s->dvr_quality >= 5 ? 6 : 4);
}

int am_settings_format(char *out, size_t n, const am_settings_t *s)
{
    char fine[16];
    if (s->fine_tune == 99) snprintf(fine, sizeof fine, "auto");
    else snprintf(fine, sizeof fine, "%d", s->fine_tune);
    return snprintf(out, n,
        "mode=%d\nband=%s\nchannel=%d\nfreq_mhz=%d\nfine_tune=%s\n"
        "standard=%d\nvideo_mode=%d\nscan_bands=%d\nbanner=%d\nsignal_readout=%d\n"
        "without_signal=%d\nmenu_side=%d\nstartup=%d\ntheme=%s\ntheme_idx=%d\n"
        "dvr_source=%d\ndvr_log=%d\ndebug=%d\nbrightness=%d\ncontrast=%d\n"
        "saturation=%d\naspect=%d\nmirror=%d\nflip=%d\nantenna=%d\ngain=%d\n"
        "preset_slot=%d\ndvr_quality=%d\n",
        s->mode, AM_BANDS[s->band], s->channel, s->freq_mhz, fine,
        s->standard, s->video_mode, s->scan_bands, s->banner, s->signal_readout,
        s->without_signal, s->menu_side, s->startup, s->theme, s->theme_idx,
        s->dvr_source, s->dvr_log, s->debug, s->brightness, s->contrast,
        s->saturation, s->aspect, s->mirror, s->flip, s->antenna, s->gain,
        s->preset_slot, s->dvr_quality);
}

void am_status_defaults(am_status_t *st)
{
    memset(st, 0, sizeof *st);
    st->signal_db = -90;
    snprintf(st->die, sizeof st->die, "-");
    snprintf(st->air_model, sizeof st->air_model, "-");
    snprintf(st->air_sw, sizeof st->air_sw, "-");
    snprintf(st->air_hw, sizeof st->air_hw, "-");
    snprintf(st->scan_mask, sizeof st->scan_mask, "0");
}

void am_status_parse(const char *text, am_status_t *st)
{
    /* Merge into the last known good status. A backend that truncates and
     * rewrites analog.status can be read mid-write; resetting to defaults
     * would briefly clear "armed" and defeat the interlock. */
    am_status_t n = *st;
    int any = 0;
    if (am_get_int(text, "link", &n.link) == 0) any = 1;
    if (am_get_int(text, "armed", &n.armed) == 0) any = 1;
    if (am_get_int(text, "signal_db", &n.signal_db) == 0) any = 1;
    if (am_get_int(text, "temp_c", &n.temp_c) == 0) any = 1;
    if (am_get_int(text, "frames", &n.frames) == 0) any = 1;
    if (am_get_int(text, "uptime_s", &n.uptime_s) == 0) any = 1;
    if (am_get_int(text, "recording", &n.recording) == 0) any = 1;
    if (am_get_str(text, "die", n.die, sizeof n.die) == 0) any = 1;
    if (am_get_str(text, "air_model", n.air_model, sizeof n.air_model) == 0) any = 1;
    if (am_get_str(text, "air_sw", n.air_sw, sizeof n.air_sw) == 0) any = 1;
    if (am_get_str(text, "air_hw", n.air_hw, sizeof n.air_hw) == 0) any = 1;
    if (am_get_str(text, "scan_mask", n.scan_mask, sizeof n.scan_mask) == 0) any = 1;
    if (!any) return;   /* empty or unreadable: keep the previous values */
    n.signal_db = am_clampi(n.signal_db, -120, 0);
    *st = n;
}

/* --------------------------------------------------------------- rows --- */

enum {
    R_THEME, R_MENU_SIDE, R_BRIGHT, R_DEBUG,
    R_DVR_SOURCE, R_DVR_QUALITY, R_DVR_LOG, R_DVR_RECORD, R_DVR_GALLERY,
    R_STARTUP, R_ABOUT, R_BACKEND, R_STATS, R_DIAG,
    R_MODE, R_BAND, R_CHANNEL, R_FREQ, R_FINE, R_SEARCH, R_SEARCH_BANDS,
    R_STANDARD, R_VIDEO_MODE,
    R_CONTRAST, R_SAT, R_ASPECT, R_MIRROR, R_FLIP, R_PRESET_SLOT,
    R_PRESET_SAVE, R_PRESET_LOAD, R_RESET,
    R_ANTENNA, R_GAIN, R_BANNER, R_SIGNAL_READOUT, R_WITHOUT,
    R_SIGNAL_DETAILS,
    R_BACK_DIGITAL,
    R_AIR_VIDEO, R_AIR_BITRATE, R_AIR_ANTIFLICKER, R_AIR_ROTATE,
    R_AIR_BIND, R_AIR_CHANNEL, R_AIR_TXPOWER, R_AIR_MCS,
    R_AIR_MODEL, R_AIR_SW, R_AIR_LINK
};

/* kind: 0 enum, 1 action, 2 info */
typedef struct { const char *label; const char *help; int kind; } am_rowdesc_t;

static am_rowdesc_t am_row_desc(int id)
{
    switch (id) {
    case R_THEME: return (am_rowdesc_t){"THEME", "Colour palette for every screen. Applies live.", 0};
    case R_MENU_SIDE: return (am_rowdesc_t){"MENU SIDE", "Put the menu on the left or right edge.", 0};
    case R_BRIGHT: return (am_rowdesc_t){"BRIGHTNESS", "Panel brightness, 0-100.", 0};
    case R_DEBUG: return (am_rowdesc_t){"DEBUG INFO", "Show a diagnostic line in the footer.", 0};
    case R_DVR_SOURCE: return (am_rowdesc_t){"DVR SOURCE", "Record the screen with HUD or the clean FPV stream.", 0};
    case R_DVR_QUALITY: return (am_rowdesc_t){"DVR QUALITY", "Recording bitrate (4, 6 or 8 Mbit/s).", 0};
    case R_DVR_LOG: return (am_rowdesc_t){"RECEPTION LOG", "Write a CSV per field next to recordings.", 0};
    case R_DVR_RECORD: return (am_rowdesc_t){"RECORD", "Start or stop a recording (backend).", 1};
    case R_DVR_GALLERY: return (am_rowdesc_t){"GALLERY", "Open the recording gallery (backend).", 1};
    case R_STARTUP: return (am_rowdesc_t){"START-UP", "Start in digital always, or remember the last mode.", 0};
    case R_ABOUT: return (am_rowdesc_t){"ABOUT", "ODJI Analog menu, MIT. UX inspired by fpvOS/AnalogAscention (GPL, ideas only).", 2};
    case R_BACKEND: return (am_rowdesc_t){"BACKEND", "Status of the SDR backend (die, link, signal).", 2};
    case R_STATS: return (am_rowdesc_t){"STATS", "Open the live stats page.", 1};
    case R_DIAG: return (am_rowdesc_t){"DIAGNOSTIC CAPTURE", "Save 1 s of raw SDR data + state for a bug report.", 1};
    case R_MODE: return (am_rowdesc_t){"MODE", "Switch DIGITAL <-> ANALOG. Refused while armed.", 0};
    case R_BAND: return (am_rowdesc_t){"BAND", "Analog band A,B,E,F,R,L,D,U,O,H,X.", 0};
    case R_CHANNEL: return (am_rowdesc_t){"CHANNEL", "Channel 1-8 in the band.", 0};
    case R_FREQ: return (am_rowdesc_t){"FREQUENCY", "Any frequency 4900-6000 MHz, 1 MHz steps.", 0};
    case R_FINE: return (am_rowdesc_t){"FINE TUNE", "AUTO follows a drifting transmitter, or +/-3 MHz.", 0};
    case R_SEARCH: return (am_rowdesc_t){"AUTO SEARCH", "Scan the band and list channels with a picture.", 1};
    case R_SEARCH_BANDS: return (am_rowdesc_t){"SEARCH BANDS", "ALL 88 channels or COMMON 48.", 0};
    case R_STANDARD: return (am_rowdesc_t){"STANDARD", "AUTO detects NTSC/PAL; set it by hand if the picture rolls.", 0};
    case R_VIDEO_MODE: return (am_rowdesc_t){"VIDEO MODE", "QUALITY: clean color (~31FPS); FAST B/W: 7.68M (~40FPS); RAW: unprocessed.", 0};
    case R_CONTRAST: return (am_rowdesc_t){"CONTRAST", "0-300 %.", 0};
    case R_SAT: return (am_rowdesc_t){"SATURATION", "0-400 %; 0 is black and white.", 0};
    case R_ASPECT: return (am_rowdesc_t){"ASPECT", "4:3, 16:9 or ZOOM.", 0};
    case R_MIRROR: return (am_rowdesc_t){"MIRROR", "Swap left and right.", 0};
    case R_FLIP: return (am_rowdesc_t){"FLIP", "Turn the picture upside down.", 0};
    case R_PRESET_SLOT: return (am_rowdesc_t){"PRESET SLOT", "Which of the three picture presets to save/load.", 0};
    case R_PRESET_SAVE: return (am_rowdesc_t){"SAVE PRESET", "Keep the picture settings in the chosen slot.", 1};
    case R_PRESET_LOAD: return (am_rowdesc_t){"LOAD PRESET", "Restore the picture settings from the slot.", 1};
    case R_RESET: return (am_rowdesc_t){"RESET PICTURE", "Put the picture settings back to defaults.", 1};
    case R_ANTENNA: return (am_rowdesc_t){"ANTENNA", "AUTO picks best of 4 G3 RX chains; or fix ANT2/ANT3/RX0/RX1.", 0};
    case R_GAIN: return (am_rowdesc_t){"GAIN", "AUTO, or 1-10 for very close transmitters.", 0};
    case R_BANNER: return (am_rowdesc_t){"BANNER", "OFF, BRIEF (4 s after a change) or ALWAYS.", 0};
    case R_SIGNAL_READOUT: return (am_rowdesc_t){"SIGNAL READOUT", "Bars, dB (C/N), or both.", 0};
    case R_WITHOUT: return (am_rowdesc_t){"WITHOUT SIGNAL", "STATIC, BLACK or LAST PICTURE.", 0};
    case R_SIGNAL_DETAILS: return (am_rowdesc_t){"SIGNAL DETAILS", "Show level, lock, antenna use and drops.", 1};
    case R_BACK_DIGITAL: return (am_rowdesc_t){"BACK TO DIGITAL", "Leave analog mode and restore the stock path.", 1};
    case R_AIR_VIDEO: return (am_rowdesc_t){"VIDEO MODE", "Air unit video mode (read-only here).", 2};
    case R_AIR_BITRATE: return (am_rowdesc_t){"MAX BITRATE", "Air unit bitrate (read-only here).", 2};
    case R_AIR_ANTIFLICKER: return (am_rowdesc_t){"ANTI-FLICKER", "Air unit 50/60 Hz setting (read-only here).", 2};
    case R_AIR_ROTATE: return (am_rowdesc_t){"ROTATE", "Air unit rotation (read-only here).", 2};
    case R_AIR_BIND: return (am_rowdesc_t){"BIND", "Bind the air unit (refused while linked).", 1};
    case R_AIR_CHANNEL: return (am_rowdesc_t){"CHANNEL PAGE", "Open the analog channel grid.", 1};
    case R_AIR_TXPOWER: return (am_rowdesc_t){"TX POWER", "Air unit power (read-only here).", 2};
    case R_AIR_MCS: return (am_rowdesc_t){"MAX MCS", "Air unit MCS (read-only here).", 2};
    case R_AIR_MODEL: return (am_rowdesc_t){"MODEL", "Air unit model from the status file.", 2};
    case R_AIR_SW: return (am_rowdesc_t){"SW VERSION", "Air unit software version.", 2};
    case R_AIR_LINK: return (am_rowdesc_t){"LINK", "Link state from the status file.", 2};
    }
    return (am_rowdesc_t){"?", "", 2};
}

static const int AM_TAB_GOGGLE[][9] = {
    {R_THEME, R_MENU_SIDE, R_BRIGHT, R_DEBUG, -1},
    {R_DVR_SOURCE, R_DVR_QUALITY, R_DVR_LOG, R_DVR_RECORD, R_DVR_GALLERY, -1},
    {R_STARTUP, R_ABOUT, R_BACKEND, R_STATS, R_DIAG, -1},
};
static const char *const AM_TAB_GOGGLE_NAMES[] = {"DISPLAY", "DVR", "SYSTEM"};

static const int AM_TAB_ANALOG[][12] = {
    {R_MODE, R_BAND, R_CHANNEL, R_FREQ, R_VIDEO_MODE, R_ASPECT, R_SEARCH,
     R_STANDARD, R_ANTENNA, R_BACK_DIGITAL, -1},
    {R_VIDEO_MODE, R_BRIGHT, R_CONTRAST, R_SAT, R_ASPECT, R_MIRROR, R_FLIP,
     R_PRESET_SLOT, R_PRESET_SAVE, R_PRESET_LOAD, R_RESET, -1},
    {R_ANTENNA, R_GAIN, R_BANNER, R_SIGNAL_READOUT, R_WITHOUT,
     R_SIGNAL_DETAILS, -1},
    {R_BACK_DIGITAL, R_FINE, R_SEARCH_BANDS, R_STARTUP, R_DIAG, -1},
};
static const char *const AM_TAB_ANALOG_NAMES[] = {
    "CHANNEL", "PICTURE", "SIGNAL", "SYSTEM"
};

static const int AM_TAB_AIR[][5] = {
    {R_AIR_VIDEO, R_AIR_BITRATE, R_AIR_ANTIFLICKER, R_AIR_ROTATE, -1},
    {R_AIR_BIND, R_AIR_CHANNEL, R_AIR_TXPOWER, R_AIR_MCS, -1},
    {R_AIR_MODEL, R_AIR_SW, R_AIR_LINK, -1},
};
static const char *const AM_TAB_AIR_NAMES[] = {"VIDEO", "RADIO", "INFO"};

static int am_tab_count(int blade)
{
    return blade == 0 ? 3 : blade == 1 ? 4 : 3;
}
static const int *am_tab_rows(int blade, int tab, int *count)
{
    if (blade == 0) {
        int n = 0;
        while (AM_TAB_GOGGLE[tab][n] >= 0) n++;
        *count = n;
        return AM_TAB_GOGGLE[tab];
    }
    if (blade == 1) {
        int n = 0;
        while (AM_TAB_ANALOG[tab][n] >= 0) n++;
        *count = n;
        return AM_TAB_ANALOG[tab];
    }
    {
        int n = 0;
        while (AM_TAB_AIR[tab][n] >= 0) n++;
        *count = n;
        return AM_TAB_AIR[tab];
    }
}
static const char *am_tab_name(int blade, int tab)
{
    if (blade == 0) return AM_TAB_GOGGLE_NAMES[tab];
    if (blade == 1) return AM_TAB_ANALOG_NAMES[tab];
    return AM_TAB_AIR_NAMES[tab];
}

/* ---- shared layout: used by both the renderer and the touch hit-test ---- */

static int am_blade_rect(const am_theme_t *t, int i, am_rect_t *out)
{
    static const char *const blades[] = {"GOGGLE", "ANALOG", "AIR"};
    int sc = t->font_scale;
    int bx = t->panel.x + 180;
    for (int k = 0; k < 3; k++) {
        int bw = am_text_w(blades[k], sc + 1) + 30;
        if (k == i) {
            out->x = bx - 12;
            out->y = t->panel.y + 12;
            out->w = bw + 8;
            out->h = 52;
            return 1;
        }
        bx += bw + 22;
    }
    return 0;
}

static int am_tab_rect(const am_theme_t *t, int blade, int i, am_rect_t *out)
{
    int sc = t->font_scale;
    int tx = t->panel.x + 28;
    int n = am_tab_count(blade);
    for (int k = 0; k < n; k++) {
        int tw = am_text_w(am_tab_name(blade, k), sc) + 24;
        if (k == i) {
            out->x = tx - 6;
            out->y = t->panel.y + 82;
            out->w = tw;
            out->h = 34;
            return 1;
        }
        tx += tw + 10;
    }
    return 0;
}

static void am_cell_rect(int x, int y, int w, int band, int ch,
                         am_rect_t *out)
{
    int cw = (w - 80) / 8;
    out->x = x + 80 + ch * cw;
    out->y = y + 70 + band * 44;
    out->w = cw - 6;
    out->h = 44 - 6;
}

static int am_row_value(int id, const am_settings_t *s, const am_status_t *st,
                        char *buf, size_t n)
{
    switch (id) {
    case R_THEME:
        snprintf(buf, n, "%s", s->theme[0] ? s->theme : "DJI DARK");
        return 0;
    case R_MENU_SIDE: snprintf(buf, n, "%s", s->menu_side ? "RIGHT" : "LEFT"); return 0;
    case R_BRIGHT: snprintf(buf, n, "%d", s->brightness); return 0;
    case R_DEBUG: snprintf(buf, n, "%s", s->debug ? "ON" : "OFF"); return 0;
    case R_DVR_SOURCE: snprintf(buf, n, "%s", s->dvr_source ? "FPV" : "SCREEN"); return 0;
    case R_DVR_QUALITY: snprintf(buf, n, "%d MBIT/S", s->dvr_quality); return 0;
    case R_DVR_LOG: {
        const char *v[] = {"OFF", "WITH DVR", "ALWAYS"};
        snprintf(buf, n, "%s", v[s->dvr_log]);
        return 0;
    }
    case R_DVR_RECORD: snprintf(buf, n, "%s", st->recording ? "STOP" : "START"); return 0;
    case R_DVR_GALLERY: snprintf(buf, n, "OPEN"); return 0;
    case R_STARTUP: snprintf(buf, n, "%s", s->startup ? "REMEMBER" : "ALWAYS DIGITAL"); return 0;
    case R_ABOUT: snprintf(buf, n, "ODJI ANALOG " AM_VERSION); return 0;
    case R_BACKEND: {
        int sok = access(AM_STATUS, R_OK) == 0;
        int cok = access(AM_CMD_FILE, W_OK) == 0;
        snprintf(buf, n, "%s  DIE %s",
                 sok ? (cok ? "READY" : "NO CMD") : "NO STATUS", st->die);
        return 2;
    }
    case R_STATS: snprintf(buf, n, "SHOW"); return 0;
    case R_DIAG: snprintf(buf, n, "CAPTURE"); return 0;
    case R_MODE: snprintf(buf, n, "%s", s->mode ? "ANALOG" : "DIGITAL"); return 0;
    case R_BAND: snprintf(buf, n, "%s", AM_BANDS[s->band]); return 0;
    case R_CHANNEL: snprintf(buf, n, "%d", s->channel + 1); return 0;
    case R_FREQ: snprintf(buf, n, "%d MHZ", s->freq_mhz); return 0;
    case R_FINE:
        if (s->fine_tune == 99) snprintf(buf, n, "AUTO");
        else snprintf(buf, n, "%+d MHZ", s->fine_tune);
        return 0;
    case R_SEARCH: snprintf(buf, n, "RUN"); return 0;
    case R_SEARCH_BANDS: snprintf(buf, n, "%s", s->scan_bands ? "COMMON 48" : "ALL 88"); return 0;
    case R_STANDARD: {
        const char *v[] = {"AUTO", "NTSC", "PAL"};
        snprintf(buf, n, "%s", v[s->standard]);
        return 0;
    }
    case R_VIDEO_MODE: {
        const char *v[] = {"QUALITY", "FAST B/W", "RAW CLR"};
        snprintf(buf, n, "%s", v[am_clampi(s->video_mode, 0, 2)]);
        return 0;
    }
    case R_CONTRAST: snprintf(buf, n, "%d %%", s->contrast); return 0;
    case R_SAT: snprintf(buf, n, "%d %%", s->saturation); return 0;
    case R_ASPECT: {
        const char *v[] = {"4:3", "16:9", "ZOOM"};
        snprintf(buf, n, "%s", v[s->aspect]);
        return 0;
    }
    case R_MIRROR: snprintf(buf, n, "%s", s->mirror ? "ON" : "OFF"); return 0;
    case R_FLIP: snprintf(buf, n, "%s", s->flip ? "ON" : "OFF"); return 0;
    case R_PRESET_SLOT: snprintf(buf, n, "%d", s->preset_slot + 1); return 0;
    case R_PRESET_SAVE: snprintf(buf, n, "SAVE"); return 0;
    case R_PRESET_LOAD: snprintf(buf, n, "LOAD"); return 0;
    case R_RESET: snprintf(buf, n, "RESET"); return 0;
    case R_ANTENNA: {
        const char *v[] = {"AUTO", "ANT2", "ANT3", "RX0", "RX1"};
        snprintf(buf, n, "%s", v[am_clampi(s->antenna, 0, 4)]);
        return 0;
    }
    case R_GAIN:
        if (s->gain == 0) snprintf(buf, n, "AUTO");
        else snprintf(buf, n, "%d", s->gain);
        return 0;
    case R_BANNER: {
        const char *v[] = {"OFF", "BRIEF", "ALWAYS"};
        snprintf(buf, n, "%s", v[s->banner]);
        return 0;
    }
    case R_SIGNAL_READOUT: {
        const char *v[] = {"BARS", "DB", "BARS+DB"};
        snprintf(buf, n, "%s", v[s->signal_readout]);
        return 0;
    }
    case R_WITHOUT: {
        const char *v[] = {"STATIC", "BLACK", "LAST"};
        snprintf(buf, n, "%s", v[s->without_signal]);
        return 0;
    }
    case R_SIGNAL_DETAILS: snprintf(buf, n, "SHOW"); return 0;
    case R_BACK_DIGITAL: snprintf(buf, n, "SWITCH"); return 0;
    case R_AIR_VIDEO: snprintf(buf, n, "1080P60"); return 0;
    case R_AIR_BITRATE: snprintf(buf, n, "AUTO"); return 0;
    case R_AIR_ANTIFLICKER: snprintf(buf, n, "OFF"); return 0;
    case R_AIR_ROTATE: snprintf(buf, n, "0"); return 0;
    case R_AIR_BIND: snprintf(buf, n, st->link ? "LINKED" : "BIND"); return 0;
    case R_AIR_CHANNEL: snprintf(buf, n, "OPEN"); return 0;
    case R_AIR_TXPOWER: snprintf(buf, n, "25 MW"); return 0;
    case R_AIR_MCS: snprintf(buf, n, "AUTO"); return 0;
    case R_AIR_MODEL: snprintf(buf, n, "%s", st->air_model); return 0;
    case R_AIR_SW: snprintf(buf, n, "%s", st->air_sw); return 0;
    case R_AIR_LINK: snprintf(buf, n, "%s", st->link ? "LINKED" : "NO LINK"); return 0;
    }
    snprintf(buf, n, "-");
    return 0;
}

/* --------------------------------------------------------------- draw --- */

static void am_draw_bars(uint32_t *fb, int stride, int x, int y, int db,
                         uint32_t c, uint32_t dim)
{
    int level = (db + 92) * 5 / 45; /* -92..-47 dBm -> 0..5 bars */
    level = am_clampi(level, 0, 5);
    for (int i = 0; i < 5; i++) {
        int h = 6 + i * 4;
        am_round_blend_rect(fb, stride, x + i * 10, y + 24 - h, 7, h, 2,
                            i < level ? c : dim, i < level ? 245 : 130);
    }
}

static void am_draw_signal_strip(uint32_t *fb, int stride, const am_theme_t *t,
                                 const am_settings_t *s, const am_status_t *st,
                                 int x, int y, int w)
{
    char buf[96];
    am_rect(fb, stride, x, y, w, 1, t->line);
    if (!st->link) {
        snprintf(buf, sizeof buf, "NO LINK   DIE %s   TEMP %d C",
                 st->die, st->temp_c);
        am_text(fb, stride, x + 4, y + 8, buf, 1, t->quiet);
        return;
    }
    if (s->signal_readout == 0)
        snprintf(buf, sizeof buf, "LINK %s   DIE %s   TEMP %d C",
                 st->link ? "UP" : "-", st->die, st->temp_c);
    else
        snprintf(buf, sizeof buf, "LINK %s   SIGNAL %d DB   DIE %s   TEMP %d C",
                 st->link ? "UP" : "-", st->signal_db, st->die, st->temp_c);
    am_text(fb, stride, x + 4, y + 8, buf, 1, t->quiet);
    if (st->recording)
        am_text(fb, stride, x + w - 70 - am_text_w("REC", 1) - 14, y + 8,
                "REC", 1, t->accent);
    if (s->signal_readout != 1)
        am_draw_bars(fb, stride, x + w - 70, y + 4, st->signal_db, t->accent,
                     t->line);
}

static int am_scan_found(const am_status_t *st, int band, int ch)
{
    int idx = band * 8 + ch;
    int byte = idx / 8, bit = idx % 8;
    const char *p = st->scan_mask;
    if ((int)strlen(p) < 2 * (byte + 1)) return 0;
    char b[3] = { p[byte * 2], p[byte * 2 + 1], 0 };
    unsigned v = (unsigned)strtoul(b, NULL, 16);
    return (int)((v >> bit) & 1u);
}

static void am_draw_channel_panel(uint32_t *fb, int stride,
                                  const am_theme_t *t, const am_settings_t *s,
                                  const am_status_t *st, const am_ui_t *ui,
                                  int x, int y, int w, int h)
{
    int sc = t->font_scale;
    (void)h;
    int ch = 44;
    am_text(fb, stride, x + 28, y + 20, "CHANNEL GRID", sc + 1, t->text);
    am_text(fb, stride, x + w - 300, y + 24, "OK TUNE   BACK CLOSE", 1,
            t->quiet);
    for (int b = 0; b < 11; b++) {
        int ry = y + 70 + b * ch;
        int sel_b = (b == ui->chan_band);
        am_text(fb, stride, x + 28, ry + 10, AM_BANDS[b], sc,
                sel_b ? t->accent : t->quiet);
        for (int c = 0; c < 8; c++) {
            am_rect_t cr;
            am_cell_rect(x, y, w, b, c, &cr);
            int sel = sel_b && c == ui->chan_ch;
            int found = am_scan_found(st, b, c);
            if (sel) {
                am_blend_rect(fb, stride, cr.x, cr.y, cr.w, cr.h, t->accent,
                              90);
                am_frame_rect(fb, stride, cr.x, cr.y, cr.w, cr.h, 2,
                              t->accent);
            }
            char v[8];
            snprintf(v, sizeof v, "%d", c + 1);
            am_text(fb, stride, cr.x + (cr.w - am_text_w(v, sc)) / 2,
                    cr.y + 10, v, sc, sel ? t->text : t->data);
            if (found) am_rect(fb, stride, cr.x + 6, cr.y + cr.h - 4,
                               cr.w - 12, 2, t->accent);
        }
    }
    char buf[96];
    snprintf(buf, sizeof buf, "BAND %s  CH %d  %d MHZ  FINE %s",
             AM_BANDS[s->band], s->channel + 1, s->freq_mhz,
             s->fine_tune == 99 ? "AUTO" : "SET");
    am_text(fb, stride, x + 28, y + 70 + 11 * ch + 12, buf, sc, t->data);
}

static void am_draw_stats(uint32_t *fb, int stride, const am_theme_t *t,
                          const am_settings_t *s, const am_status_t *st,
                          int x, int y, int w, int h)
{
    int sc = t->font_scale;
    int ry = y + 24;
    (void)h;
    char buf[128];
    am_text(fb, stride, x + 28, ry, "LIVE STATS", sc + 1, t->text);
    ry += 50;
    const char *labels[] = {"LINK", "SIGNAL", "DIE", "TEMP", "FRAMES",
                            "UPTIME", "MODE", "DVR"};
    for (int i = 0; i < 8; i++) {
        switch (i) {
        case 0: snprintf(buf, sizeof buf, "%s", st->link ? "UP" : "-"); break;
        case 1:
            if (st->link) snprintf(buf, sizeof buf, "%d DB", st->signal_db);
            else snprintf(buf, sizeof buf, "NO LINK");
            break;
        case 2: snprintf(buf, sizeof buf, "%s", st->die); break;
        case 3: snprintf(buf, sizeof buf, "%d C", st->temp_c); break;
        case 4: snprintf(buf, sizeof buf, "%d", st->frames); break;
        case 5: snprintf(buf, sizeof buf, "%d S", st->uptime_s); break;
        case 6: snprintf(buf, sizeof buf, "%s", s->mode ? "ANALOG" : "DIGITAL"); break;
        default: snprintf(buf, sizeof buf, "%s", st->recording ? "REC" : "OFF"); break;
        }
        am_text(fb, stride, x + 40, ry, labels[i], sc, t->quiet);
        am_text(fb, stride, x + w - 40 - am_text_w(buf, sc), ry, buf, sc,
                t->data);
        ry += 40;
    }
    am_text(fb, stride, x + 40, ry + 20, "STAGES", sc, t->quiet);
    const char *stages[] = {"RF", "DFE", "DEMOD", "DECODE", "DISPLAY"};
    /* Derived from the status we have; the backend does not report a stage
     * table yet. DISPLAY is OK because this menu is being drawn. */
    const char *state[5];
    state[0] = st->link ? "RX" : "-";
    state[1] = st->signal_db > -90 ? "OK" : "-";
    state[2] = st->frames > 0 ? "OK" : "-";
    state[3] = st->frames > 0 ? "OK" : "-";
    state[4] = "OK";
    for (int i = 0; i < 5; i++) {
        am_text(fb, stride, x + 60 + i * 150, ry + 60, stages[i], sc, t->data);
        am_text(fb, stride, x + 60 + i * 150, ry + 92, state[i], sc,
                state[i][0] == '-' ? t->quiet : t->accent);
    }
}

static void am_draw_menu(uint32_t *fb, int stride, const am_theme_t *t,
                         const am_settings_t *s, const am_status_t *st,
                         const am_ui_t *ui, int x, int y, int w, int h)
{
    int sc = t->font_scale;
    static const char *const blades[] = {"GOGGLE", "ANALOG", "AIR"};

    /* blade bar (to the right of the ODJI wordmark) */
    for (int i = 0; i < 3; i++) {
        am_rect_t br;
        if (!am_blade_rect(t, i, &br)) break;
        if (i == ui->blade) {
            am_blend_rect(fb, stride, br.x + 4, br.y + 6, br.w - 8, 40,
                          t->accent, 80);
            am_text(fb, stride, br.x + 12, br.y + 12, blades[i], sc + 1,
                    t->text);
            am_rect(fb, stride, br.x + 4, br.y + 46, br.w - 8, 3, t->accent);
            if (ui->row[ui->blade] < 0)
                am_frame_rect(fb, stride, br.x, br.y, br.w, br.h, 2, t->text);
        } else {
            am_text(fb, stride, br.x + 12, br.y + 12, blades[i], sc + 1,
                    t->quiet);
        }
    }
    /* mode chip */
    {
        const char *m = s->mode ? "ANALOG" : "DIGITAL";
        int cw = am_text_w(m, sc) + 30;
        int cx = x + w - cw - 28;
        am_blend_rect(fb, stride, cx, y + 20, cw, 36,
                      s->mode ? t->accent : t->data, 60);
        am_frame_rect(fb, stride, cx, y + 20, cw, 36, 2,
                      s->mode ? t->accent : t->data);
        am_text(fb, stride, cx + 15, y + 26, m, sc, t->text);
    }

    /* tab bar */
    int tabn = am_tab_count(ui->blade);
    for (int i = 0; i < tabn; i++) {
        am_rect_t tr;
        if (!am_tab_rect(t, ui->blade, i, &tr)) break;
        const char *name = am_tab_name(ui->blade, i);
        if (i == ui->tab[ui->blade]) {
            am_rect(fb, stride, tr.x, tr.y, tr.w, tr.h, t->line);
            am_text(fb, stride, tr.x + 6, tr.y + 4, name, sc, t->accent);
        } else {
            am_text(fb, stride, tr.x + 6, tr.y + 4, name, sc, t->quiet);
        }
    }
    am_rect(fb, stride, x + 24, y + 122, w - 48, 1, t->line);

    if (ui->channel_panel) {
        am_draw_channel_panel(fb, stride, t, s, st, ui, x, y + 130, w, h - 130);
        return;
    }
    if (ui->stats) {
        am_draw_stats(fb, stride, t, s, st, x, y + 130, w, h - 130);
        return;
    }

    /* rows, windowed to 8 */
    int count = 0;
    const int *rows = am_tab_rows(ui->blade, ui->tab[ui->blade], &count);
    int rowsel = ui->row[ui->blade];
    int valid = rowsel >= 0;
    int sel = valid ? am_clampi(rowsel, 0, count - 1) : -1;
    int first = (valid && sel > 7) ? sel - 7 : 0;
    int ry = y + 140;
    const int rowh = 62;
    for (int i = first; i < count && i < first + 8; i++) {
        int id = rows[i];
        am_rowdesc_t d = am_row_desc(id);
        int srow = valid && (i == sel);
        if (srow) {
            am_blend_rect(fb, stride, x + 24, ry - 6, w - 48, rowh - 6,
                          t->accent, 34);
            am_rect(fb, stride, x + 24, ry - 6, 5, rowh - 6, t->accent);
        }
        am_text(fb, stride, x + 44, ry + 8, d.label, sc,
                srow ? t->text : t->quiet);
        char val[64];
        am_row_value(id, s, st, val, sizeof val);
        int vw = am_text_w(val, sc);
        am_text(fb, stride, x + w - 52 - vw, ry + 8, val, sc,
                srow ? t->accent : t->data);
        if (ui->pending && srow)
            am_text(fb, stride, x + w - 44, ry + 8, "*", sc, t->accent);
        if (d.kind == 0 && srow) {
            am_text(fb, stride, x + w - 52 - vw - 26, ry + 8, "<", sc,
                    t->quiet);
            am_text(fb, stride, x + w - 20, ry + 8, ">", sc, t->quiet);
        }
        ry += rowh;
    }
    /* scroll indicators */
    if (first > 0) am_text(fb, stride, x + w - 40, y + 140, "^", sc, t->quiet);
    if (first + 8 < count)
        am_text(fb, stride, x + w - 40, y + 140 + 8 * rowh - 20, "V", sc,
                t->quiet);
}

/* Glassmorphic 2-Tab Analog Quick HUD (980x476 at x=470, y=24, plus 8 px shadow)
 * Floated over live Analog FPV video — leaves bottom ~55% completely unobstructed
 * while giving 1-click access to Band/Channel/Video Mode/Aspect/Antenna/Gain/Theme/Grid! */
#define AM_QD_X    470
#define AM_QD_Y    24
#define AM_QD_W    980
#define AM_QD_H    476
#define AM_QD_PAD  8
#define AM_QD_ROWS 8

static const char *const AM_BAND_FULL[11] = {
    "BOSCAM A", "BOSCAM B", "BOSCAM E", "FATSHARK", "RACEBAND",
    "LOWBAND", "D-BAND", "U-BAND", "O-BAND", "H-BAND", "X-BAND"
};

static void am_draw_quick_drawer(uint32_t *fb, int stride, const am_theme_t *t,
                                 const am_settings_t *s, const am_status_t *st,
                                 const am_ui_t *ui)
{
    const int x = AM_QD_X, y = AM_QD_Y, w = AM_QD_W, h = AM_QD_H;
    const int sc = 2;
    const int tab = am_clampi(ui->quick_tab, 0, 1);
    const uint32_t hdr_tint = am_mix_rgb(t->ground, t->accent, 34);
    const uint32_t sub_tint = am_mix_rgb(t->ground, t->line, 48);
    const uint32_t rim_hi   = am_mix_rgb(t->border, 0xFFFFFFFFu, 52);

    /* Feathered shadow + rounded glass card + theme-tinted header */
    am_shadow_rect(fb, stride, x, y, w, h, 10);
    am_round_blend_rect(fb, stride, x, y, w, h, 10, t->ground, 228);
    am_round_blend_rect(fb, stride, x + 2, y + 2, w - 4, 54, 8, hdr_tint, 236);
    am_round_frame_rect(fb, stride, x, y, w, h, 10, 2, t->border);
    am_blend_rect(fb, stride, x + 12, y + 2, w - 24, 1, rim_hi, 110);

    /* Left header: accent bar + wordmark + live Video Mode pill */
    am_round_blend_rect(fb, stride, x + 20, y + 15, 6, 28, 3, t->accent, 255);
    am_text(fb, stride, x + 36, y + 21, "ODJI ANALOG", sc, t->text);
    const char *vm_chip = (s->video_mode == 1) ? "FAST B/W"
                        : (s->video_mode == 2) ? "RAW CLR"
                        : "QUALITY CLR";
    uint32_t vm_col = (s->video_mode == 1) ? 0xFF7DE3FFu
                    : (s->video_mode == 2) ? 0xFFFFB830u
                    : t->accent;
    am_draw_pill(fb, stride, x + 36 + am_text_w("ODJI ANALOG", sc) + 18, y + 16, 26,
                 vm_chip, 1, vm_col, 48, vm_col, t->text);

    /* Right header: channel pill + 5-bar RSSI meter + semantic dBm badge */
    int sig_db = st->signal_db;
    uint32_t rcol = am_rssi_color(sig_db, t);
    char db_txt[24];
    snprintf(db_txt, sizeof db_txt, "%d DBM", sig_db);
    int db_w = am_text_w(db_txt, sc);
    int db_x = x + w - 24 - db_w;
    am_text(fb, stride, db_x, y + 21, db_txt, sc, rcol);
    int bar_x = db_x - 66;
    am_draw_bars(fb, stride, bar_x, y + 18, sig_db, rcol, t->line);

    char ch_chip[32];
    snprintf(ch_chip, sizeof ch_chip, "%s%d  %dM",
             AM_BANDS[s->band], s->channel + 1, s->freq_mhz);
    int ch_w = am_text_w(ch_chip, sc) + 28;
    am_draw_pill(fb, stride, bar_x - ch_w - 16, y + 13, 32,
                 ch_chip, sc, t->data, 42, t->border, t->text);

    /* 2-Tab switcher bar (x+20..x+w-20, y+64..y+98) */
    am_blend_rect(fb, stride, x + 16, y + 58, w - 32, 1, t->line, 180);
    static const char *const TABS[2] = { "1  TUNE & VIDEO", "2  DISPLAY & MORE" };
    int tab_focus = (ui->quick_row < 0);
    int tw_each = (w - 52) / 2;
    for (int ti = 0; ti < 2; ti++) {
        int tx = x + 20 + ti * (tw_each + 12);
        int ty = y + 65;
        int th = 32;
        int active = (ti == tab);
        if (active) {
            am_round_blend_rect(fb, stride, tx, ty, tw_each, th, 6, t->accent,
                                tab_focus ? 86 : 44);
            am_rect(fb, stride, tx + 10, ty + th - 3, tw_each - 20, 3, t->accent);
            if (tab_focus)
                am_round_frame_rect(fb, stride, tx, ty, tw_each, th, 6, 2, t->text);
        } else {
            am_round_blend_rect(fb, stride, tx, ty, tw_each, th, 6, sub_tint, 110);
        }
        int lw = am_text_w(TABS[ti], sc);
        am_text(fb, stride, tx + (tw_each - lw) / 2, ty + 9, TABS[ti], sc,
                active ? t->text : t->quiet);
    }

    /* Active Tab Rows (8 rows x 40 px = 320 px, y+106..y+426) */
    static const char *const L_TAB0[AM_QD_ROWS] = {
        "BAND", "CHANNEL", "VIDEO MODE", "ASPECT RATIO",
        "ANTENNA", "RX GAIN", "AUTO SEARCH", "EXIT ANALOG"
    };
    static const char *const L_TAB1[AM_QD_ROWS] = {
        "THEME", "TV STANDARD", "FINE TUNE", "CHANNEL GRID",
        "LIVE STATS", "MENU SIDE", "ALL SETTINGS", "EXIT ANALOG"
    };
    const char *const *labels = (tab == 0) ? L_TAB0 : L_TAB1;
    static const char *const ant_names[5] = { "AUTO 4CH", "ANT2", "ANT3", "RX0", "RX1" };
    static const char *const std_names[3] = { "AUTO", "NTSC", "PAL" };

    int sel = (ui->quick_row >= 0) ? am_clampi(ui->quick_row, 0, AM_QD_ROWS - 1) : -1;
    int ry = y + 106;
    const int rowh = 40;

    for (int i = 0; i < AM_QD_ROWS; i++) {
        int srow = (i == sel);
        int is_exit = (i == 7);
        uint32_t hi_col = is_exit ? 0xFFFFB830u : t->accent;
        if (srow) {
            am_round_blend_rect(fb, stride, x + 20, ry + 1, w - 40, rowh - 4, 6, hi_col, 48);
            am_round_blend_rect(fb, stride, x + 20, ry + 4, 5, rowh - 10, 2, hi_col, 255);
            am_round_frame_rect(fb, stride, x + 20, ry + 1, w - 40, rowh - 4, 6, 1,
                                am_mix_rgb(t->border, hi_col, 140));
        } else if ((i & 1) == 1) {
            am_round_blend_rect(fb, stride, x + 20, ry + 1, w - 40, rowh - 4, 4, sub_tint, 56);
        }

        am_text(fb, stride, x + 38, ry + 12, labels[i], sc,
                srow ? t->text : (is_exit ? 0xFFFFB830u : t->quiet));

        int rx_end = x + w - 34;

        if (tab == 0 && i == 2) {
            /* Segmented 3-option pill: QUALITY | FAST BW | RAW */
            static const char *const V_OPTS[3] = { "QUALITY", "FAST BW", "RAW" };
            int cur = am_clampi(s->video_mode, 0, 2);
            int total_w = 0;
            for (int k = 0; k < 3; k++) total_w += am_text_w(V_OPTS[k], sc) + 24 + (k < 2 ? 8 : 0);
            int px = rx_end - total_w;
            for (int k = 0; k < 3; k++) {
                int on = (k == cur);
                int pw = am_draw_pill(fb, stride, px, ry + 5, 28, V_OPTS[k], sc,
                                      on ? t->accent : sub_tint, on ? (srow ? 130 : 84) : 110,
                                      on ? t->accent : t->line, on ? t->text : t->quiet);
                px += pw + 8;
            }
        } else if (tab == 0 && i == 3) {
            /* Segmented 3-option pill: 4:3 | 16:9 | ZOOM */
            static const char *const A_OPTS[3] = { "4:3", "16:9", "ZOOM" };
            int cur = am_clampi(s->aspect, 0, 2);
            int total_w = 0;
            for (int k = 0; k < 3; k++) total_w += am_text_w(A_OPTS[k], sc) + 24 + (k < 2 ? 8 : 0);
            int px = rx_end - total_w;
            for (int k = 0; k < 3; k++) {
                int on = (k == cur);
                int pw = am_draw_pill(fb, stride, px, ry + 5, 28, A_OPTS[k], sc,
                                      on ? t->accent : sub_tint, on ? (srow ? 130 : 84) : 110,
                                      on ? t->accent : t->line, on ? t->text : t->quiet);
                px += pw + 8;
            }
        } else if (tab == 0 && i == 1) {
            /* CHANNEL: inline 8-channel dot strip + "CH X (5769M)" */
            char val[48];
            snprintf(val, sizeof val, "CH %d  (%dM)", s->channel + 1, s->freq_mhz);
            int vw = am_text_w(val, sc);
            int vx = rx_end - 22 - vw;
            am_text(fb, stride, vx, ry + 12, val, sc, srow ? t->accent : t->data);
            if (srow) {
                am_text(fb, stride, vx - 22, ry + 12, "<", sc, t->text);
                am_text(fb, stride, rx_end - 12, ry + 12, ">", sc, t->text);
            }
            /* 8-dot channel indicator strip to the left of the readout */
            int dots_x = vx - 188;
            for (int c = 0; c < 8; c++) {
                int cx = dots_x + c * 19;
                int found = am_scan_found(st, s->band, c);
                int is_ch = (c == s->channel);
                uint32_t dc = is_ch ? t->accent : (found ? t->data : t->line);
                int dh = is_ch ? 18 : (found ? 12 : 8);
                am_round_blend_rect(fb, stride, cx, ry + 19 - dh / 2, 12, dh, 3, dc,
                                    is_ch ? 245 : (found ? 200 : 120));
            }
        } else if (tab == 0 && i == 5) {
            /* RX GAIN: inline slider bar + numeric / AUTO readout */
            char val[24];
            if (s->gain == 0) snprintf(val, sizeof val, "AUTO");
            else snprintf(val, sizeof val, "%d / 10", s->gain);
            int vw = am_text_w(val, sc);
            int vx = rx_end - 22 - vw;
            am_text(fb, stride, vx, ry + 12, val, sc, srow ? t->accent : t->data);
            if (srow) {
                am_text(fb, stride, vx - 22, ry + 12, "<", sc, t->text);
                am_text(fb, stride, rx_end - 12, ry + 12, ">", sc, t->text);
            }
            am_draw_slider(fb, stride, vx - 196, ry + 14, 152, 10,
                           s->gain == 0 ? 5 : s->gain, 10,
                           s->gain == 0 ? t->data : t->accent, t->line);
        } else {
            char val[64];
            int is_enum = 0;
            if (tab == 0) {
                switch (i) {
                case 0:
                    snprintf(val, sizeof val, "%s  (%s)", AM_BANDS[s->band], AM_BAND_FULL[s->band]);
                    is_enum = 1;
                    break;
                case 4:
                    snprintf(val, sizeof val, "%s", ant_names[am_clampi(s->antenna, 0, 4)]);
                    is_enum = 1;
                    break;
                case 6:
                    snprintf(val, sizeof val, "%s", ui->scan_running ? "SCANNING 5.8G..." : "START SCAN");
                    break;
                default:
                    snprintf(val, sizeof val, "BACK TO DJI O4");
                    break;
                }
            } else {
                switch (i) {
                case 0:
                    snprintf(val, sizeof val, "%s", s->theme[0] ? s->theme : t->name);
                    is_enum = 1;
                    break;
                case 1:
                    snprintf(val, sizeof val, "%s", std_names[am_clampi(s->standard, 0, 2)]);
                    is_enum = 1;
                    break;
                case 2:
                    if (s->fine_tune == 99) snprintf(val, sizeof val, "AUTO");
                    else snprintf(val, sizeof val, "%+d MHZ", s->fine_tune);
                    is_enum = 1;
                    break;
                case 3: snprintf(val, sizeof val, "11X8 MATRIX"); break;
                case 4: snprintf(val, sizeof val, "TELEMETRY"); break;
                case 5: snprintf(val, sizeof val, "%s", s->menu_side ? "RIGHT" : "LEFT"); is_enum = 1; break;
                case 6: snprintf(val, sizeof val, "3-BLADE MENU"); break;
                default: snprintf(val, sizeof val, "BACK TO DJI O4"); break;
                }
            }
            int vw = am_text_w(val, sc);
            int vx = rx_end - 22 - vw;
            uint32_t vcol = is_exit ? 0xFFFFB830u : (srow ? t->accent : t->data);
            am_text(fb, stride, vx, ry + 12, val, sc, vcol);
            if (is_enum) {
                if (srow) {
                    am_text(fb, stride, vx - 22, ry + 12, "<", sc, t->text);
                    am_text(fb, stride, rx_end - 12, ry + 12, ">", sc, t->text);
                }
            } else {
                am_text(fb, stride, rx_end - 12, ry + 12, ">", sc, srow ? t->text : vcol);
            }
        }
        ry += rowh;
    }

    /* Clean high-contrast footer bar */
    am_blend_rect(fb, stride, x + 20, y + h - 42, w - 40, 1, t->line, 180);
    if (ui->toast[0]) {
        am_draw_pill(fb, stride, x + 24, y + h - 34, 24, ui->toast, 1,
                     t->accent, 52, t->accent, t->text);
    } else {
        const char *foot = tab_focus
            ? "LEFT/RIGHT SWITCH TAB    DOWN/OK ROWS    BACK HIDE"
            : "UP/DN ROW   L/R CHANGE   TOP=TAB   OK ACTION   BACK HIDE";
        am_text(fb, stride, x + 28, y + h - 26, foot, 1, t->quiet);
    }
    char ver_txt[32];
    snprintf(ver_txt, sizeof ver_txt, "THEME: %s", s->theme[0] ? s->theme : t->name);
    int vtw = am_text_w(ver_txt, 1);
    am_text(fb, stride, x + w - 28 - vtw, y + h - 26, ver_txt, 1, t->quiet);
}

static am_rect_t am_effective_panel(const am_theme_t *t,
                                    const am_settings_t *s);

static void am_draw(uint32_t *fb, int stride, const am_theme_t *t,
                    const am_settings_t *s, const am_status_t *st,
                    const am_ui_t *ui, const am_image_t *bg, long now_ms)
{
    if (ui->quick_drawer) {
        am_draw_quick_drawer(fb, stride, t, s, st, ui);
        return;
    }
    am_theme_t th = *t;
    th.panel = am_effective_panel(t, s);
    t = &th;
    const int x = t->panel.x, y = t->panel.y;
    const int w = t->panel.w, h = t->panel.h;
    int sc = t->font_scale;
    int alpha = am_clampi(t->bg_alpha + s->brightness, 40, 255);
    char line[256];

    am_shadow_rect(fb, stride, x, y, w, h, 10);
    if (bg && bg->px)
        am_image_blit(fb, stride, bg, x, y, w, h, alpha);
    else
        am_round_blend_rect(fb, stride, x, y, w, h, 10, t->ground, alpha);

    am_round_blend_rect(fb, stride, x + 2, y + 2, w - 4, 72, 8,
                        am_mix_rgb(t->ground, t->accent, 28), 220);
    am_round_frame_rect(fb, stride, x, y, w, h, 10, 2, t->border);
    am_round_blend_rect(fb, stride, x + 24, y + 22, 6, 34, 3, t->accent, 255);
    am_text(fb, stride, x + 42, y + 22, "ODJI", 3, t->text);

    am_draw_menu(fb, stride, t, s, st, ui, x, y, w, h);

    /* signal strip + help line */
    am_draw_signal_strip(fb, stride, t, s, st, x + 28, y + h - 116, w - 56);

    char help[192];
    int hc = 0, hid = -1;
    if (!ui->channel_panel && !ui->stats && ui->row[ui->blade] >= 0) {
        const int *hr = am_tab_rows(ui->blade, ui->tab[ui->blade], &hc);
        hid = hr[am_clampi(ui->row[ui->blade], 0, hc - 1)];
    }
    if (ui->channel_panel) {
        if (ui->scan_running)
            snprintf(help, sizeof help, "SEARCHING...   BACK CLOSE");
        else
            snprintf(help, sizeof help, "ARROWS MOVE   OK TUNE   BACK CLOSE");
    } else if (ui->stats) {
        snprintf(help, sizeof help, "BACK CLOSE");
    } else if (ui->row[ui->blade] < 0) {
        snprintf(help, sizeof help, "LEFT/RIGHT BLADE   DOWN ROWS");
    } else {
        snprintf(help, sizeof help, "%s",
                 ui->toast[0] ? ui->toast : am_row_desc(hid).help);
    }
    if (ui->trial) {
        long left = (ui->trial_deadline - now_ms) / 1000;
        snprintf(line, sizeof line, "TRIAL: KEEP WITH OK, ELSE REVERT IN %ld S",
                 left > 0 ? left : 0);
        am_text(fb, stride, x + 32, y + h - 78, line, sc, t->accent);
    } else if (ui->pending && hid >= 0) {
        char oldv[64], newv[64];
        am_row_value(hid, &ui->backup, st, oldv, sizeof oldv);
        am_row_value(hid, s, st, newv, sizeof newv);
        snprintf(line, sizeof line,
                 "PENDING: %s -> %s. OK SENDS IT, BACK UNDOES", oldv, newv);
        am_text(fb, stride, x + 32, y + h - 78, line, sc, t->accent);
    } else {
        am_text(fb, stride, x + 32, y + h - 78, help, sc, t->quiet);
    }
    if (!ui->channel_panel && !ui->stats)
        am_text(fb, stride, x + 32, y + h - 48,
                "UP/DOWN ROW  LEFT/RIGHT VALUE  OK APPLY  TOP=TABS  BACK CLOSE", 1,
                t->quiet);
}

/* --------------------------------------------------------------- input -- */

static void am_toast(am_ui_t *ui, const char *msg)
{
    snprintf(ui->toast, sizeof ui->toast, "%s", msg);
    ui->toast_until = (long)(time(NULL) * 1000) + 2500;
}

static int am_change(int id, am_settings_t *s, int dir, int theme_count)
{
    switch (id) {
    case R_THEME:
        if (theme_count > 0) {
            s->theme_idx = (s->theme_idx + dir + theme_count) % theme_count;
            s->theme[0] = 0; /* resolved by the runtime after reload */
        }
        return 1;
    case R_MENU_SIDE: s->menu_side ^= 1; return 1;
    case R_BRIGHT: s->brightness = am_clampi(s->brightness + dir * 5, -100, 100); return 1;
    case R_DEBUG: s->debug ^= 1; return 1;
    case R_DVR_SOURCE: s->dvr_source ^= 1; return 1;
    case R_DVR_QUALITY: {
        int v[] = {4, 6, 8};
        int i = 0;
        while (i < 2 && v[i] != s->dvr_quality) i++;
        i = (i + dir + 3) % 3;
        s->dvr_quality = v[i];
        return 1;
    }
    case R_DVR_LOG: s->dvr_log = (s->dvr_log + dir + 3) % 3; return 1;
    case R_STARTUP: s->startup ^= 1; return 1;
    case R_MODE: s->mode ^= 1; return 1;
    case R_BAND: s->band = (s->band + dir + 11) % 11; s->freq_mhz = AM_BAND_FREQ[s->band][s->channel]; return 1;
    case R_CHANNEL: s->channel = (s->channel + dir + 8) % 8; s->freq_mhz = AM_BAND_FREQ[s->band][s->channel]; return 1;
    case R_FREQ: s->freq_mhz = am_clampi(s->freq_mhz + dir, 4900, 6000); return 1;
    case R_FINE:
        if (s->fine_tune == 99) s->fine_tune = dir > 0 ? -3 : 3;
        else {
            s->fine_tune += dir;
            if (s->fine_tune > 3) s->fine_tune = 99;
            if (s->fine_tune < -3) s->fine_tune = 99;
        }
        return 1;
    case R_SEARCH_BANDS: s->scan_bands ^= 1; return 1;
    case R_STANDARD: s->standard = (s->standard + dir + 3) % 3; return 1;
    case R_VIDEO_MODE: s->video_mode = (s->video_mode + dir + 3) % 3; return 1;
    case R_CONTRAST: s->contrast = am_clampi(s->contrast + dir * 10, 0, 300); return 1;
    case R_SAT: s->saturation = am_clampi(s->saturation + dir * 10, 0, 400); return 1;
    case R_ASPECT: s->aspect = (s->aspect + dir + 3) % 3; return 1;
    case R_MIRROR: s->mirror ^= 1; return 1;
    case R_FLIP: s->flip ^= 1; return 1;
    case R_PRESET_SLOT: s->preset_slot = (s->preset_slot + dir + 3) % 3; return 1;
    case R_ANTENNA: s->antenna = (s->antenna + dir + 5) % 5; return 1;
    case R_GAIN:
        if (s->gain == 0) s->gain = dir > 0 ? 1 : 10;
        else {
            s->gain += dir;
            if (s->gain > 10) s->gain = 0;
            if (s->gain < 0) s->gain = 0;
        }
        return 1;
    case R_BANNER: s->banner = (s->banner + dir + 3) % 3; return 1;
    case R_SIGNAL_READOUT: s->signal_readout = (s->signal_readout + dir + 3) % 3; return 1;
    case R_WITHOUT: s->without_signal = (s->without_signal + dir + 3) % 3; return 1;
    case R_AIR_BITRATE: return 1;
    case R_AIR_ANTIFLICKER: return 1;
    case R_AIR_ROTATE: return 1;
    case R_AIR_MCS: return 1;
    }
    return 0;
}

static int am_is_backend_row(int id)
{
    switch (id) {
    case R_MODE: case R_BAND: case R_CHANNEL: case R_FREQ: case R_FINE:
    case R_STANDARD: case R_VIDEO_MODE: case R_ASPECT: case R_ANTENNA: case R_GAIN:
        return 1;
    default:
        return 0;
    }
}

/* Returns: 0 continue, 1 close, 2 theme changed, 3 apply/save */
int am_input(am_ui_t *ui, am_settings_t *s, am_status_t *st, int key,
             long now_ms, int theme_count)
{
    ui->action[0] = 0;
    if (ui->scan_running && now_ms > ui->scan_start + 8000)
        ui->scan_running = 0;
    /* trial expiry */
    if (ui->trial && now_ms >= ui->trial_deadline) {
        s->mode = ui->trial_prev;
        ui->trial = 0;
        am_toast(ui, "TRIAL REVERTED");
        ui->dirty = 1;
        ui->backend_dirty = 1;
        return 3;
    }
    if (key == 158 || key == 1) { /* BACK or ESC */
        if (ui->stats) {
            ui->stats = 0;
            if (ui->from_quick) { ui->quick_drawer = 1; ui->from_quick = 0; }
            return 0;
        }
        if (ui->channel_panel) {
            ui->channel_panel = 0;
            if (ui->from_quick) { ui->quick_drawer = 1; ui->from_quick = 0; }
            return 0;
        }
        if (ui->editing) {
            int was_theme = 0;
            int c2 = 0;
            const int *rr = am_tab_rows(ui->blade, ui->tab[ui->blade], &c2);
            if (rr && c2 > 0)
                was_theme = rr[am_clampi(ui->row[ui->blade], 0, c2 - 1)] ==
                            R_THEME;
            *s = ui->backup;
            ui->editing = 0;
            ui->pending = 0;
            ui->trial = 0;
            return was_theme ? 2 : 0;
        }
        if (ui->pending) {
            *s = ui->backup;
            ui->pending = 0;
            return 0;
        }
        if (ui->trial) {
            s->mode = ui->trial_prev;
            ui->trial = 0;
            am_toast(ui, "TRIAL REVERTED");
            ui->dirty = 1;
            ui->backend_dirty = 1;
            return 3;
        }
        if (!ui->quick_drawer && ui->from_quick) {
            ui->quick_drawer = 1;
            ui->from_quick = 0;
            return 0;
        }
        return 1;
    }

    /* 2-Tab Glassmorphic Quick HUD navigation (Goggles 3 5D stick: 108=UP, 103=DOWN, 106=LEFT, 105=RIGHT) */
    if (ui->quick_drawer) {
        int tab = am_clampi(ui->quick_tab, 0, 1);
        /* Tab header focus (quick_row == -1) */
        if (ui->quick_row < 0) {
            if (key == 106 || key == 105) { ui->quick_tab = tab ^ 1; return 0; }
            if (key == 103 || key == 28)  { ui->quick_row = 0; return 0; }
            if (key == 108)               { ui->quick_row = AM_QD_ROWS - 1; return 0; }
            return 0;
        }
        int r = am_clampi(ui->quick_row, 0, AM_QD_ROWS - 1);
        if (key == 108) { /* physical UP: from row 0 moves cleanly into Tab Bar! */
            ui->quick_row = (r == 0) ? -1 : (r - 1);
            return 0;
        }
        if (key == 103) { /* physical DOWN */
            ui->quick_row = (r + 1 < AM_QD_ROWS) ? (r + 1) : -1;
            return 0;
        }
        if (key == 106 || key == 105) {
            int dir = (key == 105) ? 1 : -1;
            if (tab == 0) {
                if (r == 0) { am_change(R_BAND, s, dir, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 1) { am_change(R_CHANNEL, s, dir, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 2) { am_change(R_VIDEO_MODE, s, dir, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 3) { am_change(R_ASPECT, s, dir, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 4) { am_change(R_ANTENNA, s, dir, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 5) { am_change(R_GAIN, s, dir, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                /* Action rows: LEFT/RIGHT conveniently switches quick tabs */
                ui->quick_tab = tab ^ 1;
                return 0;
            } else {
                if (r == 0) { am_change(R_THEME, s, dir, theme_count); ui->dirty = 1; return 2; }
                if (r == 1) { am_change(R_STANDARD, s, dir, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 2) { am_change(R_FINE, s, dir, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 5) { am_change(R_MENU_SIDE, s, dir, theme_count); ui->dirty = 1; return 3; }
                ui->quick_tab = tab ^ 1;
                return 0;
            }
        }
        if (key == 28) { /* OK */
            if (tab == 0) {
                if (r == 0) { am_change(R_BAND, s, 1, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 1) { am_change(R_CHANNEL, s, 1, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 2) { am_change(R_VIDEO_MODE, s, 1, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 3) { am_change(R_ASPECT, s, 1, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 4) { am_change(R_ANTENNA, s, 1, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 5) { am_change(R_GAIN, s, 1, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 6) {
                    ui->scan_running = 1;
                    ui->scan_start = now_ms;
                    snprintf(ui->action, sizeof ui->action, "search common");
                    am_toast(ui, "SCANNING 5.8 GHZ...");
                    return 3;
                }
            } else {
                if (r == 0) { am_change(R_THEME, s, 1, theme_count); ui->dirty = 1; return 2; }
                if (r == 1) { am_change(R_STANDARD, s, 1, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 2) { am_change(R_FINE, s, 1, theme_count); ui->dirty = 1; ui->backend_dirty = 1; return 3; }
                if (r == 3) {
                    ui->quick_drawer = 0;
                    ui->from_quick = 1;
                    ui->channel_panel = 1;
                    ui->chan_band = s->band;
                    ui->chan_ch = s->channel;
                    return 0;
                }
                if (r == 4) {
                    ui->quick_drawer = 0;
                    ui->from_quick = 1;
                    ui->stats = 1;
                    return 0;
                }
                if (r == 5) { am_change(R_MENU_SIDE, s, 1, theme_count); ui->dirty = 1; return 3; }
                if (r == 6) {
                    ui->quick_drawer = 0;
                    ui->from_quick = 1;
                    ui->blade = 1;
                    ui->tab[1] = 0;
                    ui->row[1] = 0;
                    return 0;
                }
            }
            if (r == 7) {
                if (st->armed) { am_toast(ui, "REFUSED: ARMED"); return 0; }
                s->mode = 0;
                ui->dirty = 1;
                snprintf(ui->action, sizeof ui->action, "set-mode digital");
                am_toast(ui, "REVERTING TO DIGITAL...");
                return 4;
            }
        }
        return 0;
    }

    if (ui->channel_panel) {
        /* Goggles 3 physical 5D stick (rotated 180 deg): 108=UP, 103=DOWN, 106=LEFT, 105=RIGHT */
        if (key == 108) ui->chan_band = (ui->chan_band + 10) % 11;     /* physical UP */
        else if (key == 103) ui->chan_band = (ui->chan_band + 1) % 11; /* physical DOWN */
        else if (key == 106) ui->chan_ch = (ui->chan_ch + 7) % 8;      /* physical LEFT */
        else if (key == 105) ui->chan_ch = (ui->chan_ch + 1) % 8;      /* physical RIGHT */
        else if (key == 28) {
            s->band = ui->chan_band;
            s->channel = ui->chan_ch;
            s->freq_mhz = AM_BAND_FREQ[s->band][s->channel];
            ui->dirty = 1;
            ui->backend_dirty = 1;
            am_toast(ui, "CHANNEL TUNED");
            return 3;
        }
        return 0;
    }
    if (ui->stats) return 0;

    if (ui->row[ui->blade] < 0) {
        if (key == 106 || key == 105) {
            /* 106 = physical LEFT (-1), 105 = physical RIGHT (+1) -> moves left-to-right! */
            int dir = (key == 105) ? 1 : -1;
            int nt = am_tab_count(ui->blade);
            int t = ui->tab[ui->blade] + dir;
            if (t < 0) {
                ui->blade = (ui->blade + 2) % 3;
                ui->tab[ui->blade] = am_tab_count(ui->blade) - 1;
            } else if (t >= nt) {
                ui->blade = (ui->blade + 1) % 3;
                ui->tab[ui->blade] = 0;
            } else {
                ui->tab[ui->blade] = t;
            }
            ui->row[ui->blade] = -1;
            return 0;
        }
        if (key == 103 || key == 28) { ui->row[ui->blade] = 0; return 0; } /* physical DOWN or OK enters rows */
        return 0;
    }

    int count = 0;
    const int *rows = am_tab_rows(ui->blade, ui->tab[ui->blade], &count);
    int sel = am_clampi(ui->row[ui->blade], 0, count - 1);
    int id = rows[sel];

    /* Verified on live Goggles 3 hardware: 108=UP, 103=DOWN, 106=LEFT, 105=RIGHT */
    if (key == 108) {
        ui->row[ui->blade] = (sel == 0) ? -1 : sel - 1;
        return 0;
    }
    if (key == 103) {
        ui->row[ui->blade] = (sel + 1) % count;
        return 0;
    }

    /* Direct, zero-friction LEFT/RIGHT editing on setting rows! */
    if (key == 106 || key == 105) {
        am_rowdesc_t d = am_row_desc(id);
        int dir = (key == 105) ? 1 : -1; /* 106 = physical LEFT (-1), 105 = physical RIGHT (+1) */
        if (d.kind == 0 && id != R_MODE) {
            am_change(id, s, dir, theme_count);
            ui->dirty = 1;
            if (am_is_backend_row(id)) ui->backend_dirty = 1;
            return (id == R_THEME) ? 2 : 3;
        }
        if (id == R_MODE) {
            am_toast(ui, "PRESS OK TO SWITCH DIGITAL/ANALOG");
            return 0;
        }
        /* Action/info rows: LEFT/RIGHT switches tabs left-to-right cleanly */
        int nt = am_tab_count(ui->blade);
        ui->tab[ui->blade] = (ui->tab[ui->blade] + dir + nt) % nt;
        ui->row[ui->blade] = 0;
        return 0;
    }

    if (key == 28) { /* OK */
        am_rowdesc_t d = am_row_desc(id);
        if (id == R_MODE) {
            if (st->armed) { am_toast(ui, "REFUSED: ARMED"); return 0; }
            s->mode ^= 1;
            ui->dirty = 1;
            ui->backend_dirty = 1;
            ui->trial = 0;
            am_toast(ui, s->mode ? "SWITCHING TO ANALOG..." : "REVERTING TO DIGITAL...");
            return 3;
        }
        if (d.kind == 0) {
            am_change(id, s, 1, theme_count);
            ui->dirty = 1;
            if (am_is_backend_row(id)) ui->backend_dirty = 1;
            return (id == R_THEME) ? 2 : 3;
        }
        if (d.kind == 2) { am_toast(ui, "READ ONLY"); return 0; }
        switch (id) {
        case R_STATS: ui->stats = 1; return 0;
        case R_DIAG:
            snprintf(ui->action, sizeof ui->action, "capture");
            am_toast(ui, "CAPTURE QUEUED");
            return 3;
        case R_SEARCH:
            ui->scan_running = 1;
            ui->scan_start = now_ms;
            snprintf(ui->action, sizeof ui->action, "search %s",
                     s->scan_bands ? "common" : "all");
            am_toast(ui, "SEARCH RUNNING");
            return 3;
        case R_PRESET_SAVE:
            snprintf(ui->action, sizeof ui->action, "save-preset %d",
                     s->preset_slot + 1);
            am_toast(ui, "PRESET SAVED");
            return 3;
        case R_PRESET_LOAD:
            snprintf(ui->action, sizeof ui->action, "load-preset %d",
                     s->preset_slot + 1);
            am_toast(ui, "PRESET LOADED");
            return 3;
        case R_RESET:
            s->brightness = 0; s->contrast = 100; s->saturation = 100;
            s->aspect = 0; s->mirror = 0; s->flip = 0;
            snprintf(ui->action, sizeof ui->action, "reset-picture");
            am_toast(ui, "PICTURE RESET");
            return 3;
        case R_SIGNAL_DETAILS: ui->stats = 1; return 0;
        case R_DVR_RECORD:
            snprintf(ui->action, sizeof ui->action, "record-toggle");
            am_toast(ui, "RECORD TOGGLE");
            return 3;
        case R_DVR_GALLERY:
            snprintf(ui->action, sizeof ui->action, "open-gallery");
            am_toast(ui, "OPEN GALLERY");
            return 3;
        case R_BACK_DIGITAL:
            if (st->armed) { am_toast(ui, "REFUSED: ARMED"); return 0; }
            s->mode = 0;
            ui->dirty = 1;
            snprintf(ui->action, sizeof ui->action, "set-mode digital");
            am_toast(ui, "BACK TO DIGITAL");
            return 4;
        case R_AIR_BIND:
            if (st->link) { am_toast(ui, "ALREADY LINKED"); return 0; }
            snprintf(ui->action, sizeof ui->action, "bind");
            am_toast(ui, "BIND STARTED");
            return 3;
        case R_AIR_CHANNEL:
            ui->channel_panel = 1;
            ui->chan_band = s->band;
            ui->chan_ch = s->channel;
            return 0;
        }
    }
    return 0;
}

/* ------------------------------------------------------------- runtime -- */
static am_rect_t am_effective_panel(const am_theme_t *t,
                                    const am_settings_t *s)
{
    am_rect_t r = t->panel;
    /* A moddable theme may declare any panel; clamp here so a 1920-wide panel
     * (or a bad y) can never blit outside the frame. */
    r.w = am_clampi(r.w, 320, AM_FRAME_W);
    r.h = am_clampi(r.h, 200, AM_FRAME_H);
    r.x = s->menu_side ? AM_FRAME_W - r.w - 60 : 60;
    r.x = am_clampi(r.x, 0, AM_FRAME_W - r.w);
    r.y = am_clampi(r.y, 0, AM_FRAME_H - r.h);
    return r;
}

static int am_same_rect(const am_rect_t *a, const am_rect_t *b)
{
    return a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h;
}

/* ---- touch: hit-test + tap semantics (opt-in, host-tested) ---- */

enum { AM_HIT_NONE = 0, AM_HIT_BLADE, AM_HIT_TAB, AM_HIT_ROW, AM_HIT_CELL,
       AM_HIT_BACK };

typedef struct { int kind, index, sub; } am_hit_t;

static int am_in_rect(int px, int py, const am_rect_t *r)
{
    return px >= r->x && px < r->x + r->w &&
           py >= r->y && py < r->y + r->h;
}

static int am_touch_map(int raw, int min, int max, int frame)
{
    if (max <= min) return am_clampi(raw, 0, frame - 1);
    long v = (long)(raw - min) * (frame - 1) / (max - min);
    return am_clampi((int)v, 0, frame - 1);
}

/* px/py are frame coordinates; t must already carry the effective panel. */
static am_hit_t am_hit_test(const am_theme_t *t, const am_ui_t *ui,
                            int px, int py)
{
    am_hit_t h = {AM_HIT_NONE, 0, 0};
    const int x = t->panel.x, y = t->panel.y;
    const int w = t->panel.w, ph = t->panel.h;
    if (px < x || px >= x + w || py < y || py >= y + ph) return h;
    /* The footer is a back/close target (rows end well above it). */
    if (py >= y + ph - 64) { h.kind = AM_HIT_BACK; return h; }
    if (ui->channel_panel) {
        for (int b = 0; b < 11; b++)
            for (int c = 0; c < 8; c++) {
                am_rect_t r;
                am_cell_rect(x, y + 130, w, b, c, &r);
                if (am_in_rect(px, py, &r)) {
                    h.kind = AM_HIT_CELL;
                    h.index = b;
                    h.sub = c;
                    return h;
                }
            }
        return h;
    }
    if (ui->stats) return h;
    for (int i = 0; i < 3; i++) {
        am_rect_t r;
        if (!am_blade_rect(t, i, &r)) break;
        if (am_in_rect(px, py, &r)) {
            h.kind = AM_HIT_BLADE;
            h.index = i;
            return h;
        }
    }
    int n = am_tab_count(ui->blade);
    for (int i = 0; i < n; i++) {
        am_rect_t r;
        if (!am_tab_rect(t, ui->blade, i, &r)) break;
        if (am_in_rect(px, py, &r)) {
            h.kind = AM_HIT_TAB;
            h.index = i;
            return h;
        }
    }
    int count = 0;
    am_tab_rows(ui->blade, ui->tab[ui->blade], &count);
    int sel = ui->row[ui->blade];
    int valid = sel >= 0;
    int ssel = valid ? am_clampi(sel, 0, count - 1) : -1;
    int first = (valid && ssel > 7) ? ssel - 7 : 0;
    for (int i = first; i < count && i < first + 8; i++) {
        am_rect_t r = {x + 24, y + 140 + (i - first) * 62 - 6, w - 48, 56};
        if (am_in_rect(px, py, &r)) {
            h.kind = AM_HIT_ROW;
            h.index = i;
            return h;
        }
    }
    return h;
}

/* Two-step taps: the first tap selects, a second tap on the same target
 * activates. That makes a stray tap unable to switch mode or tune. */
static int am_touch_input(am_ui_t *ui, am_settings_t *s, am_status_t *st,
                          const am_hit_t *h, long now_ms, int theme_count)
{
    /* Never let a blade/tab/cell tap throw away a pending edit. */
    if ((ui->editing || ui->pending) &&
        (h->kind == AM_HIT_BLADE || h->kind == AM_HIT_TAB ||
         h->kind == AM_HIT_CELL))
        return 0;
    switch (h->kind) {
    case AM_HIT_BLADE:
        if (h->index != ui->blade) {
            ui->blade = h->index;
            ui->row[ui->blade] = -1;
        }
        return 0;
    case AM_HIT_TAB:
        if (h->index != ui->tab[ui->blade]) {
            ui->tab[ui->blade] = h->index;
            ui->row[ui->blade] = 0;
        }
        return 0;
    case AM_HIT_ROW:
        if (ui->editing || ui->pending) {
            /* only the row being edited may be activated */
            if (ui->row[ui->blade] != h->index) return 0;
            return am_input(ui, s, st, 28, now_ms, theme_count);
        }
        if (ui->row[ui->blade] != h->index) {
            ui->row[ui->blade] = h->index;
            return 0;
        }
        return am_input(ui, s, st, 28, now_ms, theme_count);
    case AM_HIT_CELL:
        if (ui->chan_band != h->index || ui->chan_ch != h->sub) {
            ui->chan_band = h->index;
            ui->chan_ch = h->sub;
            return 0;
        }
        return am_input(ui, s, st, 28, now_ms, theme_count);
    case AM_HIT_BACK:
        return am_input(ui, s, st, 158, now_ms, theme_count);
    default:
        return 0;
    }
}

/* Pure backup/blit helpers, separated from the globals so the host test can
 * exercise the exact pixel-restore path the device uses. */
static void am_capture_rects(const unsigned long *surf, int nsurf, int *have,
                             uint32_t **backup, const am_rect_t *p)
{
    for (int i = 0; i < nsurf; i++) {
        if (have[i]) continue;
        uint32_t *nb = realloc(backup[i], (size_t)p->w * p->h * 4);
        if (!nb) continue;
        backup[i] = nb;
        uint32_t *fb = (uint32_t *)surf[i];
        for (int j = 0; j < p->h; j++)
            memcpy(backup[i] + (long)j * p->w,
                   fb + (long)(p->y + j) * AM_FRAME_W + p->x,
                   (size_t)p->w * 4);
        have[i] = 1;
    }
}

static void am_restore_rects(const unsigned long *surf, int nsurf, int *have,
                             uint32_t **backup, const am_rect_t *p)
{
    for (int i = 0; i < nsurf; i++) {
        if (!have[i]) continue;
        uint32_t *fb = (uint32_t *)surf[i];
        for (int j = 0; j < p->h; j++)
            memcpy(fb + (long)(p->y + j) * AM_FRAME_W + p->x,
                   backup[i] + (long)j * p->w, (size_t)p->w * 4);
        have[i] = 0;
    }
}

static void am_blit_rect(uint32_t *canvas, const unsigned long *surf, int nsurf,
                         const int *have, const am_rect_t *p)
{
    size_t row = (size_t)p->w * sizeof(uint32_t);
    for (int i = 0; i < nsurf; i++) {
        if (!have[i]) continue;
        uint32_t *fb = (uint32_t *)surf[i];
        for (int j = 0; j < p->h; j++)
            memcpy(fb + (long)(p->y + j) * AM_FRAME_W + p->x,
                   canvas + (long)(p->y + j) * AM_FRAME_W + p->x, row);
    }
}

int am_maps_find(const char *text, unsigned long *out, int max)
{
    const unsigned long want =
        (unsigned long)AM_FRAME_W * AM_FRAME_H * 4;
    int count = 0;
    const char *p = text;
    while (p && *p && count < max) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[1024];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        char *dash = strchr(line, '-');
        if (dash) {
            unsigned long start = strtoul(line, NULL, 16);
            unsigned long end = strtoul(dash + 1, NULL, 16);
            /* Only the live 1920x1080 ARGB surfaces may be written to. Any
             * other dmabuf (video frames, smaller buffers) would be corrupted
             * by a full-frame blit. */
            if (start && end > start && (end - start) == want &&
                strstr(line, "dmabuf")) {
                int dup = 0;
                for (int i = 0; i < count; i++)
                    if (out[i] == start) { dup = 1; break; }
                if (!dup) out[count++] = start;
            }
        }
        p = nl ? nl + 1 : NULL;
    }
    return count;
}

#ifndef ODJI_ANALOG_TEST

#include <pthread.h>
#include <dlfcn.h>
#include <dirent.h>
#include <linux/input.h>
#include <sys/ioctl.h>

static volatile int g_run;
static pthread_t g_thread;
static unsigned long g_surf[AM_MAX_SURF];
static int g_nsurf;
static uint32_t *g_backup[AM_MAX_SURF];
static int g_have[AM_MAX_SURF];
static uint32_t *g_canvas;
static am_theme_t g_theme;
static am_settings_t g_set;
static am_status_t g_st;
static am_ui_t g_ui;
static am_image_t g_bg;
static volatile int g_on;
static int g_pre_push_registered;
static int (*g_repush)(void);
static long g_last_render, g_last_repush, g_last_scan, g_last_theme;
static long g_last_status;
static am_rect_t g_panel;      /* geometry the backups were captured from */
static int g_panel_valid;
static time_t g_theme_mtime;
static int g_theme_count;
static char g_theme_names[16][64];
static pthread_mutex_t g_state_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile unsigned long g_menu_rev = 1;
static unsigned long g_layer_rev = 0;
static am_rect_t g_layer_rect = {0, 0, 0, 0};

static void am_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(AM_LOG_FILE, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static long am_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int am_read_file(const char *path, char *buf, size_t n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t got = fread(buf, 1, n - 1, f);
    fclose(f);
    buf[got] = 0;
    return (int)got;
}

static void am_write_conf(void)
{
    char buf[1024];
    am_settings_format(buf, sizeof buf, &g_set);
    /* Write-then-rename: a kill mid-write must never leave a truncated conf. */
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", AM_CONF_FILE);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    int ok = fputs(buf, f) >= 0 && fflush(f) == 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok) { unlink(tmp); return; }
    if (rename(tmp, AM_CONF_FILE) != 0) unlink(tmp);
}

static void am_append_cmd(const char *fmt, ...)
{
    /* Bound the command queue: a backend that stops consuming must not let
     * analog.cmd grow without limit. Rotate once past 64 KiB. */
    struct stat st;
    if (stat(AM_CMD_FILE, &st) == 0 && st.st_size > 64 * 1024) {
        char old[256];
        snprintf(old, sizeof old, "%s.1", AM_CMD_FILE);
        rename(AM_CMD_FILE, old);
    }
    FILE *f = fopen(AM_CMD_FILE, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static void am_apply_actions(void)
{
    if (g_set.mode)
        am_append_cmd("set-mode analog band %s ch %d freq %d",
                      AM_BANDS[g_set.band], g_set.channel + 1, g_set.freq_mhz);
    else
        am_append_cmd("set-mode digital");
    am_append_cmd("set-standard %d", g_set.standard);
    am_append_cmd("set-vmode %d", g_set.video_mode);
    am_append_cmd("set-aspect %d", g_set.aspect);
    am_append_cmd("set-antenna %d", g_set.antenna);
    am_append_cmd("set-finetune %d", g_set.fine_tune == 99 ? 0 : g_set.fine_tune);
    am_append_cmd("set-gain %d", g_set.gain);
}

static void am_load_theme(int idx)
{
    char path[256], json[8192];
    snprintf(path, sizeof path, "%s/%s/theme.json", AM_THEME_DIR,
             g_theme_names[idx]);
    if (am_read_file(path, json, sizeof json) < 0) {
        am_log("theme missing: %s", path);
        am_theme_defaults(&g_theme);
        return;
    }
    am_theme_parse(json, &g_theme);
    snprintf(g_set.theme, sizeof g_set.theme, "%s", g_theme_names[idx]);
    g_set.theme_idx = idx;
    am_image_free(&g_bg);
    if (g_theme.bg_image[0]) {
        char ip[256];
        snprintf(ip, sizeof ip, "%s/%s/%s", AM_THEME_DIR,
                 g_theme_names[idx], g_theme.bg_image);
        if (am_ppm_load(ip, &g_bg) != 0) am_log("bg load failed: %s", ip);
    }
    struct stat st;
    g_theme_mtime = stat(path, &st) == 0 ? st.st_mtime : 0;
    am_log("theme: %s (%s)", g_theme.name, g_theme_names[idx]);
}

static int am_cmp_name(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static void am_scan_themes(void)
{
    g_theme_count = 0;
    DIR *d = opendir(AM_THEME_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && g_theme_count < 16) {
            if (e->d_name[0] == '.') continue;
            char p[256];
            snprintf(p, sizeof p, "%s/%s/theme.json", AM_THEME_DIR, e->d_name);
            if (access(p, F_OK) == 0)
                snprintf(g_theme_names[g_theme_count++],
                         sizeof g_theme_names[0], "%s", e->d_name);
        }
        closedir(d);
    }
    if (g_theme_count == 0) {
        snprintf(g_theme_names[0], sizeof g_theme_names[0], "%s",
                 AM_DEFAULT_THEME);
        g_theme_count = 1;
    }
    qsort(g_theme_names, (size_t)g_theme_count, sizeof g_theme_names[0],
          am_cmp_name);
    int idx = -1;
    for (int i = 0; i < g_theme_count; i++)
        if (!strcmp(g_theme_names[i], g_set.theme)) { idx = i; break; }
    if (idx < 0) {
        idx = 0;
        snprintf(g_set.theme, sizeof g_set.theme, "%s", g_theme_names[0]);
    }
    g_set.theme_idx = idx;
}

static void am_handle_result(int r)
{
    if (r == 1) {
        unlink(AM_FLAG_ON);
        am_log("back -> close");
    } else if (r == 2) {
        pthread_mutex_lock(&g_state_mtx);
        int want = g_set.theme_idx;
        am_scan_themes();
        if (want >= 0 && want < g_theme_count) g_set.theme_idx = want;
        am_load_theme(g_set.theme_idx);
        char tmsg[64];
        snprintf(tmsg, sizeof tmsg, "THEME: %s", g_set.theme);
        am_toast(&g_ui, tmsg);
        g_menu_rev++;
        pthread_mutex_unlock(&g_state_mtx);
        am_write_conf();
    } else if (r == 3 || r == 4) {
        am_write_conf();
        if (g_ui.action[0]) {
            am_append_cmd("%s", g_ui.action);
            g_ui.action[0] = 0;
        }
        if (g_ui.backend_dirty) {
            am_apply_actions();
            g_ui.backend_dirty = 0;
        }
        am_log("apply: mode=%d theme=%s", g_set.mode, g_theme.name);
        if (r == 4) {
            unlink(AM_FLAG_ON);
            am_log("apply -> close");
        }
    }
}

static int am_scan_maps(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    size_t cap = 1 << 20, off = 0;
    char *buf = malloc(cap);
    if (!buf) { fclose(f); return 0; }
    for (;;) {
        if (off + 65536 > cap) {
            char *nb = realloc(buf, cap * 2);
            if (!nb) break;
            buf = nb;
            cap *= 2;
        }
        size_t got = fread(buf + off, 1, 65536, f);
        off += got;
        if (got < 65536) break;
    }
    fclose(f);
    buf[off < cap ? off : cap - 1] = 0;
    g_nsurf = am_maps_find(buf, g_surf, AM_MAX_SURF);
    free(buf);
    return g_nsurf;
}

static void am_drop_backups(void)
{
    for (int i = 0; i < AM_MAX_SURF; i++) {
        free(g_backup[i]);
        g_backup[i] = NULL;
        g_have[i] = 0;
    }
    g_panel_valid = 0;
}

static void am_blit(void)
{
    if (!g_canvas || !g_on || g_nsurf <= 0 || !g_panel_valid) return;
    am_blit_rect(g_canvas, g_surf, g_nsurf, g_have, &g_panel);
}

static int am_live_analog_active(void)
{
    return (access("/tmp/odji-sdr-shm.bin", F_OK) == 0 ||
            access("/tmp/odji-sdr-canvas.bin", F_OK) == 0);
}

ODJI_MOD_API_EXPORT unsigned long odji_analog_menu_version(void)
{
    return g_on ? g_menu_rev : 0UL;
}

/* Pre-renders the menu into cached RGBA g_canvas ONLY when g_menu_rev changes,
 * then composites only the active menu bounding rect onto caller's cached RAM
 * framebuffer using branchless ARM64 NEON (8 px/iter, ~0.2 ms Quick HUD). */
ODJI_MOD_API_EXPORT int odji_analog_menu_composite_rect(uint32_t *fb, int stride,
                                                        int *out_x, int *out_y,
                                                        int *out_w, int *out_h)
{
    if (!fb || stride < AM_FRAME_W || !g_on || !g_canvas) return 0;
    pthread_mutex_lock(&g_state_mtx);
    if (!g_on) {
        pthread_mutex_unlock(&g_state_mtx);
        return 0;
    }
    unsigned long rev = g_menu_rev;
    if (g_layer_rev != rev) {
        am_rect_t r;
        if (g_ui.quick_drawer) {
            r.x = AM_QD_X - AM_QD_PAD;
            r.y = AM_QD_Y - AM_QD_PAD;
            r.w = AM_QD_W + 2 * AM_QD_PAD;
            r.h = AM_QD_H + 2 * AM_QD_PAD;
        } else {
            r = am_effective_panel(&g_theme, &g_set);
            r.x -= AM_QD_PAD; r.y -= AM_QD_PAD;
            r.w += 2 * AM_QD_PAD; r.h += 2 * AM_QD_PAD;
        }
        if (r.x < 0) { r.w += r.x; r.x = 0; }
        if (r.y < 0) { r.h += r.y; r.y = 0; }
        if (r.x + r.w > AM_FRAME_W) r.w = AM_FRAME_W - r.x;
        if (r.y + r.h > AM_FRAME_H) r.h = AM_FRAME_H - r.y;

        /* Clear old rect too if layout switched (Quick HUD <-> Full Menu) */
        if (g_layer_rect.w > 0 && g_layer_rect.h > 0) {
            int oy0 = g_layer_rect.y < 0 ? 0 : g_layer_rect.y;
            int oy1 = g_layer_rect.y + g_layer_rect.h > AM_FRAME_H ? AM_FRAME_H : g_layer_rect.y + g_layer_rect.h;
            int ox0 = g_layer_rect.x < 0 ? 0 : g_layer_rect.x;
            int ox1 = g_layer_rect.x + g_layer_rect.w > AM_FRAME_W ? AM_FRAME_W : g_layer_rect.x + g_layer_rect.w;
            if (ox1 > ox0) {
                for (int py = oy0; py < oy1; py++)
                    memset(g_canvas + (long)py * AM_FRAME_W + ox0, 0, (size_t)(ox1 - ox0) * 4u);
            }
        }
        for (int py = r.y; py < r.y + r.h; py++) {
            memset(g_canvas + (long)py * AM_FRAME_W + r.x, 0, (size_t)r.w * 4u);
        }
        am_draw(g_canvas, AM_FRAME_W, &g_theme, &g_set, &g_st, &g_ui, &g_bg, am_now_ms());
        g_layer_rect = r;
        g_layer_rev = rev;
    }
    am_rect_t r = g_layer_rect;
    int x0 = r.x < 0 ? 0 : r.x;
    int y0 = r.y < 0 ? 0 : r.y;
    int x1 = r.x + r.w > AM_FRAME_W ? AM_FRAME_W : r.x + r.w;
    int y1 = r.y + r.h > AM_FRAME_H ? AM_FRAME_H : r.y + r.h;
    if (out_x) *out_x = x0;
    if (out_y) *out_y = y0;
    if (out_w) *out_w = x1 - x0;
    if (out_h) *out_h = y1 - y0;
    for (int py = y0; py < y1; py++) {
        const uint32_t *src = g_canvas + (long)py * AM_FRAME_W;
        uint32_t *dst = fb + (long)py * stride;
        int px = x0;
#ifdef __ARM_NEON
        uint8x8_t v255_8 = vdup_n_u8(255u);
        uint16x8_t v255_16 = vdupq_n_u16(255u);
        for (; px + 8 <= x1; px += 8) {
            uint8x8x4_t s = vld4_u8((const uint8_t *)(src + px));
            uint8x8x4_t d = vld4_u8((const uint8_t *)(dst + px));
            uint8x8_t a  = s.val[3];
            uint8x8_t ia = vsub_u8(v255_8, a);
            uint8x8x4_t o;
            o.val[0] = vshrn_n_u16(vmlal_u8(vmlal_u8(v255_16, s.val[0], a), d.val[0], ia), 8);
            o.val[1] = vshrn_n_u16(vmlal_u8(vmlal_u8(v255_16, s.val[1], a), d.val[1], ia), 8);
            o.val[2] = vshrn_n_u16(vmlal_u8(vmlal_u8(v255_16, s.val[2], a), d.val[2], ia), 8);
            o.val[3] = v255_8;
            vst4_u8((uint8_t *)(dst + px), o);
        }
#endif
        for (; px < x1; px++) {
            uint32_t s = src[px];
            uint32_t a = s >> 24;
            uint32_t a256 = a + (a >> 7); /* 0->0, 255->256 exact branchless */
            uint32_t ia = 256u - a256;
            uint32_t d = dst[px];
            uint32_t rb = (((s & 0x00ff00ffu) * a256 + (d & 0x00ff00ffu) * ia) >> 8) & 0x00ff00ffu;
            uint32_t g  = (((s & 0x0000ff00u) * a256 + (d & 0x0000ff00u) * ia) >> 8) & 0x0000ff00u;
            dst[px] = 0xff000000u | rb | g;
        }
    }
    pthread_mutex_unlock(&g_state_mtx);
    return 1;
}

ODJI_MOD_API_EXPORT int odji_analog_menu_composite(uint32_t *fb, int stride)
{
    return odji_analog_menu_composite_rect(fb, stride, NULL, NULL, NULL, NULL);
}

static void am_pre_push(void)
{
    if (am_live_analog_active()) return;
    am_blit();
}

static int am_register_pre_push(void)
{
    typedef void (*set_fn)(void (*)(void));
    set_fn set = (set_fn)dlsym(RTLD_DEFAULT,
                                "odji_display_hook_set_pre_push");
    if (!set) return -1;
    set(am_pre_push);
    g_repush = (int (*)(void))dlsym(RTLD_DEFAULT,
                                    "odji_display_hook_repush");
    g_pre_push_registered = 1;
    am_log("pre-push hook registered");
    return 0;
}

/* Put the stock pixels back for the geometry the backups came from. */
static void am_restore_all(const am_rect_t *p)
{
    am_restore_rects(g_surf, g_nsurf, g_have, g_backup, p);
}

/* Snapshot the pixels under the panel once per surface. */
static void am_capture_all(const am_rect_t *p)
{
    am_capture_rects(g_surf, g_nsurf, g_have, g_backup, p);
}

static unsigned long g_paint_rev = 0;

static void am_paint(int on, int was_on)
{
    /* When live Analog FPV video is active, mod_sdr_view.so composites the menu
     * directly over each live video frame in one flicker-free pass. */
    if (am_live_analog_active()) {
        if (g_panel_valid) {
            /* Do NOT restore stale stock-UI backup over live Analog video! */
            g_panel_valid = 0;
        }
        g_paint_rev = 0;
        return;
    }
    am_rect_t p = am_effective_panel(&g_theme, &g_set);
    if (on && g_nsurf > 0) {
        long now = am_now_ms();
        /* The panel can move (MENU SIDE) while it is open. Restore the old
         * area first, otherwise the previous position is left painted. */
        if (g_panel_valid && !am_same_rect(&g_panel, &p)) {
            am_restore_all(&g_panel);
            g_panel_valid = 0;
            g_paint_rev = 0; /* redraw at the new position at once */
        }
        if (!g_panel_valid) {
            g_panel = p;
            g_panel_valid = 1;
            g_paint_rev = 0;
        }
        am_capture_all(&g_panel);
        unsigned long rev = g_menu_rev;
        int need_draw = (g_paint_rev != rev) || (g_ui.trial && (now - g_last_render >= 500));
        if (g_canvas && need_draw) {
            /* Seed cached canvas with captured background pixels (or solid dark) so
             * SWAR alpha blending looks crisp and never reads uncached DMA-BUF. */
            for (int j = 0; j < g_panel.h; j++) {
                uint32_t *row = g_canvas + (long)(g_panel.y + j) * AM_FRAME_W + g_panel.x;
                if (g_have[0] && g_backup[0]) {
                    memcpy(row, g_backup[0] + (long)j * g_panel.w, (size_t)g_panel.w * 4u);
                } else {
                    for (int i = 0; i < g_panel.w; i++) row[i] = 0xFF000000u;
                }
            }
            am_draw(g_canvas, AM_FRAME_W, &g_theme, &g_set, &g_st, &g_ui,
                    &g_bg, now);
            g_last_render = now;
            g_paint_rev = rev;
            g_layer_rev = 0; /* invalidate Analog-mode RGBA cache if mode switches later */
            am_blit();
            if (g_repush) {
                g_repush();
                g_last_repush = now;
            }
        }
    } else if (!on && was_on) {
        if (g_panel_valid) {
            am_restore_all(&g_panel);
            g_panel_valid = 0;
        }
        g_paint_rev = 0;
        am_log("restored");
    }
}

static void *am_worker(void *arg)
{
    (void)arg;
    am_log("worker start");
    int was_on = 0, fd0 = -1, fd2 = -1, fd3 = -1;
    long opened_ms = 0;
    int fdt = -1;
    int axmin = 0, axmax = 0, aymin = 0, aymax = 0;
    int tx = 0, ty = 0, touching = 0;
    long last_tap = 0;
    while (g_run) {
        long ms = am_now_ms();
        if (ms - g_last_scan > 2000) {
            g_nsurf = am_scan_maps();
            g_last_scan = ms;
            if (!g_pre_push_registered) am_register_pre_push();
        }
        int on = access(AM_FLAG_ON, F_OK) == 0;
        if (!on) g_on = 0;
        if (on && !was_on) {
            pthread_mutex_lock(&g_state_mtx);
            char buf[2048];
            if (am_read_file(AM_CONF_FILE, buf, sizeof buf) > 0)
                am_settings_parse(buf, &g_set);
            if (am_read_file(AM_STATUS, buf, sizeof buf) > 0)
                am_status_parse(buf, &g_st);
            int live_analog = am_live_analog_active();
            g_set.mode = live_analog ? 1 : 0;
            am_scan_themes();
            am_load_theme(g_set.theme_idx);
            /* In active Analog view: open compact 2-tab Quick HUD over live video!
             * In stock Digital view: open full menu on ANALOG blade. */
            g_ui.quick_drawer = live_analog ? 1 : 0;
            g_ui.quick_tab = 0;
            g_ui.quick_row = 0;
            g_ui.from_quick = 0;
            g_ui.channel_panel = 0;
            g_ui.stats = 0;
            g_ui.blade = 1;
            g_ui.tab[1] = 0;
            g_ui.row[1] = 0;
            g_ui.editing = 0;
            g_ui.pending = 0;
            g_ui.trial = 0;
            g_ui.dirty = 0;
            g_menu_rev++;
            g_on = 1;
            pthread_mutex_unlock(&g_state_mtx);
            opened_ms = ms;
            /* Open & drain any queued evdev events (e.g. OK / Stick-UP that opened us) */
            if (fd0 < 0) fd0 = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
            if (fd2 < 0) fd2 = open("/dev/input/event2", O_RDONLY | O_NONBLOCK);
            if (fd3 < 0) fd3 = open("/dev/input/event3", O_RDONLY | O_NONBLOCK);
            for (int k = 0; k < 3; k++) {
                int f = (k == 0) ? fd0 : (k == 1 ? fd2 : fd3);
                if (f < 0) continue;
                char junk[64];
                while (syscall(SYS_read, f, junk, sizeof junk) > 0) {}
            }
            am_log("on: theme=%s mode=%d quick=%d", g_theme.name, g_set.mode, g_ui.quick_drawer);
        }
        if (on && ms - g_last_status > 1000) {
            char sbuf[2048];
            if (am_read_file(AM_STATUS, sbuf, sizeof sbuf) > 0) {
                am_status_t next_st = g_st;
                am_status_parse(sbuf, &next_st);
                if (next_st.link != g_st.link ||
                    next_st.armed != g_st.armed ||
                    next_st.signal_db != g_st.signal_db ||
                    next_st.temp_c != g_st.temp_c ||
                    next_st.recording != g_st.recording ||
                    strcmp(next_st.scan_mask, g_st.scan_mask) != 0 ||
                    (g_ui.stats && next_st.frames != g_st.frames)) {
                    pthread_mutex_lock(&g_state_mtx);
                    g_st = next_st;
                    g_menu_rev++;
                    pthread_mutex_unlock(&g_state_mtx);
                }
            }
            g_last_status = ms;
        }
        if (on && ms - g_last_theme > 2000) {
            g_last_theme = ms;
            char p[256];
            snprintf(p, sizeof p, "%s/%s/theme.json", AM_THEME_DIR,
                     g_theme_names[g_set.theme_idx]);
            struct stat stt;
            if (stat(p, &stt) == 0 && stt.st_mtime != g_theme_mtime) {
                pthread_mutex_lock(&g_state_mtx);
                am_load_theme(g_set.theme_idx);
                g_menu_rev++;
                pthread_mutex_unlock(&g_state_mtx);
            }
        }
        if (on && g_ui.toast[0] && ms > g_ui.toast_until) {
            pthread_mutex_lock(&g_state_mtx);
            g_ui.toast[0] = 0;
            g_menu_rev++;
            pthread_mutex_unlock(&g_state_mtx);
        }
        if (on && g_ui.trial && ms >= g_ui.trial_deadline) {
            pthread_mutex_lock(&g_state_mtx);
            g_set.mode = g_ui.trial_prev;
            g_ui.trial = 0;
            g_ui.editing = 0;
            g_ui.pending = 0;
            am_toast(&g_ui, "TRIAL REVERTED");
            g_menu_rev++;
            pthread_mutex_unlock(&g_state_mtx);
            am_write_conf();
            am_apply_actions();
            am_log("trial expired");
        }
        if (on && g_ui.scan_running && ms > g_ui.scan_start + 8000) {
            pthread_mutex_lock(&g_state_mtx);
            g_ui.scan_running = 0;
            g_menu_rev++;
            pthread_mutex_unlock(&g_state_mtx);
        }
        if (!on && was_on) {
            g_ui.trial = 0;
        }
        am_paint(on, was_on);
        was_on = on;

        if (on) {
            if (fd0 < 0) fd0 = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
            if (fd2 < 0) fd2 = open("/dev/input/event2", O_RDONLY | O_NONBLOCK);
            if (fd3 < 0) fd3 = open("/dev/input/event3", O_RDONLY | O_NONBLOCK);
            for (int k = 0; k < 3; k++) {
                int f = (k == 0) ? fd0 : (k == 1 ? fd2 : fd3);
                if (f < 0) continue;
                struct {
                    long sec, usec;
                    unsigned short type, code;
                    int value;
                } ev;
                while (syscall(SYS_read, f, &ev, sizeof ev) ==
                       (ssize_t)sizeof ev) {
                    if (ev.type != 1) continue;
                    /* value 1 = press, value 2 = kernel autorepeat. Repeats
                     * make long frequency/brightness edits usable; never let
                     * a repeat hit OK or BACK. */
                    /* Ignore lingering Stick-UP (108) or OK (28) events right after opening the menu */
                    if (ev.code == 108 && (ms - opened_ms) < 400L)
                        continue;
                    if (ev.code == 28 && (ms - opened_ms) < 280L)
                        continue;
                    if (ev.value == 2 &&
                        !(ev.code == 103 || ev.code == 105 ||
                          ev.code == 106 || ev.code == 108))
                        continue;
                    if (ev.value != 1 && ev.value != 2) continue;
                    pthread_mutex_lock(&g_state_mtx);
                    int r = am_input(&g_ui, &g_set, &g_st, ev.code, ms,
                                     g_theme_count);
                    g_menu_rev++;
                    pthread_mutex_unlock(&g_state_mtx);
                    am_handle_result(r);
                }
            }
            /* Opt-in touch: only read event1 while analog-touch exists. A tap
             * selects; a second tap on the same target activates. */
            if (access(AM_FLAG_TOUCH, F_OK) == 0) {
                if (fdt < 0) {
                    fdt = open("/dev/input/event1", O_RDONLY | O_NONBLOCK);
                    if (fdt >= 0) {
                        struct input_absinfo ai;
                        if (ioctl(fdt, EVIOCGABS(ABS_MT_POSITION_X), &ai) == 0 ||
                            ioctl(fdt, EVIOCGABS(ABS_X), &ai) == 0) {
                            axmin = ai.minimum;
                            axmax = ai.maximum;
                        }
                        if (ioctl(fdt, EVIOCGABS(ABS_MT_POSITION_Y), &ai) == 0 ||
                            ioctl(fdt, EVIOCGABS(ABS_Y), &ai) == 0) {
                            aymin = ai.minimum;
                            aymax = ai.maximum;
                        }
                        am_log("touch: x %d..%d y %d..%d", axmin, axmax,
                               aymin, aymax);
                    }
                }
                if (fdt >= 0) {
                    struct input_event ev;
                    int tap = 0;
                    while (read(fdt, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                        if (ev.type == EV_ABS) {
                            if (ev.code == ABS_MT_POSITION_X ||
                                ev.code == ABS_X)
                                tx = ev.value;
                            else if (ev.code == ABS_MT_POSITION_Y ||
                                     ev.code == ABS_Y)
                                ty = ev.value;
                            else if (ev.code == ABS_MT_TRACKING_ID) {
                                if (ev.value >= 0) touching = 1;
                                else if (touching) tap = 1;
                            }
                        } else if (ev.type == EV_KEY &&
                                   ev.code == BTN_TOUCH) {
                            if (ev.value) touching = 1;
                            else if (touching) tap = 1;
                        }
                        if (tap) {
                            tap = 0;
                            touching = 0;
                            if (ms - last_tap >= 200) {
                                last_tap = ms;
                                int fx = am_touch_map(tx, axmin, axmax,
                                                      AM_FRAME_W);
                                int fy = am_touch_map(ty, aymin, aymax,
                                                      AM_FRAME_H);
                                am_theme_t th = g_theme;
                                th.panel = am_effective_panel(&g_theme, &g_set);
                                am_hit_t hit = am_hit_test(&th, &g_ui, fx, fy);
                                if (hit.kind != AM_HIT_NONE) {
                                    int r = am_touch_input(
                                        &g_ui, &g_set, &g_st, &hit, ms,
                                        g_theme_count);
                                    am_handle_result(r);
                                }
                            }
                        }
                    }
                }
            } else if (fdt >= 0) {
                close(fdt);
                fdt = -1;
            }
        }
        if (!on && fdt >= 0) {
            close(fdt);
            fdt = -1;
        }
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static int am_start(void)
{
    if (g_run) return 0;
    g_run = 1;
    g_canvas = calloc((size_t)AM_FRAME_W * AM_FRAME_H, sizeof(uint32_t));
    if (!g_canvas) am_log("canvas alloc failed");
    am_theme_defaults(&g_theme);
    am_settings_defaults(&g_set);
    am_status_defaults(&g_st);
    char buf[2048];
    if (am_read_file(AM_CONF_FILE, buf, sizeof buf) > 0)
        am_settings_parse(buf, &g_set);
    am_scan_themes();
    am_load_theme(g_set.theme_idx);
    g_nsurf = am_scan_maps();
    am_log("init: themes=%d surfaces=%d", g_theme_count, g_nsurf);
    am_register_pre_push();
    if (pthread_create(&g_thread, NULL, am_worker, NULL) != 0) {
        am_log("pthread_create failed");
        g_run = 0;
        return 1;
    }
    return 0;
}

static void am_stop(void)
{
    if (!g_run) return;
    g_run = 0;
    pthread_join(g_thread, NULL);
    am_drop_backups();
    am_image_free(&g_bg);
    am_log("exit");
}

static int mod_init(void) { return am_start(); }
static void mod_exit(void) { am_stop(); }
static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb; (void)ud;
    am_log("menu register requested (%s)", label ? label : "?");
    return 0;
}
static const odji_mod_t MOD = {
    .name = "analog-menu",
    .version = AM_VERSION,
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_register_menu,
};
ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void) { return &MOD; }
__attribute__((constructor)) static void am_ctor(void)
{
    const char *a = getenv("ODJI_ANALOG_AUTOSTART");
    if (a && a[0] == '1') am_start();
}
ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return am_start();
}

#endif /* !ODJI_ANALOG_TEST */
