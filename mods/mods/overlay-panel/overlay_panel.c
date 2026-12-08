/*
 * mod_overlay_panel — on-screen status panel for the N3 stock UI (original MIT).
 *
 * Technique (documented in E420Z docs/OVERLAY-SDK.md; no code copied):
 *   - find the live 1920x1080 ARGB dmabuf surfaces in /proc/self/maps
 *     (two regions of exactly 1920*1080*4 bytes whose path contains "dmabuf");
 *   - while /data/local/tmp/odji/overlay-on exists, composite a small panel
 *     into those surfaces from a helper thread;
 *   - back up the panel rectangle before the first paint and restore it when
 *     the flag is removed or BACK (KEY_BACK=158 on /dev/input/event0) is hit.
 *
 * It never suppresses or replaces a frame: the stock UI keeps drawing and the
 * panel is a window on top, exactly like the proven E420Z paint/n3menu design.
 *
 * This mod also emits a render-health signal: /data/local/tmp/odji/overlay-health
 * says how many surfaces were found, how many panel ticks ran, and whether the
 * sampled pixels outside the panel are changing ("render=live") or frozen
 * ("render=static"). That is the health item from the parity matrix.
 *
 * Configuration: /data/local/tmp/odji/overlay.conf (or ODJI_OVERLAY_CONF)
 *   x=560 y=360 w=800 h=340 mode=BENCH bitrate=30000
 *
 * License: MIT. The panel layout, font, parser and health sampling are ours.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <ctype.h>
#include <stdarg.h>
#include <fcntl.h>
#include <sys/syscall.h>

#include "../../api.h"

#define OVR_FRAME_W 1920
#define OVR_FRAME_H 1080
#define OVR_FRAME_BYTES (OVR_FRAME_W * OVR_FRAME_H * 4)

#define OVR_STATE_DIR "/data/local/tmp/odji"
#define OVR_FLAG_ON   OVR_STATE_DIR "/overlay-on"
#define OVR_FLAG_EXIT OVR_STATE_DIR "/overlay-exit"
#define OVR_CONF      OVR_STATE_DIR "/overlay.conf"
#define OVR_HEALTH    OVR_STATE_DIR "/overlay-health"
#define OVR_LOG       OVR_STATE_DIR "/overlay-panel.log"

#define OVR_MAX_SURF 4

typedef struct {
    int x, y, w, h;
    char mode[24];
    int bitrate_kbps;
} ovr_config_t;

typedef struct {
    unsigned frames;
    int surfaces;
    int render_live;
    unsigned uptime_s;
    int bitrate_kbps;
    unsigned keys;   /* raw key events seen while the panel is open */
    int sel;         /* list selection 0..3 */
    int detail;      /* -1 = list, 0..3 = page */
    int settings;    /* STATUS page shows the settings editor */
    int settings_sel;
    int settings_saved;
} ovr_state_t;

/* --------------------------------------------------------------- config */

void ovr_config_defaults(ovr_config_t *c)
{
    memset(c, 0, sizeof *c);
    c->x = 560;
    c->y = 360;
    c->w = 800;
    c->h = 340;
    snprintf(c->mode, sizeof c->mode, "BENCH");
    c->bitrate_kbps = 0;
}

static int ovr_clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

void ovr_config_save(const char *path, const ovr_config_t *c)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "x=%d\ny=%d\nw=%d\nh=%d\nmode=%s\nbitrate=%d\n",
            c->x, c->y, c->w, c->h, c->mode, c->bitrate_kbps);
    fclose(f);
}

/* Keep the panel fully inside the frame and at a usable size. */
void ovr_config_clamp(ovr_config_t *c)
{
    c->w = ovr_clampi(c->w, 240, OVR_FRAME_W);
    c->h = ovr_clampi(c->h, 120, OVR_FRAME_H);
    c->x = ovr_clampi(c->x, 0, OVR_FRAME_W - c->w);
    c->y = ovr_clampi(c->y, 0, OVR_FRAME_H - c->h);
    if (c->bitrate_kbps < 0) c->bitrate_kbps = 0;
    c->mode[sizeof c->mode - 1] = '\0';
}

