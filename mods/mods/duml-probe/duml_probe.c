/*
 * mod_duml_probe — odji-mod that watches the UI process' own DUML traffic
 * (original code, MIT).
 *
 * Purpose: the open question in analysis/odji-mods-injection-2026-12-02.md and
 * analysis/track-a-die-lo-2026-12-02.md is HOW dji_glasses physically
 * transports DUML to the Sparrow2 die (tty? unix socket? which fd?). This mod
 * interposes connect/open/write/read/send/recv/sendto in the UI process,
 * validates DUML v1 frames (0x55 sync, version, header crc8) on every byte
 * stream and aggregates per cmd_set/cmd_id counters, flushed once per second
 * to the log. Read-only observation: hooks never write to observed fds.
 *
 * Frame layout (tools/duml/duml/frame.py):
 *   [0x55][len_lo][len_hi: ver=hi6, len=lo2][crc8] body ... [crc16_lo][crc16_hi]
 *   body = sender(1) receiver(1) seq(u16 LE) cmd_type(1) cmd_set(1) cmd_id(1)
 *   payload... ; len includes sync byte and both CRC bytes.
 *
 * DEVICE CONSTRAINT (live finding 2026-12-02): on bionic API 28 an
 * LD_PRELOADed .so that touches stdio/pthread/dirent/TLS-support machinery
 * deadlocks its host process at startup (futex_wait, single thread; isolated
 * on-device with stub probes; the SAME code passes on glibc). This mod is
 * therefore 100% syscall-based: no stdio, no pthread, no dirent, no dlsym.
 * The "reals" are raw syscalls. Logging is a raw fd with hand-rolled
 * formatting. There is no worker thread — hooks flush the counters.
 *
 * Must be in LD_PRELOAD itself (mod.json "preload": true) — a dlopen()ed
 * library cannot retroactively re-bind the host's libc calls (same rule as
 * resource-redirect, see mods/mods/resource-redirect/resource_redirect.c).
 *
 * fd/transport inventory lives host-side (field_daemon.py --inspect reads
 * /proc/<pid>/fd as root) — in-process opendir deadlocked (see above).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "../../api.h"

#define DUML_EXPORT __attribute__((visibility("default")))

#define LOG_DEFAULT "/data/local/tmp/odji/duml-probe.log"
#define LOG_CAP     4000     /* hard line cap per session */
#define FD_MAX      4096
#define ROUTES_MAX  64

typedef struct {
    uint8_t  set, id;
    uint32_t tx, rx;         /* frame counts, outgoing / incoming */
    uint32_t last_len;
    uint8_t  last_peer;      /* other end's address of the last frame */
    int64_t  last_mono;      /* seconds since first frame */
} route_t;

typedef struct {
    uint8_t  sender, receiver, cmd_type, cmd_set, cmd_id;
    uint16_t seq;
    uint16_t total;          /* wire length incl. sync + CRCs */
    uint16_t payload_len;
} duml_info_t;

static route_t g_routes[ROUTES_MAX];
static int     g_nroutes;
static int     g_logfd = -1;
static int     g_log_lines;
static int     g_openlog_lines;     /* connect/open discovery-line budget */
static int     g_frames_bad;        /* 0x55-prefixed runs failing crc8 */
static int64_t g_t0;                /* first hook call */
static int64_t g_last_flush;
static int64_t g_frames_total;
static uint8_t g_fd_watch[FD_MAX / 8];

static const char *log_path(void)
{
    const char *p = getenv("ODJI_DUML_LOG");
    return (p && *p) ? p : LOG_DEFAULT;
}

/* ── minimal formatting + raw-fd logging (NO stdio) ────────────────────── */

static size_t fmt_u(char *o, uint32_t v)
{
    char t[10];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int i = 0; i < n; i++) o[i] = t[n - 1 - i];
    return (size_t)n;
}

static size_t fmt_x2(char *o, uint8_t v)
{
    static const char h[] = "0123456789abcdef";
    o[0] = h[v >> 4];
    o[1] = h[v & 15];
    return 2;
}

