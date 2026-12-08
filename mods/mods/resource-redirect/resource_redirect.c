/*
 * mod_resource_redirect — the first real odji-mod (original code, MIT).
 *
 * Redirects stock asset paths to our own files under /vendor/odji/resources/
 * inside the goggles' UI process, by interposing the libc file calls. This is
 * the same public pattern tinkerglass documents for its background/font/sounds
 * mods (see mods/NOTICE) — the code here is written from scratch, no
 * tinkerglass/natartos code copied.
 *
 * Rules file (default /vendor/odji/resources/redirect.conf, override with
 * ODJI_REDIRECT_CONF for host tests):
 *
 *     # comment lines start with #
 *     /vendor/etc/fonts/dji_font.png=/vendor/odji/resources/my_font.png
 *     /vendor/etc/sounds/=/vendor/odji/resources/sounds/
 *
 * One rule per line, STOCK=OURS. A rule whose stock side ends with '/' is a
 * prefix rule: every path under it is rewritten the same way.
 *
 * Safety properties:
 *   - READ-ONLY redirection: write opens (O_WRONLY/O_RDWR/O_CREAT/O_TRUNC/
 *     O_APPEND, fopen "w"/"a" modes) always go to the STOCK path, never to the
 *     resource tree. The UI can never write into our files through a redirect.
 *   - A redirect target must exist and be readable, otherwise the stock path
 *     is used untouched (a missing resource file degrades to stock behaviour).
 *   - Rules are loaded once at init(); hooks after that only read them.
 *   - All hooks log to a file (default /data/local/tmp/odji/resource-redirect.log,
 *     override with ODJI_REDIRECT_LOG), capped so a hot path cannot fill /data.
 *
 * Interposition scope (important, verified on host in mods/tests):
 *   A dlopen()ed library CANNOT retroactively re-bind the host binary's
 *   already-resolved libc calls. So redirection only applies when this .so is
 *   in LD_PRELOAD itself. mods/host/install_mods.py adds it to the LD_PRELOAD
 *   list automatically (after libodji_loader.so) when it is present in the
 *   build; when loaded only via the loader's dlopen it still loads and logs,
 *   but cannot redirect. That limitation is inherent to ELF interposition, not
 *   to this mod.
 *
 *   Path rule (caught by the host test): glibc dedupes dlopen by PATH. The
 *   LD_PRELOAD path and the loader's mods-dir path must be the SAME FILE PATH,
 *   otherwise the .so is mapped twice with two private rule sets and the
 *   hooks bind to the copy with no rules. install_mods.py preloads
 *   $DEV_ROOT/mods/mod_resource_redirect.so — the same path the loader
 *   discovers — so there is one instance with one rule set.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dlfcn.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>

#include "../../api.h"

#define MAX_RULES 256
#define MAX_PATH 512
#define LOG_CAP 400

/* The interposed symbols MUST be exported: the whole mechanism is LD_PRELOAD
 * symbol interposition, and the framework build uses -fvisibility=hidden. */
#define RR_EXPORT __attribute__((visibility("default")))

typedef struct {
    char stock[MAX_PATH];
    char ours[MAX_PATH];
    size_t stock_len;
    int prefix; /* rule ends with '/' */
} rr_rule_t;

static rr_rule_t g_rules[MAX_RULES];
static int g_nrules;
static int g_loaded;
static FILE *g_log;
static int g_log_lines;
/* Result buffer for map_path(). Thread-local so concurrent hooks in the UI
 * process cannot hand each other a overwritten path. */
static __thread char g_mapped[MAX_PATH];

/* Re-entrancy guard: map_path() itself stats/opens the target, and those
 * calls land in our own hooks. Inside a hook triggered by map_path we must
 * always fall through to the real function. */
static __thread int in_hook;

static int  (*real_open)(const char *, int, ...);
static FILE *(*real_fopen)(const char *, const char *);
static int  (*real_access)(const char *, int);
static int  (*real_stat)(const char *, struct stat *);

static void logline(const char *fmt, ...)
{
    va_list ap;
    if (!g_log || g_log_lines >= LOG_CAP) return;
    fprintf(g_log, "[%ld] ", (long)time(NULL));
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    g_log_lines++;
}

static const char *conf_path(void)
{
    const char *p = getenv("ODJI_REDIRECT_CONF");
    return (p && *p) ? p : "/vendor/odji/resources/redirect.conf";
}

static const char *log_path(void)
{
    const char *p = getenv("ODJI_REDIRECT_LOG");
    return (p && *p) ? p : "/data/local/tmp/odji/resource-redirect.log";
}

/* Returns the replacement path, or NULL to keep the stock path. */
static const char *map_path(const char *path)
{
    int i;
    if (in_hook || !g_loaded || !path) return NULL;
    in_hook = 1;
    for (i = 0; i < g_nrules; i++) {
        rr_rule_t *r = &g_rules[i];
        const char *tail;
        char cand[MAX_PATH];
        if (r->prefix) {
            if (strncmp(path, r->stock, r->stock_len) != 0) continue;
            tail = path + r->stock_len;
            if (snprintf(cand, sizeof cand, "%s%s", r->ours, tail)
                >= (int)sizeof cand) continue;
        } else {
            if (strcmp(path, r->stock) != 0) continue;
            snprintf(cand, sizeof cand, "%s", r->ours);
        }
        if (real_access(cand, R_OK) == 0) {
            logline("redirect: %s -> %s", path, cand);
            in_hook = 0;
            memcpy(g_mapped, cand, strlen(cand) + 1);
            return g_mapped;
        }
        logline("miss (target unreadable): %s -> %s", path, cand);
    }
    in_hook = 0;
    return NULL;
}

