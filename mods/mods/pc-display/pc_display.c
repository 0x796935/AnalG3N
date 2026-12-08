/*
 * mod_pc_display — PC -> N3 H.264 receiver + OMX tunnel (original MIT code).
 *
 * Protocol (E420Z n3h264live / docs/PC-TO-GOGGLES.md):
 *   TCP 5572, each access unit = [u32 LE length][Annex-B AU]
 *
 * The listener/AU parser is always present. With ODJI_PC_DISPLAY_OMX=1 the
 * worker also opens the documented vc8000d -> extra_blending tunnel via
 * pc_omx.c and feeds each AU to it. On N3 the probe reaches tunnel=0 but the
 * sink Idle transition needs an E420Z hook_overlay-equivalent display hook;
 * see analysis/pc-omx-tunnel-2026-12-04.md.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>

#include "../../api.h"

#ifdef ODJI_PC_DISPLAY_OMX
#include "pc_omx.h"
#endif

#define PC_PORT 5572
#define PC_LOG  "/data/local/tmp/odji/pc-display.log"
#define PC_MAX_AU (1024 * 1024)

/* Parse one length-prefixed AU from buf[*off..len).
 * Returns 1 = one AU, 0 = need more data, -1 = invalid length. */
int pc_display_parse(const uint8_t *buf, size_t len, size_t *off,
                     const uint8_t **au, size_t *au_len)
{
    size_t o = *off;
    if (o > len || len - o < 4) return 0;
    uint32_t n = (uint32_t)buf[o] | ((uint32_t)buf[o + 1] << 8) |
                 ((uint32_t)buf[o + 2] << 16) | ((uint32_t)buf[o + 3] << 24);
    if (n == 0 || n > PC_MAX_AU) return -1;
    if (len - o - 4 < n) return 0;
    *au = buf + o + 4;
    *au_len = n;
    *off = o + 4 + n;
    return 1;
}

#ifndef ODJI_PC_DISPLAY_TEST

#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>
#include <sys/prctl.h>