static size_t append_str(char *o, size_t n, size_t cap, const char *s)
{
    while (*s && n < cap - 1) o[n++] = *s++;
    return n;
}

static void log_write(const char *buf, size_t n)
{
    if (g_logfd >= 0)
        syscall(SYS_write, g_logfd, buf, n);
}

/* Opens the log lazily (append) from inside a hook. */
static void log_ensure(void)
{
    if (g_logfd >= 0) return;
    g_logfd = (int)syscall(SYS_openat, AT_FDCWD, log_path(),
                           O_WRONLY | O_CREAT | O_APPEND, 0666);
}

/* Line-capped timestamped line writer. */
static void logline(const char *a, const char *b)
{
    char buf[512];
    size_t n = 0;
    if (g_log_lines >= LOG_CAP) return;
    log_ensure();
    if (g_logfd < 0) return;
    buf[n++] = '[';
    n += fmt_u(buf + n, (uint32_t)time(NULL));
    n = append_str(buf, n, sizeof buf, "] ");
    n = append_str(buf, n, sizeof buf, a);
    n = append_str(buf, n, sizeof buf, b);
    if (n < sizeof buf - 1) buf[n++] = '\n';
    log_write(buf, n);
    g_log_lines++;
}

/* ── DUML v1 frame parser (exported for the host test) ─────────────────── */

static uint8_t duml_crc8(const uint8_t *d)
{
    uint8_t c = 0x77;
    for (int i = 0; i < 3; i++) {
        c ^= d[i];
        for (int b = 0; b < 8; b++)
            c = (c & 1) ? (uint8_t)((c >> 1) ^ 0x8c) : (uint8_t)(c >> 1);
    }
    return c;
}

/* Returns 1 and fills *out when buf starts with a plausible DUML v1 header
 * (sync + version + header crc8). Length sanity only; the body CRC is not
 * verified here (hot path — counters tolerate the rare false positive). */
DUML_EXPORT int duml_parse_frame(const uint8_t *b, size_t n, duml_info_t *out)
{
    uint16_t total;
    if (n < 11 || !b || !out || b[0] != 0x55) return 0;
    total = (uint16_t)(b[1] | ((b[2] & 0x03) << 8));
    if (((b[2] >> 2) & 0x3f) != 1) return 0;      /* version nibble */
    if (total < 13 || total > 1023) return 0;     /* len field max = 0x3ff */
    if (duml_crc8(b) != b[3]) return 0;
    out->sender = b[4];   out->receiver = b[5];
    out->seq = (uint16_t)(b[6] | (b[7] << 8));
    out->cmd_type = b[8]; out->cmd_set = b[9]; out->cmd_id = b[10];
    out->total = total;
    out->payload_len = (uint16_t)(total > 13 ? total - 13 : 0);
    return 1;
}

/* ── route accounting + once-per-second flush ──────────────────────────── */

static void route_note(uint8_t set, uint8_t id, int is_tx, uint16_t len,
                       uint8_t peer)
{
    int i;
    for (i = 0; i < g_nroutes; i++)
        if (g_routes[i].set == set && g_routes[i].id == id) break;
    if (i == g_nroutes && g_nroutes < ROUTES_MAX) {
        g_routes[g_nroutes].set = set;
        g_routes[g_nroutes].id = id;
        g_routes[g_nroutes].tx = 0;
        g_routes[g_nroutes].rx = 0;
        g_nroutes++;
    }
    if (i == g_nroutes) return; /* table full */
    if (is_tx) g_routes[i].tx++; else g_routes[i].rx++;
    g_routes[i].last_len = len;
    g_routes[i].last_peer = peer;
    g_routes[i].last_mono = time(NULL) - g_t0;
}