static void load_rules(void)
{
    FILE *f = fopen(conf_path(), "r");
    char line[2 * MAX_PATH];
    if (!f) { g_loaded = 1; return; } /* no rules file = pass-through, still valid */
    while (fgets(line, sizeof line, f) && g_nrules < MAX_RULES) {
        char *eq, *nl;
        rr_rule_t *r;
        nl = line + strlen(line);
        while (nl > line && (nl[-1] == '\n' || nl[-1] == '\r')) *--nl = 0;
        if (line[0] == '#' || line[0] == 0) continue;
        eq = strchr(line, '=');
        if (!eq || eq == line || eq[1] == 0) { logline("bad rule: %s", line); continue; }
        r = &g_rules[g_nrules];
        *eq = 0;
        if (strlen(line) >= MAX_PATH || strlen(eq + 1) >= MAX_PATH) { logline("rule too long: %s", line); continue; }
        strcpy(r->stock, line);
        strcpy(r->ours, eq + 1);
        r->stock_len = strlen(r->stock);
        r->prefix = r->stock_len > 0 && r->stock[r->stock_len - 1] == '/';
        g_nrules++;
    }
    fclose(f);
    g_loaded = 1;
    logline("rules loaded: %d from %s", g_nrules, conf_path());
}

/* ── Interposed entry points ──────────────────────────────────────────── */

static int is_read_only(int flags)
{
    int acc = flags & O_ACCMODE;
    if (acc != O_RDONLY) return 0;
    if (flags & (O_TRUNC | O_APPEND)) return 0;
    return 1;
}

RR_EXPORT int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    const char *r;
    if (!real_open) real_open = dlsym(RTLD_NEXT, "open");
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    r = is_read_only(flags) ? map_path(path) : NULL;
    if (r) return real_open(r, flags, mode);
    return real_open(path, flags, mode);
}

#ifdef __GLIBC__
RR_EXPORT int open64(const char *path, int flags, ...)
{
    mode_t mode = 0;
    const char *r;
    if (!real_open) real_open = dlsym(RTLD_NEXT, "open");
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    r = is_read_only(flags) ? map_path(path) : NULL;
    if (r) return real_open(r, flags, mode);
    return real_open(path, flags, mode);
}
#endif

RR_EXPORT FILE *fopen(const char *path, const char *mode)
{
    const char *r;
    if (!real_fopen) real_fopen = dlsym(RTLD_NEXT, "fopen");
    if (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) return real_fopen(path, mode);
    r = map_path(path);
    if (r) return real_fopen(r, mode);
    return real_fopen(path, mode);
}

#ifdef __GLIBC__
RR_EXPORT FILE *fopen64(const char *path, const char *mode)
{
    if (!real_fopen) real_fopen = dlsym(RTLD_NEXT, "fopen");
    return fopen(path, mode);
}
#endif

RR_EXPORT int access(const char *path, int amode)
{
    const char *r;
    if (!real_access) real_access = dlsym(RTLD_NEXT, "access");
    if (amode != R_OK) return real_access(path, amode);
    r = map_path(path);
    if (r) return real_access(r, amode);
    return real_access(path, amode);
}

RR_EXPORT int stat(const char *path, struct stat *buf)
{
    const char *r;
    if (!real_stat) real_stat = dlsym(RTLD_NEXT, "stat");
    r = map_path(path);
    if (r) return real_stat(r, buf);
    return real_stat(path, buf);
}

#ifdef __GLIBC__
RR_EXPORT int stat64(const char *path, struct stat64 *buf)
{
    if (!real_stat) real_stat = dlsym(RTLD_NEXT, "stat");
    return stat(path, (struct stat *)buf);
}
#endif

/* ── odji-mod plumbing ────────────────────────────────────────────────── */

static int mod_init(void)
{
    /* The loader dlopen()s us from the mods dir AND install_mods.py puts us
     * in LD_PRELOAD. glibc dedupes dlopen by PATH, so both must use the same
     * path or the file is mapped twice with two private rule sets (caught by
     * mods/tests on the host). Even then the loader calls init() once per
     * dlopen, so guard anyway: */
    if (g_loaded) { logline("resource-redirect: init called again, skipped"); return 0; }
    g_log = fopen(log_path(), "a"); /* rules not loaded yet -> map_path is
                                      pass-through; in_hook guards anyway */
    if (!g_log) return 1;
    load_rules();
    logline("resource-redirect: init, rules=%d", g_nrules);
    return 0; /* pass-through mode (no rules) is still a valid state */
}

/* Direct-preload support: the E420Z loader starts the UI from dji_services
 * with LD_PRELOAD=<this .so> (no odji loader to call init). The constructor
 * loads the rules; mod_init's g_loaded guard makes the loader's later call a
 * no-op. */
__attribute__((constructor)) static void rr_ctor(void)
{
    mod_init();
}

static void mod_exit(void)
{
    if (g_log) { logline("resource-redirect: exit"); fclose(g_log); g_log = NULL; }
}

static int mod_menu(const char *label, odji_menu_cb cb, void *user)
{
    (void)label; (void)cb; (void)user;
    logline("resource-redirect: menu register requested (bridge not implemented yet)");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "resource-redirect",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}
