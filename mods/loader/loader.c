/*
 * odji-mods loader — original skeleton, written for OpenDJI (MIT).
 *
 * Architecture pattern (public knowledge, cf. AGPL-3.0 natartos README):
 *   the goggles' main UI process (dji_glasses) is started with this .so in
 *   LD_PRELOAD; a constructor discovers *.so mods in a directory and dlopen()s
 *   them. We write /data and /vendor only — never /system — and we ship a
 *   crash guard so a bad mod cannot boot-loop the UI.
 *
 * NOT copied from natartos/toolya; any resemblance is the shared public
 * pattern only. See mods/NOTICE for attribution.
 *
 * Device layout (installed by mods/host/install_mods.py):
 *   /vendor/odji/libodji_loader.so      this loader (LD_PRELOAD)
 *   /vendor/odji/mods/  (mod .so files)  mods
 *   /data/local/tmp/odji/loader.log     loader log
 *   /data/local/tmp/odji/state          crash-guard state
 *   /data/local/tmp/odji/DISABLED       kill switch (touch to disable mods)
 *
 * Env overrides (host-side testing): ODJI_MODS_DIR, ODJI_STATE_DIR.
 *
 * Status: SCAFFOLD. The constructor/dlopen/crash-guard logic is real and
 * compiles for aarch64; the menu bridge and the dji_glasses hook points are
 * placeholders to be filled after on-device REA (see mods/README.md roadmap).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "../api.h"
#include "marker.h"

#define DEFAULT_MODS_DIR  "/vendor/odji/mods"
#define DEFAULT_STATE_DIR "/data/local/tmp/odji"
#define MAX_MODS 32
#define CRASH_LIMIT 5        /* consecutive unclean boots ... */
#define CRASH_WINDOW_S 120   /* ... within this window => DISABLED */
#define SURVIVE_S 30         /* process alive this long => boot counts as clean */
#define HEALTH_WAIT_S 30     /* UI: extra wait for the first presented frame */

typedef const odji_mod_t *(*entry_fn)(void);

static void     *g_handles[MAX_MODS];
static odji_mod_t *g_mods[MAX_MODS];
static char      g_mod_files[MAX_MODS][64];
static int       g_nmods;
static FILE     *g_log;

/* ── Render health signal (see api.h) ──────────────────────────────────
 * One counter per process, exported so any mod can bump it. A mod that
 * presents a frame calls odji_health_frame(); the loader writes
 * <state>/frames so the host can tell "pid alive" from "UI alive". */
__attribute__((visibility("default"))) volatile unsigned long odji_frames_flowed;
__attribute__((visibility("default"))) volatile int odji_health_active;

__attribute__((visibility("default")))
void odji_health_signal(void)
{
    odji_health_active = 1;
    __atomic_add_fetch(&odji_frames_flowed, 1, __ATOMIC_RELAXED);
}

