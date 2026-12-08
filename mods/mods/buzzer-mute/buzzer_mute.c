/*
 * mod_buzzer_mute — silence the goggles' PWM buzzer (original MIT code).
 *
 * dji_glasses imports buzzer_play(uint type, char *name, bool loop, uint vol)
 * and buzzer_stop() from libapp_util.so. Interposing them in LD_PRELOAD mutes
 * the button beeps without touching /system. The first calls are logged so the
 * type/name can be used to keep safety warnings audible later.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../api.h"
#include "../../hookkit.h"

#define BM_LOG   "/data/local/tmp/odji/buzzer-mute.log"
#define BM_STATE "/data/local/tmp/odji/buzzer-mute.state"

static volatile unsigned long g_blocked;
static volatile unsigned long g_notes;
static volatile unsigned long g_beeper;
static volatile int g_hooked;

/* Hook-set selector: "gs"/"minimal" = only the real gs_buzzer_play_note and
 * gs_buzzer_playback sinks (the PWM path); anything else = the full set. */
int bm_mode_from_env(const char *v)
{
    if (!v || !*v) return 1;
    if (!strcmp(v, "gs") || !strcmp(v, "minimal")) return 0;
    return 1;
}

/* Pure helper for the host test. */
int bm_block(unsigned long *count)
{
    __atomic_add_fetch(count, 1, __ATOMIC_RELAXED);
    return 1;
}

