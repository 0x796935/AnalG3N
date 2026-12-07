/* Host test for the api.h helpers: odji_health_frame() must resolve the
 * loader's exported odji_health_signal(), and odji_flag_enabled() must follow
 * the file convention. Built with -rdynamic so dlsym(RTLD_DEFAULT) sees the
 * executable's own symbols (the loader is LD_PRELOADed in the real UI). */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../api.h"
#include "marker.h"

/* Stand-in for the loader's exported symbols. */
volatile unsigned long odji_frames_flowed;
volatile int odji_health_active;

void odji_health_signal(void)
{
    odji_health_active = 1;
    __atomic_add_fetch(&odji_frames_flowed, 1, __ATOMIC_RELAXED);
}

int main(void)
{
    int fail = 0;

    odji_health_frame();
    odji_health_frame();
    if (odji_frames_flowed != 2 || !odji_health_active) {
        printf("test_health: FAIL signal frames=%lu active=%d\n",
               odji_frames_flowed, odji_health_active);
        fail = 1;
    }

    char path[] = "/tmp/odji_flag_test_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 1; }
    close(fd);
    if (!odji_flag_enabled(path)) {
        printf("test_health: FAIL flag present not seen\n");
        fail = 1;
    }
    unlink(path);
    if (odji_flag_enabled(path)) {
        printf("test_health: FAIL flag removed still seen\n");
        fail = 1;
    }

    /* enabled/ marker filter: no dir -> all; dir -> marker only */
    char d[] = "/tmp/odji_marker_XXXXXX";
    if (!mkdtemp(d)) { perror("mkdtemp"); return 1; }
    if (!odji_marker_enabled(d, "x.so")) {
        printf("test_health: FAIL missing enabled dir must allow all\n");
        fail = 1;
    }
    char ed[512];
    snprintf(ed, sizeof ed, "%s/enabled", d);
    if (mkdir(ed, 0755) != 0) { perror("mkdir"); return 1; }
    if (odji_marker_enabled(d, "x.so")) {
        printf("test_health: FAIL empty enabled dir must skip\n");
        fail = 1;
    }
    char mk[1024];
    snprintf(mk, sizeof mk, "%s/x.so", ed);
    FILE *mf = fopen(mk, "w");
    if (!mf) { perror("fopen marker"); return 1; }
    fclose(mf);
    if (!odji_marker_enabled(d, "x.so")) {
        printf("test_health: FAIL marker must enable\n");
        fail = 1;
    }

    if (!fail)
        printf("test_health: OK (frames=%lu active=%d, flags + markers ok)\n",
               odji_frames_flowed, odji_health_active);
    return fail;
}