static void log_line(const char *fmt, ...)
{
    va_list ap;
    time_t t = time(NULL);
    if (!g_log) return;
    fprintf(g_log, "[%ld] ", (long)t);
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static const char *state_dir(void)
{
    const char *d = getenv("ODJI_STATE_DIR");
    return d && *d ? d : DEFAULT_STATE_DIR;
}

static const char *mods_dir(void)
{
    const char *d = getenv("ODJI_MODS_DIR");
    return d && *d ? d : DEFAULT_MODS_DIR;
}

static void path_join(char *out, size_t n, const char *dir, const char *name)
{
    snprintf(out, n, "%s/%s", dir, name);
}

/* ── Crash guard ────────────────────────────────────────────────────────
 * state file lines:  last_start=<epoch>  unclean=0|1  crashes=<n>
 *                    last_pid=<pid>
 * Main-vs-worker discriminator: dji_glasses daemonizes helper processes
 * (double-fork → ppid == 1) and re-execs itself (exec keeps the pid), so
 * ppid and single loader-starts cannot identify "a boot". Counting every
 * loader start tripped the guard within seconds on-device (live finding
 * 2026-12-02). Instead the first loader-bearing process to flock() exclusive
 * on <state>/main.lock is the "main": it writes the state and counts
 * crashes; everyone else (daemonized workers, re-execs) skips accounting.
 * flock releases on process death, so a real crash frees the lock for the
 * respawned main. O_CLOEXEC makes a re-exec'd main re-acquire and skip
 * counting via last_pid (same boot, not a crash). A crash is counted when
 * the previous main did not mark itself clean (died within SURVIVE_S), the
 * start was within CRASH_WINDOW_S, and it was a different pid. At
 * CRASH_LIMIT consecutive unclean boots, write DISABLED and skip all mods.
 * The main's watchdog marks the boot clean after SURVIVE_S.
 */
static int g_main_lock_fd = -1; /* held for the process lifetime by the main */

static int crash_guard_allows(void)
{
    char p[512], disabled[512], lp[512];
    path_join(disabled, sizeof disabled, state_dir(), "DISABLED");
    if (access(disabled, F_OK) == 0) {
        log_line("crash-guard: DISABLED present, running stock");
        return 0;
    }
    path_join(lp, sizeof lp, state_dir(), "main.lock");
    int am_main = 0;
    int lfd = open(lp, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (lfd >= 0) {
        struct flock fl;
        memset(&fl, 0, sizeof fl);
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        if (fcntl(lfd, F_SETLK, &fl) == 0) { am_main = 1; g_main_lock_fd = lfd; }
        else close(lfd);
    }
    path_join(p, sizeof p, state_dir(), "state");
    long last_start = 0, crashes = 0, unclean = 0, last_pid = 0;
    FILE *f = fopen(p, "r");
    if (f) {
        char key[32]; long val;
        while (fscanf(f, "%31[^=]=%ld\n", key, &val) == 2) {
            if (!strcmp(key, "last_start")) last_start = val;
            else if (!strcmp(key, "crashes")) crashes = val;
            else if (!strcmp(key, "unclean")) unclean = val;
            else if (!strcmp(key, "last_pid")) last_pid = val;
        }
        fclose(f);
    }
    long now = (long)time(NULL);
    if (am_main && last_pid != (long)getpid()) {
        if (unclean && now - last_start <= CRASH_WINDOW_S) {
            crashes++;
            log_line("crash-guard: unclean previous boot, crashes=%ld", crashes);
            if (crashes >= CRASH_LIMIT) {
                FILE *d = fopen(disabled, "w");
                if (d) { fprintf(d, "crash guard tripped at %ld\n", now); fclose(d); }
                log_line("crash-guard: LIMIT reached -> DISABLED written, running stock");
                return 0;
            }
        } else if (now - last_start > CRASH_WINDOW_S) {
            crashes = 0;
        }
    }
    if (am_main) {
        f = fopen(p, "w");
        if (f) {
            fprintf(f, "last_start=%ld\nunclean=1\ncrashes=%ld\nlast_pid=%ld\n",
                    now, crashes, (long)getpid());
            fclose(f);
        }
    }
    return 1;
}

static int loader_is_ui(void)
{
    char comm[32] = {0};
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) return 0;
    if (!fgets(comm, sizeof comm, f)) comm[0] = '\0';
    fclose(f);
    return strstr(comm, "dji_glasses") != NULL;
}

/* Publish the render health so the host can require frames. Only the main
 * (lock holder) writes it; a render child's counter is its own. */
static void *health_writer(void *arg)
{
    (void)arg;
    if (g_main_lock_fd < 0) return NULL;
    for (;;) {
        char p[512];
        path_join(p, sizeof p, state_dir(), "frames");
        FILE *f = fopen(p, "w");
        if (f) {
            fprintf(f, "frames=%lu health=%d\n",
                    odji_frames_flowed, odji_health_active);
            fclose(f);
        }
        sleep(1);
    }
    return NULL;
}

static void *watchdog(void *arg)
{
    (void)arg;
    sleep(SURVIVE_S); /* if we get here, the process survived */
    if (g_main_lock_fd < 0) return NULL; /* workers never write boot state */

    /* Render-aware: the UI is not "clean" just because the pid survived.
     * If a health producer is loaded (display-hook/overlay), wait for at
     * least one presented frame before clearing the crash counter. */
    if (loader_is_ui() && odji_health_active) {
        for (int i = 0; i < HEALTH_WAIT_S && odji_frames_flowed == 0; i++)
            sleep(1);
        if (odji_frames_flowed == 0) {
            log_line("crash-guard: UI alive but 0 frames after %ds -> NOT clean",
                     SURVIVE_S + HEALTH_WAIT_S);
            return NULL; /* leave unclean=1; field_daemon sees frames=0 */
        }
    }

    char p[512];
    path_join(p, sizeof p, state_dir(), "state");
    FILE *f = fopen(p, "w");
    if (f) {
        fprintf(f, "last_start=%ld\nunclean=0\ncrashes=0\n", (long)time(NULL));
        fclose(f);
    }
    log_line("crash-guard: boot marked clean after %ds (frames=%lu)",
             SURVIVE_S, odji_frames_flowed);
    return NULL;
}

/* ── Mod discovery + load ─────────────────────────────────────────────── */
static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* Per-process mod selection (our take on natartos's enabled/<so> markers,
 * mods/host/dji_sys-inject.md): the UI keeps the historical behavior (every
 * .so in the mods dir); any other target loads mods ONLY from
 * <state_dir>/preload.<exe>.list (one per line), none without it. */
static int exe_basename(char *out, size_t n)
{
    char cmd[256];
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t r = read(fd, cmd, sizeof cmd - 1);
    close(fd);
    if (r <= 0) return -1;
    cmd[r] = 0; /* argv[0] is the first NUL-terminated string */
    const char *b = strrchr(cmd, '/');
    snprintf(out, n, "%s", b ? b + 1 : cmd);
    return 0;
}

static int listed_in(const char *name, const char *listpath)
{
    FILE *f = fopen(listpath, "r");
    if (!f) return 0;
    char line[128];
    int hit = 0;
    while (fgets(line, sizeof line, f))
    {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r' ||
                     line[l - 1] == ' ')) line[--l] = 0;
        if (l && !strcmp(line, name)) { hit = 1; break; }
    }
    fclose(f);
    return hit;
}