/* Flushes counters as one line if any second has passed since last flush. */
static void flush_maybe(void)
{
    int64_t now;
    char buf[1024];
    size_t n;
    int64_t total;
    int any;

    if (g_t0 == 0) g_t0 = time(NULL);
    now = time(NULL);
    if (now == g_last_flush) return;
    g_last_flush = now;

    any = 0;
    for (int i = 0; i < g_nroutes; i++)
        if (g_routes[i].tx || g_routes[i].rx) { any = 1; break; }
    if (!any) return;

    log_ensure();
    if (g_logfd < 0 || g_log_lines >= LOG_CAP) return;
    n = 0;
    n = append_str(buf, n, sizeof buf, "[");
    n += fmt_u(buf + n, (uint32_t)now);
    n = append_str(buf, n, sizeof buf, "] t+");
    n += fmt_u(buf + n, (uint32_t)(now - g_t0));
    n = append_str(buf, n, sizeof buf, " frames=");
    n += fmt_u(buf + n, (uint32_t)g_frames_total);
    n = append_str(buf, n, sizeof buf, " bad=");
    n += fmt_u(buf + n, (uint32_t)g_frames_bad);
    for (int i = 0; i < g_nroutes; i++) {
        if (!g_routes[i].tx && !g_routes[i].rx) continue;
        n = append_str(buf, n, sizeof buf, " | ");
        n += fmt_x2(buf + n, g_routes[i].set);
        buf[n++] = '/';
        n += fmt_x2(buf + n, g_routes[i].id);
        n = append_str(buf, n, sizeof buf, " tx=");
        n += fmt_u(buf + n, g_routes[i].tx);
        n = append_str(buf, n, sizeof buf, " rx=");
        n += fmt_u(buf + n, g_routes[i].rx);
        n = append_str(buf, n, sizeof buf, " peer=");
        n += fmt_x2(buf + n, g_routes[i].last_peer);
    }
    if (n < sizeof buf - 1) buf[n++] = '\n';
    log_write(buf, n);
    g_log_lines++;
}

/* ── hooks (raw syscalls only — see the device constraint above) ───────── */

static void fd_mark(int fd)
{
    if (fd >= 0 && fd < FD_MAX) g_fd_watch[fd >> 3] |= (uint8_t)(1u << (fd & 7));
}

static int fd_is_watched(int fd)
{
    return fd >= 0 && fd < FD_MAX &&
           (g_fd_watch[fd >> 3] & (1u << (fd & 7)));
}

static void note_stream(int fd, const void *buf, ssize_t n, int is_tx)
{
    duml_info_t info;
    const uint8_t *b = buf;
    if (n < 11 || !b) return;
    if (b[0] != 0x55) return;                      /* hot-path exit */
    if (!duml_parse_frame(b, (size_t)n, &info)) {
        if (g_frames_bad < 1000000) g_frames_bad++;
        return;
    }
    fd_mark(fd);
    g_frames_total++;
    route_note(info.cmd_set, info.cmd_id, is_tx, info.total, is_tx ?
               info.receiver : info.sender);
    if (g_openlog_lines < 20) {                    /* a few raw samples */
        char a[96], b2[64];
        size_t k = 0;
        k = append_str(a, k, sizeof a, is_tx ? "tx " : "rx ");
        k += fmt_x2(a + k, info.sender);
        k = append_str(a, k, sizeof a, ">");
        k += fmt_x2(a + k, info.receiver);
        k = append_str(a, k, sizeof a, " ");
        k += fmt_x2(a + k, info.cmd_set);
        a[k++] = '/';
        k += fmt_x2(a + k, info.cmd_id);
        a[k] = 0;
        k = 0;
        k = append_str(b2, k, sizeof b2, " len=");
        k += fmt_u(b2 + k, info.total);
        b2[k] = 0;
        logline(a, b2);
        g_openlog_lines++;
    }
    flush_maybe();
}

DUML_EXPORT ssize_t write(int fd, const void *buf, size_t n)
{
    note_stream(fd, buf, (ssize_t)n, 1);
    return syscall(SYS_write, fd, buf, n);
}