static volatile int g_run;
static pthread_t g_thread;
static int g_listen = -1;
static void logline(const char *fmt, ...)
{
    FILE *f = fopen(PC_LOG, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

#ifdef ODJI_PC_DISPLAY_OMX
static pc_omx_t *g_omx;
static void omx_log(void *ud, const char *msg)
{
    (void)ud;
    logline("omx: %s", msg);
}
#endif

static int nal_type(const uint8_t *au, size_t n)
{
    if (n >= 4 && au[0] == 0 && au[1] == 0 && au[2] == 0 && au[3] == 1)
        return n > 4 ? (au[4] & 0x1f) : -1;
    if (n >= 3 && au[0] == 0 && au[1] == 0 && au[2] == 1)
        return n > 3 ? (au[3] & 0x1f) : -1;
    return -1;
}

static void *worker(void *arg)
{
    (void)arg;
#ifdef ODJI_PC_DISPLAY_OMX
    static pc_omx_api_t api;
    int omx_want = 0;
    const char *want = getenv("ODJI_PC_DISPLAY_OMX");
    if (want && want[0] == '1') {
        /* Load the core before any fork: dlopen after fork can deadlock on
         * the linker lock held by a thread that no longer exists. */
        if (pc_omx_api_load(&api) == 0) {
            logline("omx: api loaded");
            omx_want = 1;
        } else {
            logline("omx: api load failed (%s)", pc_omx_api_error);
        }
    }

    if (omx_want) {
        const char *arm = getenv("ODJI_PC_DISPLAY_ARM");
        if (arm && arm[0] == '1') {
            logline("waiting for /data/local/tmp/odji/pc-display-arm");
            int ok = 0;
            for (int i = 0; i < 1800; i++) {
                if (access("/data/local/tmp/odji/pc-display-arm", F_OK) == 0) {
                    ok = 1;
                    break;
                }
                usleep(100 * 1000);
            }
            logline("arm %s", ok ? "ok" : "timeout");
            if (!ok) return NULL;
        }
    }

    if (omx_want) {
        int wr = pc_omx_warmup(&api, omx_log, NULL);
        logline("omx: warmup %s", wr == 0 ? "ok" : "failed");
    }

    /* Documented display release: fork, close the inherited display fds,
     * kill the UI parent, then open the sink in the child. Opt-in. */
    const char *rel = getenv("ODJI_PC_DISPLAY_RELEASE");
    if (rel && rel[0] == '1' && omx_want) {
        pid_t c = fork();
        if (c > 0) {
            logline("release: parent waits for the child");
            for (;;) pause();
        }
        if (c == 0) {
            setsid();
            prctl(PR_SET_NAME, (unsigned long)"odji_pcd", 0, 0, 0);
            if (!getenv("ODJI_PC_DISPLAY_NO_CLOSE"))
                for (int fd = 3; fd < 1024; fd++) close(fd);
            pid_t pp = getppid();
            if (!getenv("ODJI_PC_DISPLAY_NO_KILL")) {
                kill(pp, SIGKILL);
                logline("release: child killed UI parent %d", (int)pp);
            } else {
                logline("release: child keeps UI parent %d", (int)pp);
            }
            logline("release: child continues");
        }
    }

    if (omx_want) {
        g_omx = pc_omx_open(&api, omx_log, NULL);
        logline("omx: open %s", g_omx ? "ok" : "failed");
    }
#endif
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { logline("socket failed"); return NULL; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons(PC_PORT);
    if (bind(s, (struct sockaddr *)&sa, sizeof sa) < 0 ||
        listen(s, 1) < 0) {
        logline("bind/listen %d failed", PC_PORT);
        close(s);
        return NULL;
    }
    g_listen = s;
    logline("listening on %d", PC_PORT);
    while (g_run) {
        int c = accept(s, NULL, NULL);
        if (c < 0) break;
        logline("client connected");
        uint8_t *buf = NULL;
        size_t cap = 0, off = 0;
        for (;;) {
            uint8_t tmp[65536];
            ssize_t r = read(c, tmp, sizeof tmp);
            if (r <= 0) break;
            if (off + (size_t)r > cap) {
                size_t nc = (cap ? cap * 2 : 65536);
                while (nc < off + (size_t)r) nc *= 2;
                uint8_t *nb = realloc(buf, nc);
                if (!nb) { free(buf); buf = NULL; break; }
                buf = nb;
                cap = nc;
            }
            memcpy(buf + off, tmp, (size_t)r);
            off += (size_t)r;
            int bad = 0;
            for (;;) {
                const uint8_t *au = NULL;
                size_t alen = 0, o = 0;
                int rc = pc_display_parse(buf, off, &o, &au, &alen);
                if (rc < 0) { logline("invalid AU length"); bad = 1; break; }
                if (rc == 0) break;
                logline("AU %zu bytes nal=%d", alen, nal_type(au, alen));
#ifdef ODJI_PC_DISPLAY_OMX
                if (g_omx) pc_omx_feed(g_omx, au, alen);
#endif
                memmove(buf, buf + o, off - o);
                off -= o;
            }
            if (bad) break;
        }
        free(buf);
        close(c);
        logline("client closed");
#ifdef ODJI_PC_DISPLAY_OMX
        if (rel && rel[0] == '1') {
            logline("release: restoring stock UI");
            execl("/system/bin/sh", "sh", "-c",
                  "setprop dji.glasses_service 1", (char *)NULL);
        }
#endif
    }
    close(s);
    g_listen = -1;
    return NULL;
}

static int g_lock_fd = -1;

static int acquire_lock(void)
{
    g_lock_fd = open("/data/local/tmp/odji/pc-display.lock",
                     O_CREAT | O_EXCL | O_WRONLY, 0666);
    if (g_lock_fd < 0) return -1;
    write(g_lock_fd, "1", 1);
    return 0;
}

static int is_ui_process(void)
{
    char comm[32] = {0};
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) return 0;
    if (!fgets(comm, sizeof comm, f)) comm[0] = '\0';
    fclose(f);
    return strstr(comm, "dji_glasses") != NULL;
}

static int mod_init(void)
{
    if (!is_ui_process()) return 1;
    if (acquire_lock() != 0) {
        logline("another instance owns pc-display.lock");
        return 1;
    }

    g_run = 1;
    if (pthread_create(&g_thread, NULL, worker, NULL) != 0) {
        logline("pthread_create failed");
        g_run = 0;
        return 1;
    }
    return 0;
}

static void mod_exit(void)
{
    if (g_lock_fd >= 0) {
        close(g_lock_fd);
        unlink("/data/local/tmp/odji/pc-display.lock");
        g_lock_fd = -1;
    }
#ifdef ODJI_PC_DISPLAY_OMX
    if (g_omx) {
        pc_omx_close(g_omx);
        g_omx = NULL;
    }
#endif
    g_run = 0;
    if (g_listen >= 0) close(g_listen);
    pthread_join(g_thread, NULL);
}

/* Direct-preload autostart (E420Z-loader/direct LD_PRELOAD path), opt-in. */
__attribute__((constructor)) static void pc_ctor(void)
{
    const char *a = getenv("ODJI_PC_DISPLAY_AUTOSTART");
    if (a && a[0] == '1') mod_init();
}

static const odji_mod_t MOD = {
    .name = "pc-display",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

#endif /* !ODJI_PC_DISPLAY_TEST */
