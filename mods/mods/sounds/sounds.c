/*
 * mod_sounds — mutable buzzer policy for the N3 stock UI (original MIT code).
 *
 * The goggles' key sounds are PWM notes, not the WAV files in
 * /system/etc/audio. Every path ends in libapp_util.so's C sink
 * `gs_buzzer_playback(ctx, freq, duty, ms)`:
 *
 *   buzzer_play(type, name, loop, vol)      high-level WAV-name API
 *     -> BuzzerManager -> SoundWithBuzzerPolicy::playBack
 *        -> gs_buzzer_playback@plt
 *   gs_buzzer_play_note(ctx, note, extra)   note -> frequency
 *     -> gs_buzzer_playback@plt
 *
 * The policy methods call the sinks through the PLT (verified on fw 0900
 * build 29024), so plain LD_PRELOAD interposition covers the menu/theme path
 * without patching code. The warning/pairing entry points are interposed too:
 * they mark the thread as "system" so mode UI can mute navigation clicks while
 * battery/overheat/pairing tones stay audible.
 *
 * Modes (file /data/local/tmp/odji/sounds.mode, written by analog-menu):
 *   off  stock sounds
 *   ui   mute navigation sounds, keep warnings and pairing
 *   all  mute every buzzer sound
 *
 * License: MIT. Original code; the interposition pattern is the same one used
 * by mod_display_hook. No vendor code is copied or redistributed.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <sys/syscall.h>

#include "../../api.h"

#define SND_DIR  "/data/local/tmp/odji"
#define SND_MODE SND_DIR "/sounds.mode"
#define SND_LOG  SND_DIR "/sounds.log"

enum { SND_OFF = 0, SND_UI = 1, SND_ALL = 2 };

/* ------------------------------------------------------------ pure logic */

static int snd_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

static int snd_starts(const char *s, const char *prefix)
{
    while (*prefix) {
        if (snd_lower((unsigned char)*s) != *prefix) return 0;
        s++, prefix++;
    }
    return 1;
}

/* Accept "off"/"ui"/"all" and 0/1/2, with surrounding blanks. */
int snd_parse_mode(const char *text)
{
    if (!text) return SND_OFF;
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
        text++;
    if (snd_starts(text, "all") || *text == '2') return SND_ALL;
    if (snd_starts(text, "ui") || *text == '1') return SND_UI;
    if (snd_starts(text, "off") || *text == '0') return SND_OFF;
    return SND_OFF;
}

static const char *snd_basename(const char *path)
{
    const char *base = path;
    for (const char *p = path; p && *p; p++)
        if (*p == '/') base = p + 1;
    return base;
}

/* The stock navigation sounds (the audio.conf list on fw 0900). A name that
 * is not in this set is treated as a system sound and kept in UI mode. */
int snd_is_ui_sound(const char *name)
{
    static const char *const ui[] = {
        "2-ButtonAndSelectBox.wav", "3-Selector.wav", "4-Back.wav",
        "5-SwitchSelectedBox.wav", "6-EnterMenu.wav", "7-ExitMenu.wav",
        "14-SwitchGear.wav", "15-MoveFocus.wav", "16-ParentMenu.wav",
        "17-SubMenu.wav", NULL
    };
    if (!name || !*name) return 0;
    const char *base = snd_basename(name);
    for (int i = 0; ui[i]; i++)
        if (!strcmp(base, ui[i])) return 1;
    return 0;
}

/* Sink decision: no name, only the thread-local system flag. */
int snd_mute_sink(int mode, int system)
{
    if (mode == SND_ALL) return 1;
    if (mode == SND_UI && !system) return 1;
    return 0;
}

/* Named high-level call: only mute names we know are navigation sounds. */
int snd_mute_named(int mode, const char *name)
{
    if (mode == SND_ALL) return 1;
    if (mode == SND_UI) return snd_is_ui_sound(name);
    return 0;
}

/* --------------------------------------------------------------- runtime */

#ifndef ODJI_SOUNDS_TEST

#define AT_FDCWD_ (-100)

