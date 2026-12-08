/* mod_mount_test — bind-mount the silent buzzer.json over the stock one.
 * Diagnostic for the persistent stock-UI mute: run in the dji_sys domain
 * (manual start with the loader) and log whether mounton(system_file) is
 * allowed. MIT, original code. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mount.h>
#include "../../api.h"

#define MT_LOG "/data/local/tmp/odji/mount-test.log"

static volatile int g_started;

static void mt_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(MT_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int mt_mount(void)
{
    if (g_started) return 0;
    g_started = 1;
    mt_log("init");
    int rc = mount("/vendor/buzzer-silent.json",
                   "/system/etc/audio/buzzer.json", NULL, MS_BIND, NULL);
    mt_log("mount rc=%d errno=%d (%s)", rc, errno, strerror(errno));
    if (rc == 0) {
        FILE *f = fopen("/system/etc/audio/buzzer.json", "r");
        char buf[96] = {0};
        if (f) { fread(buf, 1, sizeof buf - 1, f); fclose(f); }
        mt_log("head: %s", buf);
    }
    return 0;
}

static const odji_mod_t MOD = {
    .name = "mount-test",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mt_mount,
    .exit = NULL,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

__attribute__((constructor)) static void mt_ctor(void)
{
    const char *a = getenv("ODJI_MOUNT_AUTOSTART");
    if (a && a[0] == '1') mt_mount();
}
