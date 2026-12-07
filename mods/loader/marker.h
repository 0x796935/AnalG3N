/* Optional device-side per-mod enable markers: <state>/enabled/<so>.
 * If the enabled/ dir is absent, every mod is enabled (backward compatible);
 * if it exists, only mods with a marker load. Header-only so the host test
 * can exercise the same logic as the loader. MIT, original code. */
#ifndef ODJI_LOADER_MARKER_H
#define ODJI_LOADER_MARKER_H

#include <dirent.h>
#include <stdio.h>
#include <unistd.h>

static inline int odji_marker_enabled(const char *state_dir, const char *name)
{
    char dir[512], p[1024];
    snprintf(dir, sizeof dir, "%s/enabled", state_dir);
    DIR *d = opendir(dir);
    if (!d) return 1;
    closedir(d);
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return access(p, F_OK) == 0;
}

#endif /* ODJI_LOADER_MARKER_H */
