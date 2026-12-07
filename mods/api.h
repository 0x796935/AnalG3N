/*
 * odji-mods — tiny mod API (our own, written from scratch for OpenDJI).
 *
 * A mod is an aarch64 shared object that exports exactly one symbol:
 *
 *     const odji_mod_t *odji_mod_entry(void);
 *
 * The loader (mods/loader/loader.c, LD_PRELOADed into the goggles' main UI
 * process) dlopen()s every *.so in the mods directory, reads the descriptor
 * via odji_mod_entry(), checks api_version, and calls init().
 *
 * License: MIT (see mods/LICENSE). No DJI vendor code here.
 * Design pattern inspired by the public AGPL-3.0 natartos project
 * (https://github.com/grom-labs/natartos) — see mods/NOTICE. This header is
 * original work, not copied from natartos.
 */
#ifndef ODJI_MOD_API_H
#define ODJI_MOD_API_H

#include <stdint.h>
#include <unistd.h>
#include <dlfcn.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef ODJI_MOD_API_EXPORT
#define ODJI_MOD_API_EXPORT __attribute__((visibility("default")))
#endif

/* Bump when the struct below changes incompatibly. The loader refuses mods
 * built against a different API version. */
#define ODJI_MOD_API_VERSION 1

/* Menu callback: invoked by the host UI when the user activates the mod's
 * menu entry. PLACEHOLDER — the in-goggles menu bridge is not implemented yet;
 * mods should treat registration as best-effort and work without it. */
typedef void (*odji_menu_cb)(void *user_data);

typedef struct odji_mod {
    const char *name;        /* short id, e.g. "sdr-status" */
    const char *version;     /* semver-ish string, e.g. "0.1.0" */
    uint32_t    api_version; /* must be ODJI_MOD_API_VERSION */

    /* Called once after dlopen. Return 0 = active, nonzero = loader disables
     * this mod for the session (and logs why). Must not crash; the crash
     * guard is a safety net, not a design goal. */
    int  (*init)(void);

    /* Optional, called from the loader destructor on clean shutdown. */
    void (*exit)(void);

    /* Optional menu hook (placeholder). Return 0 if the entry was accepted.
     * The loader passes its own registration function; until the menu
     * bridge lands this may simply log and return 0. */
    int  (*register_menu)(const char *label, odji_menu_cb cb, void *user_data);
} odji_mod_t;

/* Every mod .so exports this. */
ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void);

/* --- Runtime flag-file toggle (pattern borrowed from natartos, code
 * original) ---
 *
 * A mod that has a toggleable behavior checks odji_flag_enabled() once
 * per tick/hook call, so the host (or a future menu bridge) can flip the
 * behavior by touching/removing a file — no mod reload, no UI restart.
 *
 * Path convention (see mods/README.md "Runtime vs persistent flags"):
 *   /data/local/tmp/odji/rt-<mod-id>          runtime flag — the loader may
 *                                             clear rt-* at fresh boot; use
 *                                             for state that must not survive
 *                                             a reboot (stale runtime flags
 *                                             caused an eternal cleanup→
 *                                             restart loop in natartos)
 *   /data/local/tmp/odji/<mod-id>             persistent flag — survives
 *                                             reboot; use for user intent
 *   /data/local/tmp/odji/DISABLED             the loader's own kill switch
 *                                             (persistent, checked by the
 *                                             loader, not by mods) */
static inline int odji_flag_enabled(const char *path) {
    return access(path, F_OK) == 0;
}

/* --- Render health signal (natartos lesson 2, our own code) --------------
 *
 * "Process alive" is not "UI alive": a black screen with backlight still has
 * a live pid. A mod that actually presents a frame (display-hook's push
 * interposer, the overlay repush) calls odji_health_frame() once per frame.
 * The loader exports the real implementation and writes <state>/frames, so
 * field_daemon.py can require frames before it marks a boot healthy.
 *
 * The loader may be absent (standalone preload); resolve lazily and no-op. */
typedef void (*odji_health_frame_fn)(void);
static inline void odji_health_frame(void) {
    static odji_health_frame_fn fn;
    if (!fn) *(void **)(&fn) = dlsym(RTLD_DEFAULT, "odji_health_signal");
    if (fn) fn();
}

#ifdef __cplusplus
}
#endif

#endif /* ODJI_MOD_API_H */
