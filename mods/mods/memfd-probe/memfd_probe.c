/*
 * mod_memfd_probe — syscall-only odji-mod for on-device verification of
 * T1b (memfd + dlopen / android_dlopen_ext), T4 (memfd SELinux label),
 * and T3(2) (userspace ELF64 loader via process:execmem on /data/dji payload).
 *
 * Original code (MIT). Zero stdio, pthread, dirent, or heap allocations
 * (bionic API 28 preload-safe; see mods/README.md).
 *
 * Env overrides:
 *   ODJI_PROBE_LOG      default /data/dji/odji_memfd_probe.log
 *   ODJI_PAYLOAD_PATH   default /data/dji/odji_payload.so
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/dlext.h>
#endif

#include "../../api.h"
#include "../../loader/elf_loader.h"

#define DEFAULT_PROBE_LOG    "/data/dji/odji_memfd_probe.log"
#define DEFAULT_PAYLOAD_PATH "/data/dji/odji_payload.so"

static int g_logfd = -1;
static odji_elf_image_t g_loaded_payload;
static int g_payload_loaded = 0;

/* ── Raw-fd formatting helpers (zero stdio) ────────────────────────────── */

static size_t app_str(char *buf, size_t n, size_t cap, const char *s)
{
    if (!s) s = "(null)";
    while (*s && n + 1 < cap) buf[n++] = *s++;
    return n;
}

static size_t app_i64(char *buf, size_t n, size_t cap, int64_t v)
{
    if (v < 0 && n + 1 < cap) {
        buf[n++] = '-';
        v = -v;
    }
    char tmp[24];
    int k = 0;
    do { tmp[k++] = (char)('0' + (v % 10)); v /= 10; } while (v && k < 22);
    while (k > 0 && n + 1 < cap) buf[n++] = tmp[--k];
    return n;
}

static void log_raw(const char *buf, size_t n)
{
    if (g_logfd >= 0 && n > 0)
        (void)syscall(SYS_write, g_logfd, buf, n);
}

static void log_kv(const char *key, const char *val)
{
    char line[512];
    size_t n = 0;
    n = app_str(line, n, sizeof(line), key);
    n = app_str(line, n, sizeof(line), "=");
    n = app_str(line, n, sizeof(line), val);
    if (n + 1 < sizeof(line)) line[n++] = '\n';
    log_raw(line, n);
}

static void log_kv_i64(const char *key, int64_t val)
{
    char line[256];
    size_t n = 0;
    n = app_str(line, n, sizeof(line), key);
    n = app_str(line, n, sizeof(line), "=");
    n = app_i64(line, n, sizeof(line), val);
    if (n + 1 < sizeof(line)) line[n++] = '\n';
    log_raw(line, n);
}

static void read_small_file(const char *path, char *out, size_t cap)
{
    out[0] = '\0';
    int fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return;
    ssize_t r = syscall(SYS_read, fd, out, cap - 1);
    syscall(SYS_close, fd);
    if (r > 0) {
        while (r > 0 && (out[r - 1] == '\n' || out[r - 1] == '\0')) r--;
        out[r] = '\0';
    }
}

static int copy_to_memfd(const char *src_path)
{
    int sfd = (int)syscall(SYS_openat, AT_FDCWD, src_path, O_RDONLY | O_CLOEXEC, 0);
    if (sfd < 0) return -1;

    int mfd = (int)syscall(SYS_memfd_create, "odji_probe", 0U);
    if (mfd < 0) {
        int e = errno;
        syscall(SYS_close, sfd);
        errno = e;
        return -1;
    }

    char buf[4096];
    for (;;) {
        ssize_t r = syscall(SYS_read, sfd, buf, sizeof(buf));
        if (r < 0) {
            int e = errno;
            syscall(SYS_close, sfd);
            syscall(SYS_close, mfd);
            errno = e;
            return -1;
        }
        if (r == 0) break;
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = syscall(SYS_write, mfd, buf + off, (size_t)(r - off));
            if (w <= 0) {
                int e = errno;
                syscall(SYS_close, sfd);
                syscall(SYS_close, mfd);
                errno = e;
                return -1;
            }
            off += w;
        }
    }
    syscall(SYS_close, sfd);
    (void)syscall(SYS_lseek, mfd, (off_t)0, SEEK_SET);
    return mfd;
}