/* Parse "key=value" lines. Returns the number of recognised keys. */
int ovr_config_parse(const char *text, ovr_config_t *c)
{
    char buf[4096];
    int keys = 0;
    size_t len = strlen(text);
    if (len >= sizeof buf) len = sizeof buf - 1;
    memcpy(buf, text, len);
    buf[len] = '\0';

    char *line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        while (*line == ' ' || *line == '\t') line++;
        if (*line && *line != '#' && *line != ';') {
            char *eq = strchr(line, '=');
            if (eq) {
                *eq = '\0';
                char *k = line;
                char *v = eq + 1;
                char *e = k + strlen(k);
                while (e > k && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
                while (*v == ' ' || *v == '\t') v++;
                e = v + strlen(v);
                while (e > v && (e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'))
                    *--e = '\0';
                if (!strcmp(k, "x")) { c->x = atoi(v); keys++; }
                else if (!strcmp(k, "y")) { c->y = atoi(v); keys++; }
                else if (!strcmp(k, "w")) { c->w = atoi(v); keys++; }
                else if (!strcmp(k, "h")) { c->h = atoi(v); keys++; }
                else if (!strcmp(k, "mode")) {
                    snprintf(c->mode, sizeof c->mode, "%s", v);
                    keys++;
                } else if (!strcmp(k, "bitrate") || !strcmp(k, "bitrate_kbps")) {
                    c->bitrate_kbps = atoi(v);
                    keys++;
                }
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    ovr_config_clamp(c);
    return keys;
}

void ovr_config_load(const char *path, ovr_config_t *c)
{
    ovr_config_defaults(c);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[4096];
    size_t got = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[got] = '\0';
    ovr_config_parse(buf, c);
}

/* ----------------------------------------------------------- maps scan */

static int ovr_hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Find start addresses of 1920x1080x4 "dmabuf" mappings in a maps dump.
 * Pure function so the host test can feed it synthetic text. */
int ovr_maps_find(const char *text, unsigned long *out, int max)
{
    int count = 0;
    const char *p = text;
    while (*p && count < max) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);

        size_t i = 0;
        unsigned long start = 0;
        while (i < len && ovr_hexval(p[i]) >= 0) {
            start = (start << 4) | (unsigned long)ovr_hexval(p[i]);
            i++;
        }
        if (i > 0 && i < len && p[i] == '-') {
            i++;
            size_t j = i;
            unsigned long end = 0;
            while (j < len && ovr_hexval(p[j]) >= 0) {
                end = (end << 4) | (unsigned long)ovr_hexval(p[j]);
                j++;
            }
            if (j > i && end > start && (end - start) == OVR_FRAME_BYTES) {
                int has = 0;
                for (size_t k = 0; k + 6 <= len; k++) {
                    if (!memcmp(p + k, "dmabuf", 6)) { has = 1; break; }
                }
                if (has) out[count++] = start;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return count;
}

/* --------------------------------------------------------------- font */

/* Original 5x7 glyphs, one byte per row, low 5 bits (MSB = left column). */
typedef struct { char ch; unsigned char rows[7]; } ovr_glyph_t;

static const ovr_glyph_t OVR_GLYPHS[] = {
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
    {' ', {0x00,0x00,0x00,0x00,0x00,0x00,0x00}},
};

static const unsigned char *ovr_glyph(char ch)
{
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    for (size_t i = 0; i < sizeof OVR_GLYPHS / sizeof OVR_GLYPHS[0]; i++)
        if (OVR_GLYPHS[i].ch == ch) return OVR_GLYPHS[i].rows;
    return OVR_GLYPHS[sizeof OVR_GLYPHS / sizeof OVR_GLYPHS[0] - 1].rows;
}

/* -------------------------------------------------------------- drawing */

#define OVR_C_BG     0xFF14121Cu
#define OVR_C_BORDER 0xFFB44BFFu
#define OVR_C_TEXT   0xFFFFFFFFu
#define OVR_C_DIM    0xFFB9A6E8u
#define OVR_C_LINE   0xFF3A3A3Au
#define OVR_C_ACCENT 0xFF7A2BE0u

static void ovr_px(uint32_t *fb, int stride, int x, int y, uint32_t c)
{
    if (x < 0 || x >= OVR_FRAME_W || y < 0 || y >= OVR_FRAME_H) return;
    fb[(long)y * stride + x] = c;
}

static void ovr_rect(uint32_t *fb, int stride, int x, int y, int w, int h,
                     uint32_t c)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            ovr_px(fb, stride, x + i, y + j, c);
}

static void ovr_frame_rect(uint32_t *fb, int stride, int x, int y, int w,
                           int h, int t, uint32_t c)
{
    ovr_rect(fb, stride, x, y, w, t, c);
    ovr_rect(fb, stride, x, y + h - t, w, t, c);
    ovr_rect(fb, stride, x, y, t, h, c);
    ovr_rect(fb, stride, x + w - t, y, t, h, c);
}

static void ovr_text(uint32_t *fb, int stride, int x, int y, const char *s,
                     int scale, uint32_t c)
{
    for (int k = 0; s[k]; k++) {
        const unsigned char *g = ovr_glyph(s[k]);
        int ox = x + k * 6 * scale;
        for (int r = 0; r < 7; r++) {
            unsigned char row = g[r];
            for (int col = 0; col < 5; col++)
                if (row & (1u << (4 - col)))
                    ovr_rect(fb, stride, ox + col * scale, y + r * scale,
                             scale, scale, c);
        }
    }
}

static const char *const OVR_ROWS[4] = {
    "STATUS", "PC LINK", "ABOUT", "CLOSE"
};

/* Raw 5-way/back keys (E420Z OVERLAY-SDK.md):
 *   event3: 103 up, 108 down, 105 left, 106 right
 *   event0: 28 center, 158 back
 * Returns 1 when the panel should close. */
int ovr_nav(ovr_state_t *st, int key)
{
    if (key == 28) { /* center */
        if (st->detail >= 0) return 0;
        if (st->sel == 3) return 1; /* CLOSE */
        st->detail = st->sel;
        return 0;
    }
    if (key == 158) { /* back */
        if (st->detail >= 0) { st->detail = -1; return 0; }
        return 1;
    }
    if (st->detail >= 0) return 0;
    /* On this unit the physical 5-way vertical axis is inverted: pushing down
     * emits KEY_UP (103) and pushing up emits KEY_DOWN (108). Keep left/right
     * as before. */
    if (key == 103) { /* physical down */
        st->sel = (st->sel + 1) % 4;
        return 0;
    }
    if (key == 108) { /* physical up */
        st->sel = (st->sel + 3) % 4;
        return 0;
    }
    if (key == 105) { /* left */
        st->sel = (st->sel + 3) % 4;
        return 0;
    }
    if (key == 106) { /* right */
        st->sel = (st->sel + 1) % 4;
        return 0;
    }
    return 0;
}

static const char *const OVR_MODES[4] = {"BENCH", "PC", "LIVE", "DEBUG"};

/* STATUS-page settings editor: up/down selects a field, left/right changes it,
 * center saves to overlay.conf, back leaves the editor. */
int ovr_settings_nav(ovr_config_t *c, ovr_state_t *st, int key)
{
    if (key == 158) { st->settings = 0; return 0; }
    if (key == 28) {
        ovr_config_save(OVR_CONF, c);
        st->settings_saved = 1;
        return 0;
    }
    if (key == 103) { st->settings_sel = (st->settings_sel + 1) % 4; return 0; }
    if (key == 108) { st->settings_sel = (st->settings_sel + 3) % 4; return 0; }
    int d = (key == 106) ? 1 : (key == 105) ? -1 : 0;
    if (!d) return 0;
    switch (st->settings_sel) {
    case 0: c->w += d * 80; break;
    case 1: c->h += d * 40; break;
    case 2: {
        int i;
        for (i = 0; i < 4; i++)
            if (!strcmp(c->mode, OVR_MODES[i])) break;
        i = (i + d + 4) % 4;
        snprintf(c->mode, sizeof c->mode, "%s", OVR_MODES[i]);
        break;
    }
    case 3: c->bitrate_kbps += d * 5000; break;
    }
    ovr_config_clamp(c);
    st->settings_saved = 0;
    return 0;
}

static void ovr_draw_list(uint32_t *fb, int stride, const ovr_config_t *c,
                         const ovr_state_t *st)
{
    const int x = c->x, y = c->y, w = c->w;
    int ty = y + 82;
    for (int i = 0; i < 4; i++) {
        if (i == st->sel) {
            ovr_rect(fb, stride, x + 12, ty - 8, w - 24, 46, 0xFF3A2350u);
            ovr_rect(fb, stride, x + 12, ty - 8, 4, 46, OVR_C_BORDER);
        }
        ovr_text(fb, stride, x + 32, ty, OVR_ROWS[i], 2,
                 i == st->sel ? OVR_C_TEXT : OVR_C_DIM);
        ovr_text(fb, stride, x + w - 34, ty, ">", 2, OVR_C_DIM);
        ty += 46;
    }
    ovr_text(fb, stride, x + 28, y + c->h - 30, "UP/DOWN  CENTER  BACK",
             2, OVR_C_ACCENT);
}

static void ovr_draw_status(uint32_t *fb, int stride, const ovr_config_t *c,
                            const ovr_state_t *st)
{
    const int x = c->x, y = c->y;
    char line[96];
    int ty = y + 78;
    const int step = 34;

    snprintf(line, sizeof line, "MODE    %s", c->mode);
    ovr_text(fb, stride, x + 28, ty, line, 2, OVR_C_TEXT);
    ty += step;

    snprintf(line, sizeof line, "RENDER  %s",
             st->render_live ? "LIVE" : "STATIC");
    ovr_text(fb, stride, x + 28, ty, line, 2,
             st->render_live ? OVR_C_TEXT : OVR_C_DIM);
    ty += step;

    snprintf(line, sizeof line, "SURF    %d", st->surfaces);
    ovr_text(fb, stride, x + 28, ty, line, 2, OVR_C_DIM);
    ty += step;

    snprintf(line, sizeof line, "FRAME   %u", st->frames);
    ovr_text(fb, stride, x + 28, ty, line, 2, OVR_C_DIM);
    ty += step;

    if (c->bitrate_kbps > 0)
        snprintf(line, sizeof line, "BITRATE %d KBPS", c->bitrate_kbps);
    else
        snprintf(line, sizeof line, "BITRATE -");
    ovr_text(fb, stride, x + 28, ty, line, 2, OVR_C_DIM);
    ty += step;

    snprintf(line, sizeof line, "UPTIME  %u S  KEYS %u", st->uptime_s, st->keys);
    ovr_text(fb, stride, x + 28, ty, line, 2, OVR_C_DIM);
}

static void ovr_draw_pc(uint32_t *fb, int stride, const ovr_config_t *c,
                        const ovr_state_t *st)
{
    const int x = c->x, y = c->y;
    char line[96];
    int ty = y + 78;
    (void)st;

    ovr_text(fb, stride, x + 28, ty, "TCP 5572", 2, OVR_C_TEXT);
    ty += 34;
    ovr_text(fb, stride, x + 28, ty, "AU [U32LE][ANNEX-B]", 2, OVR_C_DIM);
    ty += 34;
    ovr_text(fb, stride, x + 28, ty, "PC DISPLAY  SKELETON", 2, OVR_C_DIM);
    ty += 34;
    if (c->bitrate_kbps > 0)
        snprintf(line, sizeof line, "TARGET %d KBPS", c->bitrate_kbps);
    else
        snprintf(line, sizeof line, "TARGET -");
    ovr_text(fb, stride, x + 28, ty, line, 2, OVR_C_DIM);
}

static void ovr_draw_about(uint32_t *fb, int stride, const ovr_config_t *c,
                           const ovr_state_t *st)
{
    const int x = c->x, y = c->y;
    int ty = y + 78;

    (void)st;
    ovr_text(fb, stride, x + 28, ty, "ODJI OVERLAY 0.1.0", 2, OVR_C_TEXT);
    ty += 34;
    ovr_text(fb, stride, x + 28, ty, "MIT / NO AGPL CODE", 2, OVR_C_DIM);
    ty += 34;
    ovr_text(fb, stride, x + 28, ty, "DMABUF WINDOW", 2, OVR_C_DIM);
    ty += 34;
    ovr_text(fb, stride, x + 28, ty, "NO FRAME SUPPRESSION", 2, OVR_C_DIM);
}

static void ovr_draw_settings(uint32_t *fb, int stride, const ovr_config_t *c,
                              const ovr_state_t *st)
{
    const int x = c->x, y = c->y, w = c->w;
    char line[96];
    int ty = y + 78;
    const int step = 34;
    static const char *const labels[4] = {"WIDTH", "HEIGHT", "MODE", "BITRATE"};
    char vals[4][32];

    ovr_text(fb, stride, x + 28, ty, "SETTINGS", 2, OVR_C_ACCENT);
    ty += step;
    snprintf(vals[0], sizeof vals[0], "%d", c->w);
    snprintf(vals[1], sizeof vals[1], "%d", c->h);
    snprintf(vals[2], sizeof vals[2], "%s", c->mode);
    snprintf(vals[3], sizeof vals[3], "%d", c->bitrate_kbps);
    for (int i = 0; i < 4; i++) {
        if (i == st->settings_sel)
            ovr_rect(fb, stride, x + 20, ty - 6, w - 40, 30, 0xFF3A2350u);
        snprintf(line, sizeof line, "%s %s", labels[i], vals[i]);
        ovr_text(fb, stride, x + 28, ty, line, 2,
                 i == st->settings_sel ? OVR_C_TEXT : OVR_C_DIM);
        ty += step;
    }
    if (st->settings_saved)
        ovr_text(fb, stride, x + 28, y + c->h - 30, "SAVED", 2, OVR_C_TEXT);
    else
        ovr_text(fb, stride, x + 28, y + c->h - 30, "LEFT/RIGHT CENTER=SAVE",
                 2, OVR_C_DIM);
}

void ovr_panel_draw(uint32_t *fb, int stride, const ovr_config_t *c,
                    const ovr_state_t *st)
{
    const int x = c->x, y = c->y, w = c->w, h = c->h;

    ovr_rect(fb, stride, x, y, w, h, OVR_C_BG);
    ovr_frame_rect(fb, stride, x, y, w, h, 4, OVR_C_BORDER);
    ovr_rect(fb, stride, x + 20, y + 20, 6, 26, OVR_C_ACCENT);
    ovr_text(fb, stride, x + 36, y + 22, "ODJI", 3, OVR_C_TEXT);
    if (st->detail >= 0)
        ovr_text(fb, stride, x + 120, y + 22, OVR_ROWS[st->detail], 2,
                 OVR_C_DIM);
    ovr_rect(fb, stride, x + 24, y + 60, w - 48, 1, OVR_C_LINE);

    if (st->detail < 0) {
        ovr_draw_list(fb, stride, c, st);
    } else {
        switch (st->detail) {
        case 0:
            if (st->settings) ovr_draw_settings(fb, stride, c, st);
            else ovr_draw_status(fb, stride, c, st);
            break;
        case 1: ovr_draw_pc(fb, stride, c, st); break;
        case 2: ovr_draw_about(fb, stride, c, st); break;
        default: ovr_draw_list(fb, stride, c, st); break;
        }
        ovr_text(fb, stride, x + 28, y + h - 30, "BACK = LIST", 2,
                 OVR_C_ACCENT);
    }
}

void ovr_panel_backup(uint32_t *fb, int stride, const ovr_config_t *c,
                      uint32_t *backup)
{
    for (int j = 0; j < c->h; j++)
        for (int i = 0; i < c->w; i++)
            backup[(long)j * c->w + i] =
                fb[(long)(c->y + j) * stride + (c->x + i)];
}

void ovr_panel_restore(uint32_t *fb, int stride, const ovr_config_t *c,
                       const uint32_t *backup)
{
    for (int j = 0; j < c->h; j++)
        for (int i = 0; i < c->w; i++)
            fb[(long)(c->y + j) * stride + (c->x + i)] =
                backup[(long)j * c->w + i];
}

/* Sample pixels outside the panel; a changing hash means the stock UI is
 * still pushing frames (render health). */
unsigned ovr_sample_hash(const uint32_t *fb, int stride, const ovr_config_t *c)
{
    static const int xs[8] = {120, 360, 600, 840, 1080, 1320, 1560, 1800};
    static const int ys[8] = {60, 200, 420, 620, 820, 960, 1020, 140};
    unsigned h = 2166136261u;
    for (int i = 0; i < 8; i++) {
        int x = xs[i], y = ys[i];
        if (x >= c->x && x < c->x + c->w && y >= c->y && y < c->y + c->h)
            continue;
        h ^= fb[(long)y * stride + x];
        h *= 16777619u;
    }
    return h;
}

/* ---------------------------------------------------------- runtime ---- */

#ifndef ODJI_OVERLAY_TEST

#include <pthread.h>
#include <sys/stat.h>
#include <dlfcn.h>

static volatile int g_run;
static pthread_t g_thread;
static unsigned long g_surf[OVR_MAX_SURF];
static int g_nsurf;
static uint32_t *g_backup[OVR_MAX_SURF];
static int g_have[OVR_MAX_SURF];
static ovr_config_t g_cfg;
static ovr_state_t g_st;
static unsigned g_prev_hash;
static int g_have_hash;
static volatile int g_on;
static int g_pre_push_registered;
static uint32_t *g_canvas;
static long g_last_render;
static int (*g_repush)(void);
static long g_last_repush;
static time_t g_t0;
static long g_last_scan;

static void ovr_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(OVR_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* Called from display-hook's duss_hal_display_push_frame detour, right before
 * the real push, so the compositor cannot overwrite the window between our
 * draw and the presented frame. */
/* Copy the already-rendered panel rectangle into each live surface with a
 * row-wise memcpy. This is a short, contiguous copy instead of a per-pixel
 * draw, so the compositor is far less likely to catch a half-drawn window. */
static void ovr_blit(void)
{
    if (!g_canvas || !g_on || g_nsurf <= 0) return;
    const int x = g_cfg.x, y = g_cfg.y, w = g_cfg.w, h = g_cfg.h;
    size_t row = (size_t)w * sizeof(uint32_t);
    for (int i = 0; i < g_nsurf; i++) {
        if (!g_have[i]) continue;
        uint32_t *fb = (uint32_t *)g_surf[i];
        for (int j = 0; j < h; j++)
            memcpy(fb + (long)(y + j) * OVR_FRAME_W + x,
                   g_canvas + (long)(y + j) * OVR_FRAME_W + x, row);
    }
}

static void ovr_pre_push(void)
{
    ovr_blit();
}

/* Called by compositor-hook from the compositor postprocess callback. The
 * composed frame is being prepared; blit the panel into the live surfaces. */
__attribute__((visibility("default")))
void odji_overlay_blit_frame(void *fb)
{
    (void)fb;
    ovr_blit();
}

static int ovr_register_pre_push(void)
{
    typedef void (*set_fn)(void (*)(void));
    set_fn set = (set_fn)dlsym(RTLD_DEFAULT,
                                "odji_display_hook_set_pre_push");
    if (!set) return -1;
    set(ovr_pre_push);
    g_repush = (int (*)(void))dlsym(RTLD_DEFAULT,
                                    "odji_display_hook_repush");
    g_pre_push_registered = 1;
    ovr_log("pre-push hook registered (repush=%p)", (void *)g_repush);
    return 0;
}

static long ovr_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int ovr_flag_on(void)
{
    return access(OVR_FLAG_ON, F_OK) == 0;
}

static void ovr_write_health(void)
{
    FILE *f = fopen(OVR_HEALTH, "w");
    if (!f) return;
    fprintf(f, "frames=%u surfaces=%d render=%s uptime_s=%u mode=%s "
               "bitrate_kbps=%d keys=%u sel=%d detail=%d\n",
            g_st.frames, g_st.surfaces, g_st.render_live ? "live" : "static",
            g_st.uptime_s, g_cfg.mode, g_cfg.bitrate_kbps, g_st.keys,
            g_st.sel, g_st.detail);
    fclose(f);
}

/* Read /proc/self/maps and refresh the surface list. */
static int ovr_scan_maps(void)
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
    buf[off < cap ? off : cap - 1] = '\0';
    g_nsurf = ovr_maps_find(buf, g_surf, OVR_MAX_SURF);
    free(buf);
    return g_nsurf;
}

static void ovr_drop_backups(void)
{
    for (int i = 0; i < OVR_MAX_SURF; i++) {
        free(g_backup[i]);
        g_backup[i] = NULL;
        g_have[i] = 0;
    }
}

static void ovr_paint(int on, int was_on)
{
    if (on && g_nsurf > 0) {
        long now = ovr_now_ms();
        for (int i = 0; i < g_nsurf; i++) {
            uint32_t *fb = (uint32_t *)g_surf[i];
            if (!g_have[i]) {
                if (!g_backup[i])
                    g_backup[i] = malloc((size_t)g_cfg.w * g_cfg.h * 4);
                if (!g_backup[i]) continue;
                ovr_panel_backup(fb, OVR_FRAME_W, &g_cfg, g_backup[i]);
                g_have[i] = 1;
            }
        }
        if (g_canvas && now - g_last_render >= 50) {
            ovr_panel_draw(g_canvas, OVR_FRAME_W, &g_cfg, &g_st);
            g_last_render = now;
        }
        if (g_canvas) ovr_blit();
        else for (int i = 0; i < g_nsurf; i++)
            ovr_panel_draw((uint32_t *)g_surf[i], OVR_FRAME_W, &g_cfg, &g_st);
        if (g_repush && now - g_last_repush >= 33) {
            g_repush();
            g_last_repush = now;
        }
        g_st.frames++;
    } else if (!on && was_on) {
        for (int i = 0; i < g_nsurf; i++) {
            if (!g_have[i]) continue;
            ovr_panel_restore((uint32_t *)g_surf[i], OVR_FRAME_W, &g_cfg,
                              g_backup[i]);
            g_have[i] = 0;
        }
        ovr_log("restored panel area");
    }
}

static void *ovr_worker(void *arg)
{
    (void)arg;
    ovr_log("worker: start");
    int was_on = 0;
    int fd = -1, fd3 = -1;
    long last_health = 0;

    while (g_run) {
        long ms = ovr_now_ms();
        if (ms - g_last_scan > 2000) {
            int n = ovr_scan_maps();
            g_st.surfaces = n;
            g_last_scan = ms;
            if (n == 0) ovr_log("no 1920x1080 dmabuf surface yet");
            if (!g_pre_push_registered) ovr_register_pre_push();
        }

        int on = ovr_flag_on();
        g_on = on;
        if (on && !was_on) {
            ovr_config_load(getenv("ODJI_OVERLAY_CONF") ?
                            getenv("ODJI_OVERLAY_CONF") : OVR_CONF, &g_cfg);
            ovr_log("panel on: x=%d y=%d w=%d h=%d mode=%s surfaces=%d",
                    g_cfg.x, g_cfg.y, g_cfg.w, g_cfg.h, g_cfg.mode, g_nsurf);
        }

        /* health sampling (stock UI keeps drawing outside the panel) */
        if (g_nsurf > 0) {
            unsigned h = ovr_sample_hash((uint32_t *)g_surf[0], OVR_FRAME_W,
                                         &g_cfg);
            if (g_have_hash && h != g_prev_hash) g_st.render_live = 1;
            g_prev_hash = h;
            g_have_hash = 1;
        }

        ovr_paint(on, was_on);
        g_st.uptime_s = (unsigned)(time(NULL) - g_t0);
        g_st.bitrate_kbps = g_cfg.bitrate_kbps;

        if (ms - last_health > 600) {
            ovr_write_health();
            last_health = ms;
        }
        was_on = on;

        /* Raw 5-way + back, read with a direct syscall so an input interposer
         * in the same process cannot swallow our own events. */
        if (fd < 0)
            fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
        if (fd3 < 0)
            fd3 = open("/dev/input/event3", O_RDONLY | O_NONBLOCK);
        for (int k = 0; k < 2; k++) {
            int f = k == 0 ? fd : fd3;
            if (f < 0) continue;
            struct {
                long sec, usec;
                unsigned short type, code;
                int value;
            } ev;
            while (syscall(SYS_read, f, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                if (ev.type != 1 /* EV_KEY */ || ev.value != 1) continue;
                if (!on) continue;
                g_st.keys++;
                if (g_st.detail == 0) {
                    if (ev.code == 28) {
                        g_st.settings = !g_st.settings;
                        g_st.settings_saved = 0;
                        continue;
                    }
                    if (g_st.settings) {
                        ovr_settings_nav(&g_cfg, &g_st, ev.code);
                        continue;
                    }
                }
                if (ovr_nav(&g_st, ev.code)) {
                    unlink(OVR_FLAG_ON);
                    FILE *x = fopen(OVR_FLAG_EXIT, "w");
                    if (x) fclose(x);
                    ovr_log("key %d -> close", ev.code);
                }
            }
        }

        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static int ovr_start(void)
{
    if (g_run) return 0;
    g_run = 1;
    g_t0 = time(NULL);
    g_last_scan = 0;
    g_st.detail = -1;
    g_st.sel = 0;
    g_canvas = calloc((size_t)OVR_FRAME_W * OVR_FRAME_H, sizeof(uint32_t));
    if (!g_canvas) ovr_log("canvas alloc failed; direct draw fallback");
    ovr_config_load(getenv("ODJI_OVERLAY_CONF") ?
                    getenv("ODJI_OVERLAY_CONF") : OVR_CONF, &g_cfg);
    g_st.surfaces = ovr_scan_maps();
    ovr_log("init: surfaces=%d conf=%s mode=%s", g_st.surfaces, OVR_CONF,
            g_cfg.mode);
    ovr_register_pre_push();
    if (pthread_create(&g_thread, NULL, ovr_worker, NULL) != 0) {
        ovr_log("pthread_create failed");
        g_run = 0;
        return 1;
    }
    return 0;
}

static void ovr_stop(void)
{
    if (!g_run) return;
    g_run = 0;
    pthread_join(g_thread, NULL);
    ovr_drop_backups();
    ovr_log("exit");
}

static int mod_init(void)
{
    return ovr_start();
}

static void mod_exit(void)
{
    ovr_stop();
}

/* Placeholder menu hook: the loader calls this with (name, NULL, NULL) until
 * the in-goggles menu bridge lands. Log it and accept. */
static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb;
    (void)ud;
    ovr_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "overlay-panel",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_register_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

/* Direct-preload autostart (E420Z-loader/direct LD_PRELOAD path). Opt-in via
 * ODJI_OVERLAY_AUTOSTART=1 so a plain preload stays inert; the odji loader
 * still drives init() through odji_mod_entry and the g_run guard dedupes. */
__attribute__((constructor)) static void ovr_ctor(void)
{
    const char *a = getenv("ODJI_OVERLAY_AUTOSTART");
    if (a && a[0] == '1') ovr_start();
}

/* E420Z/natartos-loader entry point (optional; the odji loader uses
 * odji_mod_entry). It ignores loader_dlsym because this mod links libc. */
ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return ovr_start();
}

#endif /* !ODJI_OVERLAY_TEST */
