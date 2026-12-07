/*
 * mod_input-guard — suppress stock EW input while the overlay panel is open
 * (original MIT code).
 *
 * The E420Z overlay notes document that kernel EVIOCGRAB is denied on the N3,
 * so input must be suppressed above evdev. This mod installs two small inline
 * hooks on the exported BSP entry points in libew_gls.so:
 *
 *     void EwBspKeyEventProcess  (void *, void *, void *, void *);
 *     void EwBspTouchEventProcess(void *, void *, void *, void *);
 *
 * Both return void (verified against the 0900 decomp), so returning early is
 * safe. While /data/local/tmp/odji/overlay-on exists the hooks return without
 * forwarding; otherwise they call a trampoline with the original prologue and
 * continue into the real function.
 *
 * The overlay panel reads /dev/input/event0+event3 directly, so it keeps
 * working while the stock UI is muted.
 *
 * Hooks are installed from a late thread because the odji loader (and the
 * E420Z loader) preload mods before dji_glasses dlopens libew_gls.so.
 *
 * License: MIT. The hook technique (save prologue, absolute jump, trampoline)
 * is generic; no E420Z/natartos code is copied.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdarg.h>

#include "../../api.h"

#define IG_STATE_DIR  "/data/local/tmp/odji"
#define IG_FLAG       IG_STATE_DIR "/overlay-on"
#define IG_FLAG_ANLG  IG_STATE_DIR "/analog-on"
#define IG_FLAG_POP   "/tmp/odji-rf-popup.txt"
#define IG_FLAG_VID   "/tmp/odji-sdr-canvas.bin"
#define IG_LOG        IG_STATE_DIR "/input-guard.log"
#define IG_STATE      IG_STATE_DIR "/input-guard.state"

#define IG_JUMP_LEN 16

/* ------------------------------------------------------------- pure logic */

int ig_should_suppress(int flag_present)
{
    return flag_present ? 1 : 0;
}

/* ldr x16, #8 ; br x16 ; .quad target  — a 16-byte absolute branch. */
void ig_encode_jump(uint8_t out[IG_JUMP_LEN], uint64_t target)
{
    uint32_t insn[2];
    insn[0] = 0x58000050u; /* ldr x16, #8  (literal at PC+8) */
    insn[1] = 0xD61F0200u; /* br  x16 */
    memcpy(out, insn, 8);
    memcpy(out + 8, &target, 8);
}

/* saved original prologue (16 B) followed by a jump back to target+16. */
void ig_build_trampoline(uint8_t out[32], const uint8_t saved[IG_JUMP_LEN],
                         uint64_t resume)
{
    memcpy(out, saved, IG_JUMP_LEN);
    ig_encode_jump(out + IG_JUMP_LEN, resume);
}

/* Copy the original prologue out, then overwrite the target with a jump. */
void ig_patch(uint8_t *code, uint64_t target, uint8_t saved[IG_JUMP_LEN])
{
    memcpy(saved, code, IG_JUMP_LEN);
    ig_encode_jump(code, target);
}

/* ------------------------------------------------------------- runtime ---- */

#if defined(__aarch64__) && !defined(ODJI_INPUT_TEST)

#include <pthread.h>
#include <dlfcn.h>
#include <sys/mman.h>

typedef void (*ew_process4_fn)(void *, void *, void *, void *);
typedef void (*ew_process5_fn)(void *, void *, void *, void *, void *);

static volatile int g_run;
static pthread_t g_thread;
static void *g_tramp_key;
static void *g_tramp_touch;
static volatile int g_key_hooked;
static volatile int g_touch_hooked;
static volatile unsigned long g_suppressed;
static volatile unsigned long g_forwarded;

