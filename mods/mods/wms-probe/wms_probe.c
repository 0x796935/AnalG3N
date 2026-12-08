/*
 * mod_wms_probe — read-only dump of the WMS software link table (MIT).
 *
 * dji_network exports get_sw_link_table(void *out), which memcpy's 0x148
 * bytes of DAT_00175258. Layout (from set_sw_bitrate):
 *   byte 1       = slot count
 *   slot i at i*0x28: port (u16) at +8, bitrate (u16) at +0x20
 * The probe is read-only: it calls get_sw_link_table and writes a text dump.
 *
 * Load it into the dji_network process (M1: stop the service, start
 * /system/bin/dji_network with LD_PRELOAD=this.so, then restore the service).
 * The table is only populated when the air link/WMS is active.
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

#define WP_OUT "/data/local/tmp/odji/wms-link-table.txt"
#define WP_LOG "/data/local/tmp/odji/wms-probe.log"

/* Pure parser for the host test. Returns the number of slots written. */
int wp_parse(const uint8_t *buf, size_t len, char *out, size_t cap)
{
    if (!buf || len < 0x28) return -1;
    int count = buf[1];
    if (count < 0 || count > 8) count = 8;
    size_t off = 0;
    int n = 0;
    for (int i = 0; i < count; i++) {
        size_t base = (size_t)i * 0x28;
        if (base + 0x22 > len) break;
        uint16_t port, rate;
        memcpy(&port, buf + base + 8, 2);
        memcpy(&rate, buf + base + 0x20, 2);
        int w = snprintf(out + off, cap > off ? cap - off : 0,
                         "slot %d: port=0x%04x bitrate=0x%04x (%u)\n",
                         i, port, rate, rate);
        if (w < 0) break;
        off += (size_t)w;
        if (off >= cap) break;
        n++;
    }
    return n;
}

#ifndef ODJI_WMS_TEST
static void wp_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(WP_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

typedef int (*get_table_fn)(void *);

static uintptr_t wp_base_from_maps(void)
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

static void *wp_worker(void *arg)
{
    (void)arg;
    /* Give dji_network time to initialise the table. */
    sleep(3);
    uintptr_t base = wp_base_from_maps();
    /* get_sw_link_table @ 0x18fa0 in the stripped PIE dji_network. */
    get_table_fn get = base ? (get_table_fn)(base + 0x18fa0) : NULL;
    if (!get) get = (get_table_fn)dlsym(RTLD_DEFAULT, "get_sw_link_table");
    wp_log("base=0x%lx get=%p", (unsigned long)base, (void *)get);
    if (!get) {
        wp_log("get_sw_link_table not found in this process");
        return NULL;
    }
    uint8_t buf[0x148];
    memset(buf, 0, sizeof buf);
    int r = get(buf);
    if (r != 0) {
        wp_log("get_sw_link_table failed (%d); WMS/link not active?", r);
        return NULL;
    }
    char out[1024];
    int n = wp_parse(buf, sizeof buf, out, sizeof out);
    FILE *f = fopen(WP_OUT, "w");
    if (f) {
        fprintf(f, "slots=%d\n%s", n, out);
        fclose(f);
    }
    wp_log("dumped %d slot(s)", n);
    return NULL;
}

static int mod_init(void)
{
    pthread_t t;
    wp_log("init");
    if (pthread_create(&t, NULL, wp_worker, NULL) != 0) {
        wp_log("pthread_create failed");
        return 1;
    }
    pthread_detach(t);
    return 0;
}

static void mod_exit(void) {}

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb; (void)ud;
    wp_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "wms-probe",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_register_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void) { return &MOD; }

__attribute__((constructor)) static void wp_ctor(void)
{
    const char *a = getenv("ODJI_WMS_AUTOSTART");
    if (a && a[0] == '1') mod_init();
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*dlsym_fn)(void *, const char *))
{
    (void)dlsym_fn;
    return mod_init();
}
#endif /* !ODJI_WMS_TEST */