#ifndef ODJI_BUZZER_TEST
static void bm_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(BM_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

__attribute__((visibility("default")))
int buzzer_play(unsigned type, const char *name, int loop, unsigned vol)
{
    unsigned long n = __atomic_add_fetch(&g_blocked, 1, __ATOMIC_RELAXED);
    if (n <= 20)
        bm_log("buzzer_play type=%u name=%s loop=%d vol=%u -> muted",
               type, name ? name : "(null)", loop, vol);
    return 1;
}

__attribute__((visibility("default")))
int buzzer_stop(void)
{
    return 0;
}

/* Menu/theme UI path: SoundWithBuzzerPolicy / BuzzerManager use these
 * buzzer-specific entry points instead of buzzer_play. */
__attribute__((visibility("default")))
long gs_buzzer_play_note(void *ctx, unsigned note, unsigned extra)
{
    (void)ctx; (void)extra;
    unsigned long n = __atomic_add_fetch(&g_notes, 1, __ATOMIC_RELAXED);
    if (n <= 20) bm_log("gs_buzzer_play_note note=%u -> muted", note);
    return 0;
}

__attribute__((visibility("default")))
long gs_buzzer_playback(void *ctx, unsigned freq, void *p, unsigned long extra)
{
    (void)ctx; (void)p; (void)extra;
    unsigned long n = __atomic_add_fetch(&g_notes, 1, __ATOMIC_RELAXED);
    if (n <= 20) bm_log("gs_buzzer_playback freq=%u -> muted", freq);
    return 0;
}

__attribute__((visibility("default")))
int duss_hal_beeper_set_frequency(long handle, unsigned freq)
{
    (void)handle;
    unsigned long n = __atomic_add_fetch(&g_beeper, 1, __ATOMIC_RELAXED);
    if (n <= 20) bm_log("duss_hal_beeper_set_frequency freq=%u -> muted", freq);
    return 0;
}

#if defined(__aarch64__)
#include <pthread.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <errno.h>

/* The stock UI's key sounds do not all go through the exported buzzer_play:
 * libapp_util's own BuzzerManager path calls playEffect/playNote directly, so
 * the LD_PRELOAD interposer logs the PLT calls but the internal path still
 * drives the PWM. Patch the BuzzerManager entry points at their first
 * instruction (a 16-byte absolute jump to a no-op) to mute every path. This
 * is the same save/absolute-jump technique as input-guard, our own MIT code. */
static volatile int g_started;
static pthread_t g_hook_thread;

__attribute__((noinline, used)) static void bm_noop_void(void) { }
__attribute__((noinline, used)) static int bm_noop_zero(void) { return 0; }

typedef struct { const char *sym; void *hook; int minimal; } bm_hook_t;

static void *bm_hook_worker(void *arg)
{
    (void)arg;
    static const bm_hook_t hooks[] = {
        {"_ZN13BuzzerManager10playEffectEPKc", (void *)bm_noop_void, 0},
        {"_ZN13BuzzerManager8playNoteE16buzzer_note_typei", (void *)bm_noop_void, 0},
        {"_ZN13BuzzerManager8playBackEiii", (void *)bm_noop_void, 0},
        {"_ZN13BuzzerManager4playEjPKcbj", (void *)bm_noop_zero, 0},
        {"_ZN13BuzzerManager4playEjNS_6EffectEbj", (void *)bm_noop_zero, 0},
        {"_ZN13BuzzerManager4playENS_6EffectE", (void *)bm_noop_zero, 0},
        /* The C sinks used by SoundWithBuzzerPolicy. They are called with a
         * direct branch inside libapp_util, so the LD_PRELOAD interposers do
         * not see them; patch the real library's entry points instead. */
        {"gs_buzzer_play_note", (void *)bm_noop_zero, 1},
        {"gs_buzzer_playback", (void *)bm_noop_void, 1},
        {"gs_buzzer_warning", (void *)bm_noop_void, 0},
        {"gs_buzzer_pairing", (void *)bm_noop_void, 0},
        {"gs_buzzer_pairing_done", (void *)bm_noop_void, 0},
        {"gs_buzzer_BatWarning", (void *)bm_noop_void, 0},
        {"gs_buzzer_enable_bat", (void *)bm_noop_void, 0},
        {"_ZN21SoundWithBuzzerPolicy8playBackEiii", (void *)bm_noop_void, 0},
        {"_ZN21SoundWithBuzzerPolicy8playNoteE16buzzer_note_typei", (void *)bm_noop_void, 0},
        {"_ZN21SoundWithBuzzerPolicy7warningEh", (void *)bm_noop_void, 0},
        {"_ZN21SoundWithBuzzerPolicy7pairingEv", (void *)bm_noop_void, 0},
        {"_ZN21SoundWithBuzzerPolicy11pairingDoneEv", (void *)bm_noop_void, 0},
        {"_ZN21SoundWithBuzzerPolicy10batWarningEv", (void *)bm_noop_void, 0},
        {"_ZN21SoundWithBuzzerPolicy9enableBatEb", (void *)bm_noop_void, 0},
        {NULL, NULL, 0}
    };
    int done[32] = {0};
    int minimal = (bm_mode_from_env(getenv("ODJI_BUZZER_HOOKS")) == 0);
    bm_log("hook mode: %s", minimal ?
           "minimal (gs_buzzer_play_note/playback)" : "all");
    /* RTLD_NOLOAD returns NULL on this linker even when the library is
     * loaded, and dlsym(RTLD_DEFAULT, "gs_buzzer_*") then resolves to our
     * own LD_PRELOAD interposer. hookkit's resolve uses dlopen without
     * NOLOAD (same soname -> existing handle), and dlsym(handle, ...) gives
     * the library's own symbol, which is the direct-branch target. */
    void *lib = odji_hk_resolve_lib("libapp_util.so",
                                    "/system/lib64/libapp_util.so");
    if (!lib) lib = odji_hk_resolve_lib("/vendor/lib64/libapp_util.so", NULL);
    bm_log("libapp_util handle=%p", lib);
    for (int i = 0; i < 150; i++) {
        int all = 1;
        for (int j = 0; hooks[j].sym; j++) {
            if (done[j]) continue;
            if (minimal && !hooks[j].minimal) { done[j] = 1; continue; }
            void *t = odji_hk_resolve(lib, hooks[j].sym);
            if (!t) { all = 0; continue; }
            if (t == (void *)gs_buzzer_play_note ||
                t == (void *)gs_buzzer_playback) {
                bm_log("skip own interposer %s @ %p", hooks[j].sym, t);
                done[j] = 1;
                continue;
            }
            if (odji_hk_patch_entry(t, hooks[j].hook) == 0) {
                __atomic_add_fetch(&g_hooked, 1, __ATOMIC_RELAXED);
                bm_log("inline hook %s @ %p", hooks[j].sym, t);
            } else {
                bm_log("inline hook FAILED %s @ %p", hooks[j].sym, t);
            }
            done[j] = 1;
        }
        if (all) break;
        usleep(200 * 1000);
    }
    bm_log("inline hooks installed: %d", g_hooked);
    return NULL;
}
#endif

static void bm_write_state(void)
{
    FILE *f = fopen(BM_STATE, "w");
    if (!f) return;
    fprintf(f, "blocked=%lu notes=%lu beeper=%lu hooked=%d\n", g_blocked,
            g_notes, g_beeper, g_hooked);
    fclose(f);
}

static int mod_init(void)
{
    if (g_started) return 0;
    g_started = 1;
    bm_log("init");
#if defined(__aarch64__)
    if (pthread_create(&g_hook_thread, NULL, bm_hook_worker, NULL) == 0)
        pthread_detach(g_hook_thread);
#endif
    bm_write_state();
    return 0;
}

static void mod_exit(void)
{
    bm_write_state();
}

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb;
    (void)ud;
    bm_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "buzzer-mute",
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

__attribute__((constructor)) static void bm_ctor(void)
{
    const char *a = getenv("ODJI_BUZZER_AUTOSTART");
    if (a && a[0] == '1') mod_init();
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return mod_init();
}
#endif /* !ODJI_BUZZER_TEST */
