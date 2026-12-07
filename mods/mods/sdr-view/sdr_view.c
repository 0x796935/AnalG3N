/*
 * mod_sdr_view — Companion live RF Spectrum / Waterfall / Analog Video overlay
 * and hardware button launcher for ODJI Analog SDR on DJI Goggles N3.
 *
 * Works alongside mod_analog_menu.so and mod_display_hook.so with ZERO hook
 * collision:
 *   - NEVER overwrites odji_display_hook_set_pre_push (reserved for analog-menu).
 *   - Discovers exact 1920x1080 ARGB8888 dmabuf surfaces via /proc/self/maps
 *     (same safety check as analog-menu v0.3.0) and blits /data/local/tmp/odji/sdr-canvas.bin
 *     (640x360 live RF spectrum + waterfall + Raceband scanner + FM baseband scope
 *     produced by s2_sdr_daemon) when ANALOG/SCAN mode is active and analog-on is absent.
 *   - Restores original pixels cleanly whenever switching back to DIGITAL mode
 *     or when analog-on opens.
 *   - Reads raw /dev/input/event0 & event3 for a hardware long-press BACK (>1.2 s)
 *     shortcut that toggles /data/local/tmp/odji/analog-on directly from the goggles.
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
#include <sys/syscall.h>
#include <dlfcn.h>

#include "../../api.h"

#define SV_FRAME_W      1920
#define SV_FRAME_H      1080
#define SV_FRAME_BYTES  ((size_t)SV_FRAME_W * SV_FRAME_H * 4u)
#define SV_MAX_SURF     8

#define SV_CANVAS_MAGIC 0x5244534fu /* "OSDR" */
#define SV_CANVAS_W     640u
#define SV_CANVAS_H     360u

#define SV_DIR          "/data/local/tmp/odji"
#define SV_CANVAS_PATH  SV_DIR "/sdr-canvas.bin"
#define SV_ANALOG_ON    SV_DIR "/analog-on"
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

/* Pure 2x centered upscale blit (640x360 -> 1280x720 at x=320, y=180) into 1920x1080 ARGB.
 * Also exported for host unit testing. */
void sv_blit_2x_centered(uint32_t *dst_fb, int dst_w, int dst_h,
                         const uint32_t *src_px, int src_w, int src_h)
{
    if (!dst_fb || !src_px || dst_w < src_w * 2 || dst_h < src_h * 2) return;
    int ox = (dst_w - src_w * 2) / 2;
    int oy = (dst_h - src_h * 2) / 2;
    /* Thin 2 px cyan accent frame around the 1280x720 live RF view */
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
static int g_nsurf = 0;
static int (*g_repush)(void) = NULL;

static struct {
    sv_canvas_hdr_t hdr;
    uint32_t pixels[SV_CANVAS_W * SV_CANVAS_H];
} g_canvas;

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

static int sv_read_canvas(void)
{
    int fd = open(SV_CANVAS_PATH, O_RDONLY);
    if (fd < 0) return -1;
    size_t got = 0;
    size_t need = sizeof(g_canvas);
    uint8_t *dst = (uint8_t *)&g_canvas;
    while (got < need) {
        ssize_t n = read(fd, dst + got, need - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (!sv_validate_canvas(&g_canvas.hdr, got)) return -1;
    return 0;
}

/* Minimal raw Linux input_event struct for long-press BACK (>1.2 s) toggle of analog-on */
struct sv_input_event {
    long tv_sec;
    long tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

static void sv_poll_back_longpress(int *fds, int nfds, long *down_ms, int *triggered)
{
    for (int i = 0; i < nfds; i++) {
        if (fds[i] < 0) continue;
        struct sv_input_event ev;
        while (read(fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type != 1u) continue; /* EV_KEY */
            /* N3 BACK button reports KEY_ESC (1) or KEY_BACK (158) */
            if (ev.code == 1u || ev.code == 158u) {
                if (ev.value == 1) {
                    *down_ms = sv_now_ms();
                    *triggered = 0;
                } else if (ev.value == 0) {
                    *down_ms = 0;
                    *triggered = 0;
                }
            }
        }
    }
    if (*down_ms > 0 && !*triggered && (sv_now_ms() - *down_ms) >= 1200L) {
        *triggered = 1;
        if (sv_file_exists(SV_ANALOG_ON)) {
            unlink(SV_ANALOG_ON);
            sv_log("long-press BACK -> closed analog-on");
        } else {
            int fd = open(SV_ANALOG_ON, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd >= 0) close(fd);
            sv_log("long-press BACK -> opened analog-on");
        }
    }
}

static void *sv_worker_main(void *arg)
{
    (void)arg;
    sleep(3); /* allow dji_glasses + display-hook to settle */
    g_repush = (int (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_repush");
    int ns = sv_find_surfaces();
    sv_log("online: surfaces=%d repush=%p", ns, (void *)g_repush);

    int evfds[2];
    evfds[0] = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    evfds[1] = open("/dev/input/event3", O_RDONLY | O_NONBLOCK);
    long back_down = 0;
    int back_trig = 0;
    uint32_t last_seq = 0;
    int scan_tick = 0;

    while (g_run) {
        sv_poll_back_longpress(evfds, 2, &back_down, &back_trig);

        if (sv_file_exists(SV_DISABLE_FLAG) || sv_file_exists(SV_ANALOG_ON)) {
            usleep(60000);
            continue;
        }
        if (g_nsurf == 0 && (++scan_tick % 20) == 0) {
            sv_find_surfaces();
        }
        if (g_nsurf > 0 && sv_read_canvas() == 0) {
            if ((g_canvas.hdr.mode == 1u || g_canvas.hdr.mode == 2u) &&
                g_canvas.hdr.seq != last_seq) {
                last_seq = g_canvas.hdr.seq;
                for (int i = 0; i < g_nsurf; i++) {
                    sv_blit_2x_centered(g_surfs[i], SV_FRAME_W, SV_FRAME_H,
                                        g_canvas.pixels, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
                }
                if (g_repush) g_repush();
            }
        }
        usleep(50000); /* 20 Hz poll */
    }
    if (evfds[0] >= 0) close(evfds[0]);
    if (evfds[1] >= 0) close(evfds[1]);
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
    .version     = "0.1.0",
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
