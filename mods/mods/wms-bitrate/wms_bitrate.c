/*
 * mod_wms_bitrate — apply air-link port/bitrate pairs via set_sw_bitrate (MIT).
 *
 * dji_network exports set_sw_bitrate(short port, u16 bitrate); the WMS link
 * table (DAT_00175258) is the air-link port/bitrate table. This mod polls
 * /data/local/tmp/odji/wms-bitrate.conf (lines: "<port> <bitrate>", decimal or
 * 0x hex) and applies the pairs when the file changes.
 *
 * It must be loaded into the dji_network process (M1: stop the service, start
 * /system/bin/dji_network with LD_PRELOAD=this.so, then restore). The table is
 * only valid when the air link/WMS is active.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <pthread.h>

#include "../../api.h"

#define WB_CONF  "/data/local/tmp/odji/wms-bitrate.conf"
#define WB_STATE "/data/local/tmp/odji/wms-bitrate.state"
#define WB_LOG   "/data/local/tmp/odji/wms-bitrate.log"

typedef struct { unsigned short port; unsigned short rate; } wb_pair_t;
typedef int (*set_bitrate_fn)(short, unsigned short);

/* Pure parser: "<port> <bitrate>" per line, decimal or 0x hex. */
int wb_parse(const char *text, wb_pair_t *out, int max)
{
    int n = 0;
    const char *p = text;
    while (p && *p && n < max) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[128];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s && *s != '#' && *s != ';') {
            char *e1 = NULL, *e2 = NULL;
            unsigned long port = strtoul(s, &e1, 0);
            if (e1 != s) {
                unsigned long rate = strtoul(e1, &e2, 0);
                if (e2 != e1 && port <= 0xffff && rate <= 0xffff) {
                    out[n].port = (unsigned short)port;
                    out[n].rate = (unsigned short)rate;
                    n++;
                }
            }
        }
        p = nl ? nl + 1 : NULL;
    }
    return n;
}

/* Pure apply: call set() for each pair; returns the number of successes. */
int wb_apply(const wb_pair_t *pairs, int n, set_bitrate_fn set, int *failed)
{
    int ok = 0, bad = 0;
    for (int i = 0; i < n; i++) {
        if (set((short)pairs[i].port, pairs[i].rate) == 0) ok++;
        else bad++;
    }
    if (failed) *failed = bad;
    return ok;
}

#ifndef ODJI_WMS_BITRATE_TEST
static uintptr_t wb_base_from_maps(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    uintptr_t base = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strstr(line, "/system/bin/dji_network")) continue;
        unsigned long start = 0, end = 0, off = 0;
        if (sscanf(line, "%lx-%lx %*s %lx", &start, &end, &off) == 3) {
            base = (uintptr_t)(start - off);
            break;
        }
    }
    fclose(f);
    return base;
}

static void wb_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(WB_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static unsigned long wb_hash(const char *s)
{
    unsigned long h = 5381;
    while (*s) h = h * 33u + (unsigned char)*s++;
    return h;
}

static int wb_read_conf(char *buf, size_t cap)
{
    FILE *f = fopen(WB_CONF, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = '\0';
    return (int)n;
}

static void wb_write_state(int applied, int total, int failed)
{
    FILE *f = fopen(WB_STATE, "w");
    if (!f) return;
    fprintf(f, "applied=%d total=%d failed=%d\n", applied, total, failed);
    fclose(f);
}

static void *wb_worker(void *arg)
{
    (void)arg;
    sleep(3);
    uintptr_t base = wb_base_from_maps();
    /* set_sw_bitrate @ 0x18ec8 in the stripped PIE dji_network. */
    set_bitrate_fn set = base ? (set_bitrate_fn)(base + 0x18ec8) : NULL;
    if (!set) set = (set_bitrate_fn)dlsym(RTLD_DEFAULT, "set_sw_bitrate");
    wb_log("base=0x%lx set=%p", (unsigned long)base, (void *)set);
    if (!set) {
        wb_log("set_sw_bitrate not found in this process");
        return NULL;
    }
    unsigned long last = 0;
    for (;;) {
        char text[1024];
        int n = wb_read_conf(text, sizeof text);
        if (n > 0) {
            unsigned long h = wb_hash(text);
            if (h != last) {
                wb_pair_t pairs[16];
                int np = wb_parse(text, pairs, 16);
                int failed = 0;
                int ok = wb_apply(pairs, np, set, &failed);
                wb_log("applied %d/%d pair(s), failed=%d", ok, np, failed);
                wb_write_state(ok, np, failed);
                last = h;
            }
        }
        sleep(1);
    }
    return NULL;
}

static int mod_init(void)
{
    pthread_t t;
    wb_log("init");
    if (pthread_create(&t, NULL, wb_worker, NULL) != 0) {
        wb_log("pthread_create failed");
        return 1;
    }
    pthread_detach(t);
    return 0;
}

static void mod_exit(void) {}

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb; (void)ud;
    wb_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "wms-bitrate",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_register_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void) { return &MOD; }

__attribute__((constructor)) static void wb_ctor(void)
{
    const char *a = getenv("ODJI_WMS_BITRATE_AUTOSTART");
    if (a && a[0] == '1') mod_init();
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*dlsym_fn)(void *, const char *))
{
    (void)dlsym_fn;
    return mod_init();
}
#endif /* !ODJI_WMS_BITRATE_TEST */
