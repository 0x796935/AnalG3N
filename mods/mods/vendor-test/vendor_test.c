/* mod_vendor_test — can the dji_sys domain create /vendor/odji/ (the
 * AGENTS.md §1.1 module surface)? Logs mkdir/open/errno. MIT. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "../../api.h"

#define VT_LOG "/data/local/tmp/odji/vendor-test.log"
static volatile int g_started;

static void vt_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(VT_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int vt_init(void)
{
    if (g_started) return 0;
    g_started = 1;
    vt_log("init");
    int rc = mkdir("/vendor/odji", 0755);
    vt_log("mkdir /vendor/odji rc=%d errno=%d (%s)", rc, errno,
           strerror(errno));
    int fd = open("/vendor/odji/test", O_CREAT | O_WRONLY, 0644);
    vt_log("open /vendor/odji/test rc=%d errno=%d (%s)", fd, errno,
           strerror(errno));
    if (fd >= 0) { close(fd); unlink("/vendor/odji/test"); }
    fd = open("/vendor/odji-test", O_CREAT | O_WRONLY, 0644);
    vt_log("open /vendor/odji-test rc=%d errno=%d (%s)", fd, errno,
           strerror(errno));
    if (fd >= 0) { close(fd); unlink("/vendor/odji-test"); }
    return 0;
}

static const odji_mod_t MOD = {
    .name = "vendor-test",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = vt_init,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void) { return &MOD; }
__attribute__((constructor)) static void vt_ctor(void)
{
    const char *a = getenv("ODJI_VENDOR_AUTOSTART");
    if (a && a[0] == '1') vt_init();
}