/* Publish every mod .so in the directory plus its enable-marker state, so
 * the UI can turn mods back on after a restart (mods.list only has the ones
 * loaded in this session). */
static void write_mods_available(char *const *names, int n)
{
    char p[512], t[512];
    path_join(t, sizeof t, state_dir(), "mods.available.tmp");
    FILE *f = fopen(t, "w");
    if (!f) return;
    for (int i = 0; i < n; i++) {
        if (!strcmp(names[i], "libodji_loader.so")) continue;
        fprintf(f, "%s %d\n", names[i],
                odji_marker_enabled(state_dir(), names[i]) ? 1 : 0);
    }
    fclose(f);
    path_join(p, sizeof p, state_dir(), "mods.available");
    rename(t, p);
}

static int load_mods(void)
{
    const char *dir = mods_dir();

    char exe[128], listpath[512];
    int have_list = 0;
    if (exe_basename(exe, sizeof exe) == 0) {
        path_join(listpath, sizeof listpath, state_dir(), "");
        snprintf(listpath + strlen(listpath), sizeof listpath - strlen(listpath),
                 "preload.%s.list", exe);
        have_list = access(listpath, F_OK) == 0;
        if (have_list) log_line("per-process list: %s", listpath);
        else if (strcmp(exe, "dji_glasses")) {
            /* dji_sys is a fork-server: every duss worker inherits the
             * preload, and pre-per-process lists each worker loaded all
             * mods (live finding 2026-12-03: fork-storm; session reverted
             * with setprop dji.system_service 1). Non-UI targets opt in
             * mod by mod via preload.<exe>.list; no file = no mods. */
            log_line("mods: none for %s (no preload.%s.list)", exe, exe);
            return 0;
        }
    }

    DIR *d = opendir(dir);
    if (!d) { log_line("mods: dir not found: %s", dir); return 0; }

    char *names[MAX_MODS];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < MAX_MODS) {
        size_t l = strlen(e->d_name);
        if (l > 3 && !strcmp(e->d_name + l - 3, ".so"))
            names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof names[0], cmp_str);
    write_mods_available(names, n);

    int loaded = 0;
    /* Skip the loader's own .so if it happens to live in the mods dir
     * (flat /vendor layout: /vendor/libodji_loader.so beside mod_*.so). */
    const char *loader_name = "libodji_loader.so";
    for (int i = 0; i < n; i++) {
        if (!strcmp(names[i], loader_name)) {
            log_line("mod %s: loader itself, skipped", names[i]);
            free(names[i]); continue;
        }
        if (have_list && !listed_in(names[i], listpath)) {
            log_line("mod %s: not in %s list, skipped", names[i], exe);
            free(names[i]); continue;
        }
        if (!odji_marker_enabled(state_dir(), names[i])) {
            log_line("mod %s: no enabled marker, skipped", names[i]);
            free(names[i]); continue;
        }
        char path[1024];
        path_join(path, sizeof path, dir, names[i]);
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { log_line("mod %s: dlopen failed: %s", names[i], dlerror()); free(names[i]); continue; }
        entry_fn fn = (entry_fn)dlsym(h, "odji_mod_entry");
        if (!fn) { log_line("mod %s: no odji_mod_entry, skipped", names[i]); dlclose(h); free(names[i]); continue; }
        const odji_mod_t *m = fn();
        if (!m || m->api_version != ODJI_MOD_API_VERSION) {
            log_line("mod %s: api_version mismatch (mod=%u loader=%u), skipped",
                     names[i], m ? m->api_version : 0, ODJI_MOD_API_VERSION);
            dlclose(h); free(names[i]); continue;
        }
        int rc = m->init ? m->init() : 0;
        if (rc != 0) { log_line("mod %s (%s v%s): init rc=%d, disabled for session",
                                m->name, names[i], m->version, rc); dlclose(h); free(names[i]); continue; }
        g_handles[g_nmods] = h;
        g_mods[g_nmods] = (odji_mod_t *)m;
        snprintf(g_mod_files[g_nmods], sizeof g_mod_files[0], "%s", names[i]);
        g_nmods++;
        loaded++;
        log_line("mod loaded: %s v%s (%s)", m->name, m->version, names[i]);
        if (m->register_menu)
            m->register_menu(m->name, NULL, NULL); /* menu bridge: placeholder */
        free(names[i]);
    }
    return loaded;
}

