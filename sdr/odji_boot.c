/*
 * odji_boot.c — Minimal zero-dependency AArch64 boot trigger for OpenDJI
 *               Permanent Analog Source on DJI Goggles 3 (e3t_zv902).
 *
 * Loaded once at boot by dji_sys (uid=0, u:r:dji_services:s0) via a single
 * unused DT_NEEDED slot in /vendor/lib64/gps.default.so.
 *
 * Safety invariants:
 *   - Built -nostdlib with raw AArch64 Linux syscalls (ZERO libc/Bionic calls,
 *     ZERO DT_NEEDED deps -> impossible to deadlock linker64/futex during dlopen).
 *   - Only activates when /proc/self/comm == "dji_sys".
 *   - Honors kill switch /data/local/tmp/odji/DISABLED (immediate no-op).
 *   - Runs at most ONCE per cold boot (compares /proc/sys/kernel/random/boot_id
 *     against /data/local/tmp/odji/.boot_id).
 *   - Double-forks + closes fds 3..1023 + detaches (setsid) so dji_sys gets
 *     ZERO zombie processes, ZERO leaked fds, and <0.5 ms delay.
 *
 * License: GPL-3.0-or-later (based on OpenDJI).
 */
#include <stdint.h>
#include <stddef.h>

#define SYS_mkdirat      34
#define SYS_faccessat    48
#define SYS_openat       56
#define SYS_close        57
#define SYS_read         63
#define SYS_write        64
#define SYS_exit_group   94
#define SYS_setsid      157
#define SYS_clone       220
#define SYS_execve      221
#define SYS_wait4       260

#define AT_FDCWD       (-100)
#define F_OK             0
#define O_RDONLY         0
#define O_WRONLY         1
#define O_RDWR           2
#define O_CREAT         0100
#define O_TRUNC        01000
#define SIGCHLD          17

static inline long sc6(long n, long a0, long a1, long a2, long a3, long a4, long a5)
{
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory", "cc");
    return x0;
}

static long read_small(const char *path, char *buf, long max_len)
{
    long fd = sc6(SYS_openat, AT_FDCWD, (long)path, O_RDONLY, 0, 0, 0);
    if (fd < 0) return -1;
    long n = sc6(SYS_read, fd, (long)buf, max_len - 1, 0, 0, 0);
    sc6(SYS_close, fd, 0, 0, 0, 0, 0);
    if (n < 0) return -1;
    buf[n] = '\0';
    return n;
}

static int eq_prefix(const char *s, const char *p)
{
    while (*p) {
        if (*s++ != *p++) return 0;
    }
    return 1;
}

static int eq_bytes(const char *a, const char *b, long n)
{
    for (long i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

__attribute__((constructor))
static void odji_boot_ctor(void)
{
    /* 1. Trigger ONLY inside dji_sys */
    char comm[32];
    if (read_small("/proc/self/comm", comm, sizeof(comm)) < 7) return;
    if (!eq_prefix(comm, "dji_sys")) return;
    if (comm[7] != '\0' && comm[7] != '\n') return;

    /* 2. Honor kill switch */
    if (sc6(SYS_faccessat, AT_FDCWD, (long)"/data/local/tmp/odji/DISABLED", F_OK, 0, 0, 0) == 0) {
        return;
    }

    /* 3. Verify boot script exists on /vendor/odji */
    const char *script = "/vendor/odji/odji_boot.sh";
    if (sc6(SYS_faccessat, AT_FDCWD, (long)script, F_OK, 0, 0, 0) != 0) {
        return;
    }

    /* 4. Once-per-boot guard via kernel boot_id UUID */
    char cur_bid[64];
    long cur_n = read_small("/proc/sys/kernel/random/boot_id", cur_bid, sizeof(cur_bid));
    if (cur_n < 16) return;

    sc6(SYS_mkdirat, AT_FDCWD, (long)"/data/local/tmp/odji", 0777, 0, 0, 0);

    const char *bid_path = "/data/local/tmp/odji/.boot_id";
    char prev_bid[64];
    long prev_n = read_small(bid_path, prev_bid, sizeof(prev_bid));
    if (prev_n == cur_n && eq_bytes(cur_bid, prev_bid, cur_n)) {
        return; /* Already triggered on this boot */
    }

    long wfd = sc6(SYS_openat, AT_FDCWD, (long)bid_path, O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0);
    if (wfd >= 0) {
        sc6(SYS_write, wfd, (long)cur_bid, cur_n, 0, 0, 0);
        sc6(SYS_close, wfd, 0, 0, 0, 0, 0);
    }

    /* 5. Double-fork so dji_sys gets zero zombies, zero leaked fds, and <0.5 ms latency */
    long p1 = sc6(SYS_clone, SIGCHLD, 0, 0, 0, 0, 0);
    if (p1 < 0) return;
    if (p1 == 0) {
        sc6(SYS_setsid, 0, 0, 0, 0, 0, 0);
        long p2 = sc6(SYS_clone, SIGCHLD, 0, 0, 0, 0, 0);
        if (p2 == 0) {
            /* Close inherited dji_sys fds and point stdio to /dev/null */
            for (long fd = 0; fd < 1024; fd++) {
                sc6(SYS_close, fd, 0, 0, 0, 0, 0);
            }
            sc6(SYS_openat, AT_FDCWD, (long)"/dev/null", O_RDWR, 0, 0, 0); /* fd 0 */
            sc6(SYS_openat, AT_FDCWD, (long)"/dev/null", O_RDWR, 0, 0, 0); /* fd 1 */
            sc6(SYS_openat, AT_FDCWD, (long)"/dev/null", O_RDWR, 0, 0, 0); /* fd 2 */

            const char *argv[3];
            argv[0] = "/system/bin/sh";
            argv[1] = script;
            argv[2] = NULL;
            const char *envp[3];
            envp[0] = "PATH=/system/bin:/system/xbin:/vendor/bin:/vendor/odji";
            envp[1] = "HOME=/";
            envp[2] = NULL;
            sc6(SYS_execve, (long)argv[0], (long)argv, (long)envp, 0, 0, 0);
            sc6(SYS_exit_group, 127, 0, 0, 0, 0, 0);
        }
        sc6(SYS_exit_group, 0, 0, 0, 0, 0, 0);
    }
    int st = 0;
    sc6(SYS_wait4, p1, (long)&st, 0, 0, 0, 0);
}