static __thread int g_system;
static volatile unsigned long g_muted;
static volatile unsigned long g_forwarded;
static volatile int g_mode_seen = -1;
static volatile int g_logs;

typedef int  (*bp_fn)(unsigned, const char *, int, unsigned);
typedef int  (*bs_fn)(void);
typedef long (*sink_fn)(void *, unsigned long, unsigned long, unsigned long);

static bp_fn g_buzzer_play;
static bs_fn g_buzzer_stop;
static sink_fn g_playback;
static sink_fn g_play_note;
static sink_fn g_warning;
static sink_fn g_bat_warning;
static sink_fn g_pairing;
static sink_fn g_pairing_done;
static sink_fn g_enable_bat;

static void snd_put(int fd, const char *s)
{
    while (s && *s) {
        long n = syscall(SYS_write, fd, s, strlen(s));
        if (n <= 0) break;
        s += n;
    }
}

static void snd_put_ul(int fd, unsigned long v)
{
    char buf[24];
    int i = (int)sizeof buf;
    buf[--i] = 0;
    if (!v) buf[--i] = '0';
    while (v && i > 0) { buf[--i] = (char)('0' + (v % 10)); v /= 10; }
    snd_put(fd, buf + i);
}

static void snd_log(const char *a, const char *b, unsigned long n)
{
    int fd = (int)syscall(SYS_openat, AT_FDCWD_, SND_LOG,
                          O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return;
    snd_put(fd, a);
    if (b) { snd_put(fd, " "); snd_put(fd, b); }
    if (n != (unsigned long)-1) { snd_put(fd, " n="); snd_put_ul(fd, n); }
    snd_put(fd, "\n");
    close(fd);
}

static int snd_read_mode(void)
{
    char buf[16];
    int fd = (int)syscall(SYS_openat, AT_FDCWD_, SND_MODE, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return SND_OFF;
    long n = syscall(SYS_read, fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return SND_OFF;
    buf[n] = 0;
    int mode = snd_parse_mode(buf);
    if (mode != g_mode_seen && g_logs < 40) {
        static const char *const names[] = {"off", "ui", "all"};
        g_mode_seen = mode;
        snd_log("mode", names[mode], (unsigned long)-1);
    }
    return mode;
}

static void snd_resolve(void)
{
    if (!g_buzzer_play) *(void **)&g_buzzer_play = dlsym(RTLD_NEXT, "buzzer_play");
    if (!g_buzzer_stop) *(void **)&g_buzzer_stop = dlsym(RTLD_NEXT, "buzzer_stop");
    if (!g_playback)    *(void **)&g_playback    = dlsym(RTLD_NEXT, "gs_buzzer_playback");
    if (!g_play_note)   *(void **)&g_play_note   = dlsym(RTLD_NEXT, "gs_buzzer_play_note");
    if (!g_warning)     *(void **)&g_warning     = dlsym(RTLD_NEXT, "gs_buzzer_warning");
    if (!g_bat_warning) *(void **)&g_bat_warning = dlsym(RTLD_NEXT, "gs_buzzer_BatWarning");
    if (!g_pairing)     *(void **)&g_pairing     = dlsym(RTLD_NEXT, "gs_buzzer_pairing");
    if (!g_pairing_done)*(void **)&g_pairing_done = dlsym(RTLD_NEXT, "gs_buzzer_pairing_done");
    if (!g_enable_bat)  *(void **)&g_enable_bat  = dlsym(RTLD_NEXT, "gs_buzzer_enable_bat");
}

static int snd_system_begin(void)
{
    int saved = g_system;
    g_system++;
    return saved;
}

static void snd_system_end(int saved)
{
    g_system = saved;
}

__attribute__((visibility("default")))
int buzzer_play(unsigned type, const char *name, int loop, unsigned vol)
{
    snd_resolve();
    int mode = snd_read_mode();
    if (snd_mute_named(mode, name)) {
        g_muted++;
        if (g_logs++ < 20) snd_log("mute buzzer_play", name ? name : "(null)", type);
        return 1;
    }
    if (!g_buzzer_play) return 0;
    g_forwarded++;
    int saved = snd_system_begin();
    int rc = g_buzzer_play(type, name, loop, vol);
    snd_system_end(saved);
    return rc;
}

__attribute__((visibility("default")))
int buzzer_stop(void)
{
    snd_resolve();
    if (snd_read_mode() == SND_ALL) {
        g_muted++;
        return 0;
    }
    if (!g_buzzer_stop) return 0;
    g_forwarded++;
    return g_buzzer_stop();
}

__attribute__((visibility("default")))
long gs_buzzer_playback(void *ctx, unsigned long freq, unsigned long duty,
                        unsigned long ms)
{
    snd_resolve();
    int mode = snd_read_mode();
    if (snd_mute_sink(mode, g_system)) {
        g_muted++;
        if (g_logs++ < 20) snd_log("mute playback", NULL, freq);
        return 0;
    }
    g_forwarded++;
    return g_playback ? g_playback(ctx, freq, duty, ms) : 0;
}

__attribute__((visibility("default")))
long gs_buzzer_play_note(void *ctx, unsigned long note, unsigned long extra,
                         unsigned long unused)
{
    snd_resolve();
    int mode = snd_read_mode();
    if (mode == SND_ALL) {
        g_muted++;
        return 0;
    }
    g_forwarded++;
    return g_play_note ? g_play_note(ctx, note, extra, unused) : 0;
}

/* System sounds: ALL mutes them outright; UI marks the thread and forwards so
 * the sink interposer keeps them audible. */
#define SND_SYSTEM_WRAP(real)                                        \
    do {                                                                 \
        snd_resolve();                                                   \
        if (snd_read_mode() == SND_ALL) {                                \
            g_muted++;                                                   \
            return 0;                                                    \
        }                                                                \
        int saved_ = snd_system_begin();                                 \
        long rc_ = (real) ? (real)(a, b, c, d) : 0;                      \
        snd_system_end(saved_);                                          \
        g_forwarded++;                                                   \
        return rc_;                                                      \
    } while (0)

__attribute__((visibility("default")))
long gs_buzzer_warning(void *a, unsigned long b, unsigned long c, unsigned long d)
{
    SND_SYSTEM_WRAP(g_warning);
}

__attribute__((visibility("default")))
long gs_buzzer_BatWarning(void *a, unsigned long b, unsigned long c, unsigned long d)
{
    SND_SYSTEM_WRAP(g_bat_warning);
}

__attribute__((visibility("default")))
long gs_buzzer_pairing(void *a, unsigned long b, unsigned long c, unsigned long d)
{
    SND_SYSTEM_WRAP(g_pairing);
}

__attribute__((visibility("default")))
long gs_buzzer_pairing_done(void *a, unsigned long b, unsigned long c,
                            unsigned long d)
{
    SND_SYSTEM_WRAP(g_pairing_done);
}

/* Battery-warning enable is state, not sound: always forward so muting never
 * changes the UI's safety policy. */
__attribute__((visibility("default")))
long gs_buzzer_enable_bat(void *a, unsigned long b, unsigned long c,
                          unsigned long d)
{
    snd_resolve();
    g_forwarded++;
    return g_enable_bat ? g_enable_bat(a, b, c, d) : 0;
}

static int snd_init(void)
{
    snd_resolve();
    snd_log("init", g_playback ? "sink resolved" : "sink missing",
            (unsigned long)-1);
    return 0;
}

static void snd_exit(void)
{
    int fd = (int)syscall(SYS_openat, AT_FDCWD_, SND_DIR "/sounds.state",
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    snd_put(fd, "muted=");
    snd_put_ul(fd, g_muted);
    snd_put(fd, " forwarded=");
    snd_put_ul(fd, g_forwarded);
    snd_put(fd, "\n");
    close(fd);
}

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb;
    (void)ud;
    (void)label;
    return 0;
}

static const odji_mod_t MOD = {
    .name = "sounds",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = snd_init,
    .exit = snd_exit,
    .register_menu = mod_register_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

/* Resolve early: an interposer can be called before the loader's init(). */
__attribute__((constructor)) static void snd_ctor(void)
{
    snd_resolve();
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return snd_init();
}

#endif /* !ODJI_SOUNDS_TEST */