static void run_probes(void)
{
    const char *logp = getenv("ODJI_PROBE_LOG");
    if (!logp || !*logp) logp = DEFAULT_PROBE_LOG;
    const char *payp = getenv("ODJI_PAYLOAD_PATH");
    if (!payp || !*payp) payp = DEFAULT_PAYLOAD_PATH;

    g_logfd = (int)syscall(SYS_openat, AT_FDCWD, logp,
                           O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (g_logfd < 0) return;

    log_kv("probe", "start");
    log_kv_i64("pid", (int64_t)syscall(SYS_getpid));

    char attr[128];
    read_small_file("/proc/self/attr/current", attr, sizeof(attr));
    log_kv("selinux_current", attr);
    log_kv("payload_path", payp);

    /* T4 + T1b: memfd label probe + dlopen("/proc/self/fd/N") */
    int mfd = copy_to_memfd(payp);
    if (mfd < 0) {
        log_kv_i64("T4_memfd_errno", errno);
    } else {
        char fdpath[64];
        size_t fn = 0;
        fn = app_str(fdpath, fn, sizeof(fdpath), "/proc/self/fd/");
        fn = app_i64(fdpath, fn, sizeof(fdpath), mfd);
        fdpath[fn] = '\0';

        char rlink[128];
        ssize_t rl = syscall(SYS_readlinkat, AT_FDCWD, fdpath, rlink, sizeof(rlink) - 1);
        rlink[rl > 0 ? rl : 0] = '\0';
        log_kv("T4_memfd_readlink", rl > 0 ? rlink : "(err)");

        char xattr[128];
        ssize_t xr = syscall(SYS_fgetxattr, mfd, "security.selinux", xattr, sizeof(xattr) - 1);
        if (xr > 0) {
            xattr[xr] = '\0';
            log_kv("T4_memfd_selinux", xattr);
        } else {
            log_kv_i64("T4_memfd_fgetxattr_errno", errno);
        }

        /* T1b part A: dlopen("/proc/self/fd/N") — expected EACCES/AVC in dji_services */
        void *h1 = dlopen(fdpath, RTLD_NOW | RTLD_LOCAL);
        if (h1) {
            log_kv("T1b_dlopen_proc_fd", "UNEXPECTED_OK");
            dlclose(h1);
        } else {
            log_kv("T1b_dlopen_proc_fd", dlerror());
        }

#ifdef __ANDROID__
        /* T1b part B: android_dlopen_ext(ANDROID_DLEXT_USE_LIBRARY_FD) */
        android_dlextinfo ext;
        ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
        ext.library_fd = mfd;
        void *h2 = android_dlopen_ext("odji_probe.so", RTLD_NOW | RTLD_LOCAL, &ext);
        if (h2) {
            log_kv("T1b_android_dlopen_ext", "UNEXPECTED_OK");
            dlclose(h2);
        } else {
            log_kv("T1b_android_dlopen_ext", dlerror());
        }
#endif
        syscall(SYS_close, mfd);
    }

    /* T3(2): userspace ELF64 loader via PROT_READ file map + anon execmem */
    odji_elf_err_t rc = odji_elf_load_file(payp, &g_loaded_payload);
    log_kv("T3_elf_load_rc", odji_elf_strerror(rc));
    if (rc != ODJI_ELF_OK) {
        log_kv("T3_elf_load_diag", g_loaded_payload.diag);
        log_kv_i64("T3_elf_load_errno", g_loaded_payload.last_errno);
    } else {
        g_payload_loaded = 1;
        typedef const odji_mod_t *(*entry_fn)(void);
        entry_fn entry = (entry_fn)odji_elf_sym(&g_loaded_payload, "odji_mod_entry");
        if (!entry) {
            log_kv("T3_entry", "MISSING");
        } else {
            const odji_mod_t *m = entry();
            log_kv("T3_mod_name", m && m->name ? m->name : "(null)");
            log_kv("T3_mod_version", m && m->version ? m->version : "(null)");
            log_kv_i64("T3_mod_api", m ? (int64_t)m->api_version : -1);
            if (m && m->api_version == ODJI_MOD_API_VERSION && m->init) {
                int irc = m->init();
                log_kv_i64("T3_mod_init_rc", irc);
            }
        }
    }

    log_kv("probe", "done");
    syscall(SYS_close, g_logfd);
    g_logfd = -1;
}

static int probe_init(void)
{
    run_probes();
    return 0;
}

static void probe_exit(void)
{
    if (g_payload_loaded) {
        odji_elf_unload(&g_loaded_payload);
        g_payload_loaded = 0;
    }
}

static const odji_mod_t g_probe_mod = {
    .name = "memfd-probe",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = probe_init,
    .exit = probe_exit,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &g_probe_mod;
}