/* Publish the loaded set for the UI (analog-menu MODS row). Only written by
 * a process that actually loaded mods; the preloaded loader also runs in
 * short-lived children (sh/nohup) and must not truncate the UI's list. */
static void write_mods_list(void)
{
    char p[512], t[512];
    path_join(t, sizeof t, state_dir(), "mods.list.tmp");
    FILE *f = fopen(t, "w");
    if (!f) return;
    for (int i = 0; i < g_nmods; i++)
        fprintf(f, "%s %s %s\n", g_mod_files[i], g_mods[i]->name,
                g_mods[i]->version);
    fclose(f);
    path_join(p, sizeof p, state_dir(), "mods.list");
    rename(t, p);
}

/* ── Entry points ─────────────────────────────────────────────────────── */
/* Clear runtime flags (rt-*, see api.h/README "Runtime vs persistent flags").
 * Persistent flags (plain <mod-id>, DISABLED) survive — they carry user
 * intent. Stale runtime flags must not: natartos had a stale overlay flag
 * cause an eternal cleanup→restart loop across respawns. */
static void clear_runtime_flags(void)
{
    const char *dir = state_dir();
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "rt-", 3) != 0) continue;
        char p[512];
        path_join(p, sizeof p, dir, e->d_name);
        if (unlink(p) == 0)
            log_line("rt-flag cleared: %s", e->d_name);
    }
    closedir(d);
}

__attribute__((constructor))
static void odji_loader_ctor(void)
{
    char logp[512];
    snprintf(logp, sizeof logp, "%s/loader.log", state_dir());
    mkdir(state_dir(), 0755);
    g_log = fopen(logp, "a");
    if (!g_log) return;
    log_line("=== odji-mods loader start, pid %d ===", (int)getpid());

    clear_runtime_flags();
    if (!crash_guard_allows()) { log_line("mods skipped, running stock"); return; }

    /* Resolve dlopen/pthread lazily — we are already inside the dynamic
     * linker when LD_PRELOADed, so plain dlopen works on glibc/bionic. */
    int n = load_mods();
    log_line("mods loaded: %d", n);
    /* Only the UI owns mods.list; write it even when every mod is disabled
     * so the menu does not show a stale previous-run list. */
    char exe[128];
    if (exe_basename(exe, sizeof exe) == 0 && !strcmp(exe, "dji_glasses"))
        write_mods_list();

    pthread_t th;
    if (pthread_create(&th, NULL, watchdog, NULL) == 0)
        pthread_detach(th);
    if (pthread_create(&th, NULL, health_writer, NULL) == 0)
        pthread_detach(th);
}

__attribute__((destructor))
static void odji_loader_dtor(void)
{
    for (int i = 0; i < g_nmods; i++)
        if (g_mods[i]->exit) g_mods[i]->exit();
    if (g_log) { log_line("=== odji-mods loader exit ==="); fclose(g_log); g_log = NULL; }
}