DUML_EXPORT ssize_t read(int fd, void *buf, size_t n)
{
    ssize_t r = (ssize_t)syscall(SYS_read, fd, buf, n);
    note_stream(fd, buf, r, 0);
    return r;
}

DUML_EXPORT ssize_t send(int fd, const void *buf, size_t n, int flags)
{
    note_stream(fd, buf, (ssize_t)n, 1);
    return syscall(SYS_sendto, fd, buf, n, flags, NULL, 0);
}

DUML_EXPORT ssize_t sendto(int fd, const void *buf, size_t n, int flags,
                           const struct sockaddr *addr, socklen_t alen)
{
    note_stream(fd, buf, (ssize_t)n, 1);
    return syscall(SYS_sendto, fd, buf, n, flags, addr, alen);
}

DUML_EXPORT ssize_t recv(int fd, void *buf, size_t n, int flags)
{
    ssize_t r = (ssize_t)syscall(SYS_recvfrom, fd, buf, n, flags, NULL, NULL);
    note_stream(fd, buf, r, 0);
    return r;
}

DUML_EXPORT int connect(int fd, const struct sockaddr *addr, socklen_t alen)
{
    int r = (int)syscall(SYS_connect, fd, addr, alen);
    if (r == 0 && addr && addr->sa_family == AF_UNIX &&
        g_openlog_lines < 100) {
        const struct sockaddr_un *u = (const struct sockaddr_un *)addr;
        char a[128], b2[32];
        size_t k = 0;
        size_t pn = (size_t)alen - 2;
        if (pn > sizeof u->sun_path) pn = sizeof u->sun_path;
        if (pn > sizeof a - 8) pn = sizeof a - 8;
        a[k++] = 'u';
        a[k++] = 'n';
        a[k++] = 'i';
        a[k++] = 'x';
        a[k++] = ' ';
        if (u->sun_path[0] == 0) {
            a[k++] = '@';
            for (size_t i = 1; i < pn && u->sun_path[i]; i++) a[k++] = u->sun_path[i];
        } else {
            for (size_t i = 0; i < pn && u->sun_path[i]; i++) a[k++] = u->sun_path[i];
        }
        a[k] = 0;
        b2[0] = 0;
        logline("connect: ", a);
        g_openlog_lines++;
        fd_mark(fd);
    }
    return r;
}

/* /dev/* opens are the other plausible transport (tty/driver nodes). */
DUML_EXPORT int open(const char *path, int flags, ...)
{
    uint64_t mode = 0;
    int r;
    if (flags & (O_CREAT | O_TMPFILE)) {
        __builtin_va_list ap;
        __builtin_va_start(ap, flags);
        mode = (uint64_t)__builtin_va_arg(ap, unsigned int);
        __builtin_va_end(ap);
    }
    r = (int)syscall(SYS_openat, AT_FDCWD, path, flags, mode);
    if (r >= 0 && path && path[0] == '/' && path[1] == 'd' &&
        path[2] == 'e' && path[3] == 'v' && path[4] == '/' &&
        g_openlog_lines < 100) {
        char a[160], b2[32];
        size_t k = 0;
        k = append_str(a, k, sizeof a, "open: ");
        k = append_str(a, k, sizeof a, path);
        a[k] = 0;
        b2[0] = 0;
        logline(a, b2);
        g_openlog_lines++;
    }
    return r;
}

/* ── odji-mod plumbing (no pthread — exit must not join anything) ──────── */

static int mod_init(void)
{
    logline("duml-probe: init", "");
    return 0;
}

static void mod_exit(void)
{
    logline("duml-probe: exit", "");
    if (g_logfd >= 0) { syscall(SYS_close, g_logfd); g_logfd = -1; }
}

static int mod_menu(const char *label, odji_menu_cb cb, void *user)
{
    (void)label; (void)cb; (void)user;
    logline("duml-probe: menu register requested (bridge not implemented)", "");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "duml-probe",
    .version = "0.2.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_menu,
};

DUML_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}
