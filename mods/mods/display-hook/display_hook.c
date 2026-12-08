/*
 * mod_display_hook — pass-through interposition of the N3 display push
 * (original MIT code).
 *
 * E420Z's hook_overlay.so exports duss_hal_display_push_frame and forwards to
 * the real function via dlsym(RTLD_NEXT). Their PC→goggles notes say the
 * extra_blending sink can stall in the fork child without that interposition.
 * This mod provides the same documented behaviour with our own code: it never
 * suppresses a frame, it only counts and forwards.
 *
 * Load it with LD_PRELOAD *before* pc_display.so (or via install_mods.py,
 * which preloads INTERPOSING_MODS).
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

#define DH_STATE "/data/local/tmp/odji/display-hook.state"
#define DH_LOG   "/data/local/tmp/odji/display-hook.log"

typedef int (*dh_push_fn)(void *, int, void *);

static dh_push_fn g_real;
static volatile unsigned long g_pushes;
static void (*g_pre_push)(void);
static void (*g_sdr_pre_push)(void);
static pthread_mutex_t g_push_mtx = PTHREAD_MUTEX_INITIALIZER;
static void *g_last_handle;
static int g_last_plane;
static void *g_last_buf;
static volatile int g_have_args;

/* The overlay panel registers here so it can redraw the window immediately
 * before the real push (E420Z's paint/n3menu design), which removes the
 * compositor-overwrite flicker. */
__attribute__((visibility("default")))
void odji_display_hook_set_pre_push(void (*cb)(void))
{
    g_pre_push = cb;
}

/* Dedicated pre-push slot for mod_sdr_view (live Analog video + setup/revert
 * popups) so stock dji_glasses background refreshes (~2.5 Hz) never flash over
 * active Analog video or popups, without colliding with analog-menu's slot. */
__attribute__((visibility("default")))
void odji_display_hook_set_sdr_pre_push(void (*cb)(void))
{
    g_sdr_pre_push = cb;
}

/* Pure helper for the host test: forward one call and count it. */
int dh_forward(dh_push_fn real, void *h, int plane, void *buf,
               volatile unsigned long *count)
{
    if (count) (*count)++;
    if (!real) return 0;
    return real(h, plane, buf);
}

/* Exported interposition. Default visibility is required because the build
 * uses -fvisibility=hidden. */
__attribute__((visibility("default")))
int duss_hal_display_push_frame(void *display_handle, int plane_id,
                                void *frame_buf)
{
    pthread_mutex_lock(&g_push_mtx);
    g_last_handle = display_handle;
    g_last_plane = plane_id;
    g_last_buf = frame_buf;
    g_have_args = 1;
    if (g_pre_push) g_pre_push();
    if (g_sdr_pre_push) g_sdr_pre_push();
    int rc = dh_forward(g_real, display_handle, plane_id, frame_buf, &g_pushes);
    pthread_mutex_unlock(&g_push_mtx);
    if (g_real && rc == 0) odji_health_frame();
    return rc;
}

/* Re-present the last frame after the overlay blitted into its buffer. The
 * stock UI can be static and stop pushing; this asks the display engine to
 * push the same buffer again so the window becomes visible. */
__attribute__((visibility("default")))
int odji_display_hook_repush(void)
{
    pthread_mutex_lock(&g_push_mtx);
    if (!g_have_args || !g_real) {
        pthread_mutex_unlock(&g_push_mtx);
        return -1;
    }
    int rc = g_real(g_last_handle, g_last_plane, g_last_buf);
    pthread_mutex_unlock(&g_push_mtx);
    if (rc == 0) odji_health_frame();
    return rc;
}

/* Atomically run a DMA-BUF blit callback AND push the display frame under
 * g_push_mtx so live Analog video + menu writes NEVER race against
 * dji_glasses's stock duss_hal_display_push_frame() calls. */
__attribute__((visibility("default")))
int odji_display_hook_push_sync(void (*blit_cb)(void *ctx), void *ctx)
{
    pthread_mutex_lock(&g_push_mtx);
    if (blit_cb) blit_cb(ctx);
    if (!g_have_args || !g_real) {
        pthread_mutex_unlock(&g_push_mtx);
        return -1;
    }
    int rc = g_real(g_last_handle, g_last_plane, g_last_buf);
    pthread_mutex_unlock(&g_push_mtx);
    if (rc == 0) odji_health_frame();
    return rc;
}

#ifndef ODJI_DISPLAY_HOOK_TEST
static void dh_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(DH_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int dh_is_ui(void)
{
    char comm[32] = {0};
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) return 0;
    if (!fgets(comm, sizeof comm, f)) comm[0] = '\0';
    fclose(f);
    return strstr(comm, "dji_glasses") != NULL;
}

static void dh_write_state(void)
{
    FILE *f = fopen(DH_STATE, "w");
    if (!f) return;
    fprintf(f, "pushes=%lu real=%p\n", g_pushes, (void *)g_real);
    fclose(f);
}

static volatile int g_run;
static pthread_t g_thread;

static void *dh_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 150 && g_run && !g_real; i++) {
        g_real = (dh_push_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
        if (g_real) {
            dh_log("real push_frame=%p", (void *)g_real);
            break;
        }
        usleep(200 * 1000);
    }
    if (!g_real) dh_log("real push_frame not found via RTLD_NEXT");
    while (g_run) {
        dh_write_state();
        usleep(1000 * 1000);
    }
    return NULL;
}

static int dh_start(void)
{
    if (g_run) return 0;
    g_run = 1;
    if (!g_real)
        g_real = (dh_push_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
    dh_log("init: ui=%d real=%p", dh_is_ui(), (void *)g_real);
    if (pthread_create(&g_thread, NULL, dh_worker, NULL) != 0) {
        dh_log("pthread_create failed");
        g_run = 0;
        return 1;
    }
    return 0;
}

static void dh_stop(void)
{
    if (!g_run) return;
    g_run = 0;
    pthread_join(g_thread, NULL);
}

static int mod_init(void) { return dh_start(); }
static void mod_exit(void) { dh_stop(); }

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb;
    (void)ud;
    dh_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "display-hook",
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

__attribute__((constructor)) static void dh_ctor(void)
{
    /* Resolve early; the worker retries if libdisp_eng.so is not mapped yet. */
    g_real = (dh_push_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
    if (dh_is_ui()) dh_log("loaded: real=%p", (void *)g_real);
    const char *a = getenv("ODJI_DISPLAY_AUTOSTART");
    if (a && a[0] == '1') dh_start();
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return dh_start();
}

#endif /* !ODJI_DISPLAY_HOOK_TEST */
