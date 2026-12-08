/*
 * mod_capture — dump the live 1920x1080 ARGB dmabuf surface to a raw file.
 *
 * Original MIT code. The technique (a dmabuf read in the UI process, never
 * suppressing a display frame) is documented by E420Z's capture mod; no AGPL
 * code is copied. The raw file is converted to PNG on the host by
 * mods/host/capture_pack.py.
 *
 * Runtime: create /data/local/tmp/odji/capture-on; the worker finds the
 * 1920*1080*4 "dmabuf" mappings in /proc/self/maps, writes capture-N.argb
 * (+ capture.meta) and removes the flag. It is a pure read of our own
 * process' surface, no display hook and no frame suppression.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>

#include "../../api.h"

#define CAP_DIR   "/data/local/tmp/odji"
#define CAP_FLAG  CAP_DIR "/capture-on"
#define CAP_META  CAP_DIR "/capture.meta"
#define CAP_STATE CAP_DIR "/capture.state"
#define CAP_LOG   CAP_DIR "/capture.log"
#define CAP_W 1920
#define CAP_H 1080
#define CAP_BPP 4
#define CAP_BYTES (CAP_W * CAP_H * CAP_BPP)
#define CAP_MAX 4

static int cap_hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Pure parser (host-tested): return the start addresses of mappings whose
 * size is exactly CAP_BYTES and whose line contains "dmabuf". */
int cap_maps_find(const char *text, unsigned long *out, int max)
{
    int count = 0;
    const char *p = text;
    while (*p && count < max) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        size_t i = 0;
        unsigned long start = 0;
        while (i < len && cap_hexval(p[i]) >= 0) {
            start = (start << 4) | (unsigned long)cap_hexval(p[i]);
            i++;
        }
        if (i > 0 && i < len && p[i] == '-') {
            size_t j = ++i;
            unsigned long end = 0;
            while (j < len && cap_hexval(p[j]) >= 0) {
                end = (end << 4) | (unsigned long)cap_hexval(p[j]);
                j++;
            }
            if (j > i && end > start && (end - start) == CAP_BYTES) {
                int has = 0;
                for (size_t k = 0; k + 6 <= len; k++)
                    if (!memcmp(p + k, "dmabuf", 6)) { has = 1; break; }
                if (has) out[count++] = start;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return count;
}

/* Pure helper (host-tested): 8 MB ARGB/BGRA -> file. */
int cap_write_file(const char *path, const void *src, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    const unsigned char *p = src;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w <= 0) { close(fd); return -1; }
        off += (size_t)w;
    }
    fsync(fd);
    close(fd);
    return 0;
}

#ifndef ODJI_CAPTURE_TEST
static volatile int g_run;
static pthread_t g_thread;
static volatile unsigned long g_captures;

static void cap_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(CAP_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static char *cap_read_maps(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return NULL;
    size_t cap = 1 << 20, n = 0;
    char *buf = malloc(cap);
    if (!buf) { fclose(f); return NULL; }
    for (;;) {
        if (n + 4096 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); fclose(f); return NULL; }
            buf = nb;
        }
        size_t r = fread(buf + n, 1, cap - n - 1, f);
        n += r;
        if (r == 0) break;
    }
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static void cap_write_meta(int ns, unsigned long frames)
{
    FILE *f = fopen(CAP_META, "w");
    if (!f) return;
    fprintf(f, "width=%d\nheight=%d\nstride=%d\nbpp=%d\nformat=argb\n"
               "surfaces=%d\nframe=%lu\n",
            CAP_W, CAP_H, CAP_W, CAP_BPP, ns, frames);
    fclose(f);
}

static void cap_write_state(int ns)
{
    FILE *f = fopen(CAP_STATE, "w");
    if (!f) return;
    fprintf(f, "surfaces=%d captures=%lu\n", ns, g_captures);
    fclose(f);
}

static void *cap_worker(void *arg)
{
    (void)arg;
    for (;;) {
        if (access(CAP_FLAG, F_OK) == 0) {
            char *maps = cap_read_maps();
            unsigned long surf[CAP_MAX];
            int ns = maps ? cap_maps_find(maps, surf, CAP_MAX) : 0;
            free(maps);
            int ok = 0;
            for (int i = 0; i < ns; i++) {
                char tmp[128], dst[128];
                snprintf(tmp, sizeof tmp, CAP_DIR "/capture-%d.tmp", i);
                snprintf(dst, sizeof dst, CAP_DIR "/capture-%d.argb", i);
                if (cap_write_file(tmp, (const void *)surf[i], CAP_BYTES) == 0) {
                    rename(tmp, dst);
                    ok++;
                } else {
                    unlink(tmp);
                }
            }
            if (ok) {
                g_captures++;
                cap_write_meta(ns, g_captures);
                cap_log("capture: %d/%d surfaces, frame=%lu", ok, ns,
                        g_captures);
            } else {
                cap_log("capture: no dmabuf surface (%d found)", ns);
            }
            cap_write_state(ns);
            unlink(CAP_FLAG);   /* one capture per flag touch */
        }
        sleep(1);
    }
    return NULL;
}

static int cap_start(void)
{
    if (g_run) return 0;
    g_run = 1;
    if (pthread_create(&g_thread, NULL, cap_worker, NULL) != 0) {
        g_run = 0;
        cap_log("pthread_create failed");
        return 1;
    }
    cap_log("init");
    return 0;
}

static int mod_init(void) { return cap_start(); }
static void mod_exit(void) { g_run = 0; }

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb; (void)ud;
    cap_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "capture",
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

__attribute__((constructor)) static void cap_ctor(void)
{
    const char *a = getenv("ODJI_CAPTURE_AUTOSTART");
    if (a && a[0] == '1') cap_start();
}
#endif /* !ODJI_CAPTURE_TEST */