static void ig_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(IG_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int ig_flag_on(void)
{
    return (access(IG_FLAG, F_OK) == 0 ||
            access(IG_FLAG_ANLG, F_OK) == 0 ||
            access(IG_FLAG_POP, F_OK) == 0 ||
            access(IG_FLAG_VID, F_OK) == 0);
}

/* Key event entry point (4 args); forward verbatim when not suppressed. */
static void ig_key_hook(void *a, void *b, void *c, void *d)
{
    if (ig_should_suppress(ig_flag_on())) {
        __atomic_add_fetch(&g_suppressed, 1, __ATOMIC_RELAXED);
        return;
    }
    __atomic_add_fetch(&g_forwarded, 1, __ATOMIC_RELAXED);
    ((ew_process4_fn)g_tramp_key)(a, b, c, d);
}

/* Touch event entry point (5 args on G3/N3); forward all 5 verbatim. */
static void ig_touch_hook(void *a, void *b, void *c, void *d, void *e)
{
    if (ig_should_suppress(ig_flag_on())) {
        __atomic_add_fetch(&g_suppressed, 1, __ATOMIC_RELAXED);
        return;
    }
    __atomic_add_fetch(&g_forwarded, 1, __ATOMIC_RELAXED);
    ((ew_process5_fn)g_tramp_touch)(a, b, c, d, e);
}

static void *ig_page(void *addr)
{
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    return (void *)((uintptr_t)addr & ~((uintptr_t)ps - 1));
}

static void *ig_resolve_sym(const char *sym)
{
    void *target = dlsym(RTLD_DEFAULT, sym);
    if (target) return target;
    void *ew = dlopen("/system/lib64/libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
    if (!ew) ew = dlopen("libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
    if (ew) target = dlsym(ew, sym);
    return target;
}

/* Install one hook. Returns 0 on success, -1 with a reason in *why. */
static int ig_install(const char *sym, void *hook, void **tramp_out,
                      const char **why)
{
    void *target = ig_resolve_sym(sym);
    if (!target) {
        *why = "symbol not loaded";
        return -1;
    }

    uint8_t saved[IG_JUMP_LEN];
    memcpy(saved, target, IG_JUMP_LEN);

    void *tr = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tr == MAP_FAILED) {
        *why = "mmap trampoline failed";
        return -1;
    }
    ig_build_trampoline((uint8_t *)tr, saved, (uint64_t)target + IG_JUMP_LEN);
    if (mprotect(tr, 4096, PROT_READ | PROT_EXEC) != 0) {
        munmap(tr, 4096);
        *why = "mprotect trampoline failed";
        return -1;
    }

    void *page = ig_page(target);
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    if (mprotect(page, (size_t)ps, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        munmap(tr, 4096);
        *why = "mprotect target failed";
        return -1;
    }
    ig_patch((uint8_t *)target, (uint64_t)hook, saved);
    __builtin___clear_cache((char *)target, (char *)target + IG_JUMP_LEN);
    mprotect(page, (size_t)ps, PROT_READ | PROT_EXEC);

    *tramp_out = tr;
    *why = "ok";
    return 0;
}

static void ig_write_state(void)
{
    FILE *f = fopen(IG_STATE, "w");
    if (!f) return;
    fprintf(f, "key_hooked=%d touch_hooked=%d suppressed=%lu forwarded=%lu "
               "flag=%d\n",
            g_key_hooked, g_touch_hooked, g_suppressed, g_forwarded,
            ig_flag_on());
    fclose(f);
}

static void *ig_worker(void *arg)
{
    (void)arg;
    const char *why = "";
    for (int i = 0; i < 150 && g_run; i++) { /* up to ~30 s */
        if (!g_key_hooked &&
            ig_install("EwBspKeyEventProcess", (void *)ig_key_hook,
                       &g_tramp_key, &why) == 0) {
            g_key_hooked = 1;
            ig_log("key hook installed (%s)", why);
        }
        if (!g_touch_hooked &&
            ig_install("EwBspTouchEventProcess", (void *)ig_touch_hook,
                       &g_tramp_touch, &why) == 0) {
            g_touch_hooked = 1;
            ig_log("touch hook installed (%s)", why);
        }
        if (g_key_hooked && g_touch_hooked) break;
        usleep(200 * 1000);
    }
    if (!g_key_hooked) ig_log("key hook not installed: %s", why);
    if (!g_touch_hooked) ig_log("touch hook not installed: %s", why);

    while (g_run) {
        ig_write_state();
        usleep(1000 * 1000);
    }
    return NULL;
}

static int ig_start(void)
{
    if (g_run) return 0;
    g_run = 1;
    ig_log("init");
    if (pthread_create(&g_thread, NULL, ig_worker, NULL) != 0) {
        ig_log("pthread_create failed");
        g_run = 0;
        return 1;
    }
    return 0;
}

static void ig_stop(void)
{
    if (!g_run) return;
    g_run = 0;
    pthread_join(g_thread, NULL);
    ig_log("exit");
}

static int mod_init(void) { return ig_start(); }
static void mod_exit(void) { ig_stop(); }

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb;
    (void)ud;
    ig_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "input-guard",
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

/* Direct-preload autostart (E420Z-loader path), opt-in. */
__attribute__((constructor)) static void ig_ctor(void)
{
    const char *a = getenv("ODJI_INPUT_AUTOSTART");
    if (a && a[0] == '1') ig_start();
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return ig_start();
}

#endif /* __aarch64__ && !ODJI_INPUT_TEST */
