/*
 * mod_compositor_hook — register the overlay panel in the DJI compositor's
 * per-frame postprocess callback (original MIT code).
 *
 * liblw_compositor_wrapper.so exposes a C API:
 *   void compositor_register_postprocess_callback(void (*cb)(void*, duss_frame_buffer*), void *ctx);
 *   int  compositor_resume(void);
 * The wrapper holds the global Compositor instance; the callback runs after
 * composition, before the frame is pushed. This is the per-frame path the
 * overlay panel needs (the push detour is called only ~5 times/14 s).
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

#define CH_STATE "/data/local/tmp/odji/compositor-hook.state"
#define CH_LOG   "/data/local/tmp/odji/compositor-hook.log"

typedef void (*ch_cb_t)(void *, void *);
typedef void (*ch_reg_t)(ch_cb_t, void *);
typedef int (*ch_resume_t)(void);
typedef void (*ch_blit_t)(void *);

/* Pure dispatch used by the host test and the real callback. */
void ch_dispatch(ch_blit_t blit, void *fb, volatile unsigned long *calls)
{
    __atomic_add_fetch(calls, 1, __ATOMIC_RELAXED);
    if (blit) blit(fb);
}

#ifndef ODJI_COMPOSITOR_TEST
static volatile int g_run;
static pthread_t g_thread;
static volatile int g_registered;
static volatile int g_resumed;
static volatile unsigned long g_calls;
static ch_blit_t g_blit;
static volatile int g_last_resume = -99;
static volatile int g_init_seen;

static void ch_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(CH_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static ch_blit_t ch_resolve_blit(void)
{
    ch_blit_t b = (ch_blit_t)dlsym(RTLD_DEFAULT, "odji_overlay_blit_frame");
    if (!b) {
        /* The loader dlopen()s mods with RTLD_LOCAL, so the panel symbol is
         * not in the global scope. RTLD_NOLOAD returns the existing handle. */
        void *h = dlopen("/vendor/overlay_panel.so", RTLD_NOW | RTLD_NOLOAD);
        if (!h) h = dlopen("mod_overlay_panel.so", RTLD_NOW | RTLD_NOLOAD);
        if (h) b = (ch_blit_t)dlsym(h, "odji_overlay_blit_frame");
    }
    return b;
}

static void ch_cb(void *ctx, void *fb)
{
    (void)ctx;
    if (!g_blit) g_blit = ch_resolve_blit();
    ch_dispatch(g_blit, fb, &g_calls);
}

static void ch_write_state(void)
{
    FILE *f = fopen(CH_STATE, "w");
    if (!f) return;
    fprintf(f, "registered=%d resumed=%d calls=%lu init_seen=%d\n",
            g_registered, g_resumed, g_calls, g_init_seen);
    fclose(f);
}

/* Interpose the wrapper's compositor_init: the wrapper's Compositor global is
 * only created here, which is why calling compositor_resume() from a mod that
 * merely dlopen()s the wrapper returns -1. Register the postprocess callback
 * immediately after the real init, while the global is valid. */
typedef void (*ch_init_t)(void *);
static ch_init_t g_real_init;

__attribute__((visibility("default")))
void compositor_init(void *cfg)
{
    if (!g_real_init)
        *(void **)(&g_real_init) = dlsym(RTLD_NEXT, "compositor_init");
    g_init_seen = 1;
    ch_log("compositor_init cfg=%p real=%p", cfg, (void *)g_real_init);
    if (g_real_init) g_real_init(cfg);

    ch_reg_t reg = (ch_reg_t)dlsym(RTLD_NEXT,
                                   "compositor_register_postprocess_callback");
    if (reg && !g_registered) {
        reg(ch_cb, NULL);
        g_registered = 1;
        ch_log("postprocess callback registered at compositor_init");
    }
    ch_write_state();
}

static void *ch_worker(void *arg)
{
    (void)arg;
    ch_reg_t reg = NULL;
    ch_resume_t resume = NULL;
    void *h = NULL;
    for (int i = 0; i < 300 && g_run && !g_registered; i++) {
        if (!h) {
            h = dlopen("liblw_compositor_wrapper.so", RTLD_NOW | RTLD_GLOBAL);
            if (!h) h = dlopen("/system/lib64/liblw_compositor_wrapper.so",
                               RTLD_NOW | RTLD_GLOBAL);
            if (h) {
                *(void **)(&reg) = dlsym(h,
                    "compositor_register_postprocess_callback");
                *(void **)(&resume) = dlsym(h, "compositor_resume");
                ch_log("wrapper=%p reg=%p resume=%p", h, (void *)reg,
                       (void *)resume);
            }
        }
        if (resume) {
            int r = resume();
            if (r != g_last_resume) {
                ch_log("resume=%d", r);
                g_last_resume = r;
            }
            if (r == 0) g_resumed = 1;
            if (r == 0 && reg && !g_registered) {
                reg(ch_cb, NULL);
                g_registered = 1;
                ch_log("postprocess callback registered (resume=0)");
            }
        }
        ch_write_state();
        if (!g_blit) g_blit = ch_resolve_blit();
        if (g_registered) break;
        usleep(200 * 1000);
    }
    if (!g_registered) ch_log("registration failed (wrapper/resume)");
    while (g_run) {
        ch_write_state();
        usleep(1000 * 1000);
    }
    return NULL;
}

static int ch_start(void)
{
    if (g_run) return 0;
    g_run = 1;
    ch_log("init");
    if (pthread_create(&g_thread, NULL, ch_worker, NULL) != 0) {
        ch_log("pthread_create failed");
        g_run = 0;
        return 1;
    }
    return 0;
}

static void ch_stop(void)
{
    if (!g_run) return;
    g_run = 0;
    pthread_join(g_thread, NULL);
    ch_log("exit");
}

static int mod_init(void) { return ch_start(); }
static void mod_exit(void) { ch_stop(); }

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb;
    (void)ud;
    ch_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "compositor-hook",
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

__attribute__((constructor)) static void ch_ctor(void)
{
    const char *a = getenv("ODJI_COMPOSITOR_AUTOSTART");
    if (a && a[0] == '1') ch_start();
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return ch_start();
}

#endif /* !ODJI_COMPOSITOR_TEST */
