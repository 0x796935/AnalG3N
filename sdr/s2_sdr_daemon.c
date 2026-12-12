/*
 * s2_sdr_daemon.c — Freestanding aarch64 Sparrow2 Internal SDR Engine for DJI Goggles N3.
 *
 * Runs natively on N3 E3T Linux (ARM64 Cortex-A53, zero libc/libusb dependencies).
 * Bridges Sparrow2 USB 3.0 SuperSpeed (2ca3:1020 iface 10 / usb0bulk10, ep 0x0b/0x8b)
 * to the ODJI UI ecosystem:
 *   - /data/local/tmp/odji/menu.cmd       (native "ODJI" sidebar entry via mod_menu_inject)
 *   - /data/local/tmp/odji/analog.cmd     (mode/channel/scan/antenna/gain/capture from analog-menu)
 *   - /data/local/tmp/odji/analog.status  (atomic status: signal_db, scan_mask[88b], temp_c, frames, die)
 *   - /data/local/tmp/odji/scan-results.txt (per-channel live RF RSSI/peak table)
 *   - /data/local/tmp/odji/sdr-canvas.bin (640x360 ARGB live RF spectrum + waterfall + scanner + FM scope)
 *
 * Strictly receive-only on own hardware. Instant <100 ms DIGITAL <-> ANALOG switching
 * without rebooting Sparrow2 (toggles L1C BW 20/10 MHz + scan slots).
 *
 * Build:
 *   clang --target=aarch64-linux-gnu -mcpu=cortex-a53 -O2 -Wall -Wextra \
 *     -fno-stack-protector -nostdlib -nostdinc -fno-builtin -static \
 *     -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096 \
 *     -o s2_sdr_daemon s2_sdr_daemon.c
 */

typedef unsigned char      u8;
typedef signed char        s8;
typedef unsigned short     u16;
typedef short              s16;
typedef unsigned int       u32;
typedef int                s32;
typedef unsigned long long u64;
typedef long long          s64;
typedef unsigned long      size_t;
#define NULL ((void *)0)

#include "cvbs/cvbs.h"
#include "dvr_mjpeg.h"
#include "sdr_gain.h"
#include "../mods/mods/sdr-view/sdr_shm3.h"
#include "../mods/analg3n_version.h"

/* ---- Linux aarch64 syscall numbers ---- */
#define SYS_mkdirat       34
#define SYS_unlinkat      35
#define SYS_renameat      38
#define SYS_ftruncate     46
#define SYS_openat        56
#define SYS_close         57
#define SYS_getdents64    61
#define SYS_lseek         62
#define SYS_read          63
#define SYS_write         64
#define SYS_ppoll         73
#define SYS_ioctl         29
#define SYS_futex         98
#define SYS_nanosleep     101
#define SYS_clock_gettime 113
#define SYS_setpriority   140
#define SYS_sched_setscheduler 119
#define FUTEX_WAKE         1u
#define FUTEX_WAIT_PRIVATE 128u
#define FUTEX_WAKE_PRIVATE 129u
#define SYS_exit_group    94
#define SYS_munmap        215
#define SYS_clone         220
#define SYS_execve        221
#define SYS_mmap          222
#define CLONE_THREAD_FLAGS (0x00000100u | 0x00000200u | 0x00000400u | 0x00000800u | 0x00010000u)
#define SYS_wait4         260
#define SIGCHLD           17

#define PROT_READ         1
#define PROT_WRITE        2
#define MAP_SHARED        1

#define AT_FDCWD          (-100)
#define O_RDONLY          0
#define O_WRONLY          1
#define O_RDWR            2
#define O_CREAT           0100
#define O_EXCL            0200
#define O_TRUNC           01000
#define O_DIRECTORY       040000
#define SEEK_SET          0
#define SEEK_END          2
#define CLOCK_MONOTONIC   1

/* usbfs ioctls (verified ARM64 LP64 sizes: usbdevfs_urb = 56 B = 0x38) */
#define USBDEVFS_BULK             0xc0185502UL
#define USBDEVFS_SUBMITURB        0x8038550aUL
#define USBDEVFS_DISCARDURB       0x0000550bUL
#define USBDEVFS_REAPURB          0x4008550cUL
#define USBDEVFS_REAPURBNDELAY    0x4008550dUL
#define USBDEVFS_CLAIMINTERFACE   0x8004550fUL
#define USBDEVFS_RELEASEINTERFACE 0x80045510UL
#define USBDEVFS_URB_TYPE_BULK    3u

struct usbdevfs_bulktransfer {
    u32 ep;
    u32 len;
    u32 timeout;
    u32 _pad;
    void *data;
};

struct usbdevfs_urb {
    u8   type;
    u8   endpoint;
    s32  status;
    u32  flags;
    void *buffer;
    s32  buffer_length;
    s32  actual_length;
    s32  start_frame;
    u32  number_of_packets;
    s32  error_count;
    u32  signr;
    void *usercontext;
};
_Static_assert(sizeof(struct usbdevfs_urb) == 56, "usbdevfs_urb size mismatch");

struct timespec {
    s64 tv_sec;
    s64 tv_nsec;
};

struct pollfd {
    s32 fd;
    s16 events;
    s16 revents;
};
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010

struct linux_dirent64 {
    u64 d_ino;
    s64 d_off;
    u16 d_reclen;
    u8  d_type;
    char d_name[];
};

/* ---- ODJI Sparrow2 USB 3.0 protocol ---- */
#define VID_DJI          0x2ca3u
#define PID_SPARROW2     0x1020u
#define IFACE_BULK10     10u
#define EP_OUT           0x0bu
#define EP_IN            0x8bu

#define ODJI_MAGIC       0x494a444fu
#define CMD_PING         1u
#define CMD_R32          2u
#define CMD_W32          3u
#define CMD_READ_MEM     4u
#define CMD_IQ_CAPTURE   5u
#define CMD_TUNE_5G      9u
#define CMD_SET_BW       10u
#define CMD_SCAN_CH      11u
#define CMD_IQ_STREAM_I8     12u
#define CMD_IQ_FIELD_FM      15u
#define CMD_SET_RX_GAIN      16u
#define CP_CTRL_ADDR         0x611ff000u  /* Sparrow2 AP<->CP control block (s2_cp_offload.h) */
#define CP_READY_MAGIC       0x59445243u  /* 'CRDY' — Sparrow2 CP 624 MHz Cortex-M7 DSP active */

struct __attribute__((packed)) odji_req {
    u32 magic, cmd, a0, a1, a2, a3;
};
struct __attribute__((packed)) odji_rsp {
    u32 magic, cmd, status, len;
};

/* ---- IPC file paths (100% compatible with analog-menu v0.3.0 & menu-inject) ---- */
#define ODJI_DIR         "/data/local/tmp/odji"
#define PATH_ANALOG_ON   ODJI_DIR "/analog-on"
#define PATH_ANALOG_CMD  ODJI_DIR "/analog.cmd"
#define PATH_ANALOG_ST   ODJI_DIR "/analog.status"
#define PATH_ANALOG_TMP  ODJI_DIR "/analog.status.tmp"
#define PATH_MENU_CMD    ODJI_DIR "/menu.cmd"
#define PATH_SCAN_TXT    ODJI_DIR "/scan-results.txt"
#define PATH_ANALOG_CONF ODJI_DIR "/analog.conf"
#define PATH_RF_SWITCH   ODJI_DIR "/s2_rf_switch.sh"
#define PATH_RF_SWITCH_V "/vendor/odji/s2_rf_switch.sh"
#define PATH_CANVAS_BIN  "/tmp/odji-sdr-canvas.bin"
#define PATH_CANVAS_TMP  "/tmp/odji-sdr-canvas.bin.tmp"
#define PATH_SHM_BIN     "/tmp/odji-sdr-shm.bin"

/* Shared live canvas header (legacy fallback + analog_menu sentinel) */
#define SDR_CANVAS_MAGIC 0x5244534fu /* "OSDR" */
#define CANVAS_W         640u
#define CANVAS_H         360u

struct sdr_canvas_hdr {
    u32 magic;
    u32 w;
    u32 h;
    u32 seq;
    u32 mode;        /* 0=digital, 1=analog, 2=scanning */
    u32 freq_mhz;
    s32 signal_db;
    u32 ant_sel;     /* 0=AUTO, 1=ANT2, 2=ANT3, 3=RX0, 4=RX1 */
    u32 hsync_score; /* 0..100 analog video sync confidence */
    u32 reserved[7];
};

/* SHM v3 layout: ../mods/mods/sdr-view/sdr_shm3.h (native-resolution 3-slot ring + overlay band) */

/* ---- Syscall wrappers ---- */
static inline s64 sc6(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    register u64 x8 __asm__("x8") = nr;
    register u64 x0 __asm__("x0") = a0;
    register u64 x1 __asm__("x1") = a1;
    register u64 x2 __asm__("x2") = a2;
    register u64 x3 __asm__("x3") = a3;
    register u64 x4 __asm__("x4") = a4;
    register u64 x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return (s64)x0;
}

static s64 sys_open(const char *p, int f, int m) { return sc6(SYS_openat, (u64)AT_FDCWD, (u64)p, (u64)f, (u64)m, 0, 0); }
static s64 sys_close(int fd) { return sc6(SYS_close, (u64)fd, 0, 0, 0, 0, 0); }
static s64 sys_lseek(int fd, s64 off, int whence) { return sc6(SYS_lseek, (u64)fd, (u64)off, (u64)whence, 0, 0, 0); }
static s64 sys_read(int fd, void *b, size_t n) { return sc6(SYS_read, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
#include "sdr_command_reader.h"
static s64 sys_write(int fd, const void *b, size_t n) { return sc6(SYS_write, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_ioctl(int fd, u64 req, void *a) { return sc6(SYS_ioctl, (u64)fd, req, (u64)a, 0, 0, 0); }
static s64 sys_getdents64(int fd, void *b, size_t n) { return sc6(SYS_getdents64, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_rename(const char *o, const char *n) { return sc6(SYS_renameat, (u64)AT_FDCWD, (u64)o, (u64)AT_FDCWD, (u64)n, 0, 0); }
static s64 sys_unlink(const char *p) { return sc6(SYS_unlinkat, (u64)AT_FDCWD, (u64)p, 0, 0, 0, 0); }
static s64 sys_mkdir(const char *p, int m) { return sc6(SYS_mkdirat, (u64)AT_FDCWD, (u64)p, (u64)m, 0, 0, 0); }
static s64 sys_ftruncate(int fd, u64 len) { return sc6(SYS_ftruncate, (u64)fd, len, 0, 0, 0, 0); }
static void *sys_mmap(void *addr, size_t len, int prot, int flags, int fd, u64 off)
{
    s64 r = sc6(SYS_mmap, (u64)addr, (u64)len, (u64)prot, (u64)flags, (u64)fd, off);
    return (r < 0 && r > -4096) ? (void *)-1 : (void *)r;
}
static s64 sys_munmap(void *addr, size_t len) { return sc6(SYS_munmap, (u64)addr, (u64)len, 0, 0, 0, 0); }

static void sleep_ms(u32 ms)
{
    struct timespec ts;
    ts.tv_sec  = (s64)(ms / 1000u);
    ts.tv_nsec = (s64)((ms % 1000u) * 1000000u);
    sc6(SYS_nanosleep, (u64)&ts, 0, 0, 0, 0, 0);
}

static u64 now_us(void)
{
    struct timespec ts = {0, 0};
    sc6(SYS_clock_gettime, CLOCK_MONOTONIC, (u64)&ts, 0, 0, 0, 0);
    return (u64)ts.tv_sec * 1000000ULL + (u64)ts.tv_nsec / 1000ULL;
}

/* ---- Minimal freestanding string/format helpers ---- */
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == 0 && *b == 0; }
static int starts_with(const char *s, const char *p) { while (*p) { if (*s++ != *p++) return 0; } return 1; }
static int has_char(const char *s, char c) { while (*s) { if (*s++ == c) return 1; } return 0; }
static void scpy(char *d, const char *s) { while ((*d++ = *s++) != 0); }
static void scat(char *d, const char *s) { while (*d) d++; scpy(d, s); }
static void mset(void *d, u8 v, size_t n) { u8 *p = (u8 *)d; while (n--) *p++ = v; }

static void out_str(const char *s) { sys_write(1, s, slen(s)); }
static void err_str(const char *s) { sys_write(2, s, slen(s)); }

/* SCHED_FIFO for the deadline-bound threads (calling thread only). A nice value only biases
 * the CFS share, so a busy UI or kernel thread can still push a strip past its deadline
 * (skip -> dropped field -> one extra field of latency). These priorities stay below kernel
 * IRQ threads (50), and RT throttling still leaves CPU for everything else. If the call
 * fails, the nice value set before it still applies. */
static void set_rt_fifo(int prio)
{
    int p = prio;
    /* SCHED_RESET_ON_FORK: threads and the rf-switch shell spawned later start as normal
     * tasks; the demod threads raise themselves, the DVR encoder stays background. */
    sc6(SYS_sched_setscheduler, 0, 1u /* SCHED_FIFO */ | 0x40000000u /* SCHED_RESET_ON_FORK */,
        (u64)&p, 0, 0, 0);
}

static char *buf_str(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }
static char *buf_u64(char *p, u64 v)
{
    char t[24]; int i = 0;
    if (v == 0) { *p++ = '0'; *p = 0; return p; }
    while (v) { t[i++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (i--) *p++ = t[i];
    *p = 0;
    return p;
}
static char *buf_s64(char *p, s64 v) { if (v < 0) { *p++ = '-'; v = -v; } return buf_u64(p, (u64)v); }
static char *buf_hex16(char *p, u32 v)
{
    static const char H[] = "0123456789abcdef";
    for (int i = 3; i >= 0; i--) *p++ = H[(v >> (i * 4)) & 0xf];
    *p = 0;
    return p;
}

static u32 parse_hex(const char *s)
{
    u32 v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s) {
        char c = *s++; u32 d;
        if (c >= '0' && c <= '9') d = (u32)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (u32)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (u32)(c - 'A' + 10);
        else break;
        v = (v << 4) | d;
    }
    return v;
}

static s32 parse_dec(const char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return (s32)parse_hex(s);
    s32 v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

static u32 isqrt32(u32 x)
{
    u32 r = 0u, bit = 1u << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

/* Approximate 20*log10(x) in dB for x >= 1 using 6.02 dB/bit + linear mantissa interpolation */
static s32 approx_20log10(u32 x)
{
    if (x <= 1u) return 0;
    u32 bit = 0;
    u32 t = x;
    while (t > 1u) { t >>= 1; bit++; }
    /* frac in [0, 1024): (x - (1<<bit)) / (1<<bit) */
    u32 base = 1u << bit;
    u32 frac = (bit >= 10u) ? ((x - base) >> (bit - 10u)) : ((x - base) << (10u - bit));
    /* 20*log10(2) = 6.0206 dB; scaled x10 -> 60.2 */
    u32 db_x10 = bit * 60u + (frac * 60u) / 1024u;
    return (s32)(db_x10 / 10u);
}

/* ---- Standard 11x8 FPV Band Table (exact match with mods/mods/analog-menu/analog_menu.c) ---- */
static const char *const BAND_NAMES[11] = {
    "A", "B", "E", "F", "R", "L", "D", "U", "O", "H", "X"
};

static const u16 BAND_FREQ[11][8] = {
    {5865,5845,5825,5805,5785,5765,5745,5725}, /* 0: A (Boscam A) */
    {5733,5752,5771,5790,5809,5828,5847,5866}, /* 1: B (Boscam B) */
    {5705,5685,5665,5645,5885,5905,5925,5945}, /* 2: E (Boscam E) */
    {5740,5760,5780,5800,5820,5840,5860,5880}, /* 3: F (Fatshark) */
    {5658,5695,5732,5769,5806,5843,5880,5917}, /* 4: R (Raceband) */
    {5333,5373,5413,5453,5493,5533,5573,5613}, /* 5: L (Lowband)  */
    {5362,5399,5436,5473,5510,5547,5584,5621}, /* 6: D */
    {5325,5348,5371,5394,5417,5440,5463,5486}, /* 7: U */
    {5474,5492,5510,5528,5546,5564,5582,5600}, /* 8: O */
    {5653,5703,5753,5803,5853,5903,5953,6003}, /* 9: H */
    {4990,5020,5050,5080,5110,5140,5170,5200}  /* 10: X */
};

/* Map frequency MHz -> Sparrow2 NF channel (returns 0 if outside calibrated N3 5 GHz ranges) */
static u32 mhz_to_nf(u32 mhz)
{
    if (mhz >= 5130u && mhz <= 5249u) return 2064u + (mhz - 5130u); /* Band 1: 0x0810..0x0887 */
    if (mhz >= 5470u && mhz <= 5969u) return 2284u + (mhz - 5470u); /* Expanded Band 4: 0x08ec..0x0adf */
    return 0u;
}

/* ---- USB 3.0 usbfs transport to 2ca3:1020 iface 10 ---- */
static int read_sys_str(const char *path, char *buf, size_t max)
{
    s64 fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    s64 n = sys_read((int)fd, buf, max - 1);
    sys_close((int)fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    return 0;
}

static void fmt_3dec(char *dst, u32 v)
{
    dst[0] = (char)('0' + (v / 100u) % 10u);
    dst[1] = (char)('0' + (v / 10u) % 10u);
    dst[2] = (char)('0' + v % 10u);
    dst[3] = 0;
}

static int open_sparrow2_bulk10(void)
{
    s64 dfd = sys_open("/sys/bus/usb/devices", O_RDONLY | O_DIRECTORY, 0);
    if (dfd < 0) return -1;
    static u8 dbuf[8192];
    char devpath[64]; devpath[0] = 0;
    for (;;) {
        s64 n = sys_getdents64((int)dfd, dbuf, sizeof(dbuf));
        if (n <= 0) break;
        s64 pos = 0;
        while (pos < n) {
            struct linux_dirent64 *de = (struct linux_dirent64 *)(dbuf + pos);
            pos += de->d_reclen;
            const char *name = de->d_name;
            if (name[0] == '.' || has_char(name, ':')) continue;
            char p[160], tmp[32];
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idVendor");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0 || parse_hex(tmp) != VID_DJI) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idProduct");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0 || parse_hex(tmp) != PID_SPARROW2) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/busnum");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0) continue;
            u32 bus = (u32)parse_dec(tmp);
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/devnum");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0) continue;
            u32 dev = (u32)parse_dec(tmp);
            char b3[4], d3[4]; fmt_3dec(b3, bus); fmt_3dec(d3, dev);
            scpy(devpath, "/dev/bus/usb/"); scat(devpath, b3); scat(devpath, "/"); scat(devpath, d3);
            break;
        }
        if (devpath[0]) break;
    }
    sys_close((int)dfd);
    if (!devpath[0]) return -1;
    s64 fd = sys_open(devpath, O_RDWR, 0);
    if (fd < 0) return -1;
    u32 iface = IFACE_BULK10;
    if (sys_ioctl((int)fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) {
        sys_close((int)fd);
        return -1;
    }
    return (int)fd;
}

/* Epoch pipelining (latency): the next CMD_IQ_FIELD_FM request is queued as an async OUT URB
 * while the tail of the current epoch is still arriving, so the M7 starts the next epoch as
 * soon as it finishes this one instead of waiting for the host's turnaround (command files,
 * AGC, request/response). With warm DMA every host-side gap turned into M7 backlog: latency
 * that only drained as fast as the M7 out-ran real time, else ended in a 6 ms snap.
 * Rule: anything else that talks to the M7 first consumes the queued epoch (s2_cmd does). */
static struct usbdevfs_urb g_spec_urb;
static struct odji_req     g_spec_req;
static int g_spec_pending  = 0; /* request queued at the M7; its header + data not read yet */
static int g_spec_urb_live = 0; /* OUT URB submitted, not reaped yet */
static int g_spec_disabled = 0; /* set if a queued request never reached the M7 */
static int g_spec_sent_ok  = 0; /* the queued request's OUT transfer completed in full */
#define SPEC_HDR_TMO_MS 500u     /* a queued epoch's header normally follows within a few ms */

/* Returns 1 if `u` is the pipelined OUT URB (accounted for here, not an IN packet). */
static int spec_urb_reaped(struct usbdevfs_urb *u)
{
    if (u != &g_spec_urb) return 0;
    g_spec_urb_live = 0;
    g_spec_sent_ok  = (u->status == 0 && u->actual_length == (s32)sizeof(g_spec_req));
    if (!g_spec_sent_ok) g_spec_pending = 0; /* never reached the M7 */
    return 1;
}

static int req_eq(const struct odji_req *a, const struct odji_req *b)
{
    return a->magic == b->magic && a->cmd == b->cmd && a->a0 == b->a0 &&
           a->a1 == b->a1 && a->a2 == b->a2 && a->a3 == b->a3;
}

static int spec_consume(int fd, u32 tmo);
static void spec_discard(int fd);
static void spec_reap_out(int fd);

static volatile u32 g_cp_ready = 0u;  /* 1 = Sparrow2 CP 624 MHz DSP offload active (15.36 MSPS!) */

static void close_sparrow2_bulk10(int fd)
{
    /* A queued request the M7 already accepted would run a full epoch nobody reads and
     * leave its header/data in the IN FIFO for whoever opens the device next: read it. */
    if (fd >= 0 && g_spec_pending) {
        spec_reap_out(fd);                        /* cancel it if the M7 has not taken it */
        if (g_spec_sent_ok) spec_discard(fd);
    }
    g_spec_pending  = 0;
    g_spec_urb_live = 0; /* closing the fd kills any in-flight URB */
    __atomic_store_n(&g_cp_ready, 0u, __ATOMIC_RELEASE);
    if (fd < 0) return;
    u32 iface = IFACE_BULK10;
    sys_ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    sys_close(fd);
}

static s64 bulk_xfer(int fd, u32 ep, void *buf, u32 len, u32 timeout_ms)
{
    struct usbdevfs_bulktransfer bt = { ep, len, timeout_ms, 0, buf };
    return sys_ioctl(fd, USBDEVFS_BULK, &bt);
}

#define ASYNC_URB_N   32u
#define ASYNC_URB_LEN 3072u /* >2048 B to absorb Sparrow2's 2 KiB+ZLP bulk IN packets, exact 3x1024 B SS MPS */
static struct usbdevfs_urb g_async_urbs[ASYNC_URB_N];
static u8                  g_async_buf[ASYNC_URB_N][ASYNC_URB_LEN];

static int bulk_read_exact(int fd, u8 *dst, u32 total, u32 timeout_ms)
{
    u32 got = 0u;

    /* Pipelined async URB bulk IN for full-field payloads (>= 32 KiB, 2 KiB-aligned):
     * Sparrow2 G3's usbd_bulk sends 2048 B + ZLP transfers; probing the first packet
     * detects 2048 B framing and queues 16 x 3 KiB async URBs (~28 MB/s vs ~16 MB/s sync!). */
    if (total >= 32768u && (total & 2047u) == 0u) {
        s64 n0 = bulk_xfer(fd, EP_IN, dst, 65536u, timeout_ms);
        if (n0 < 0) return -1;
        got = (u32)n0;
        if (got >= total) return 0;

        if (n0 == 2048) {
            u32 rem_pkts = (total - got) >> 11;
            u32 pkts_sub = 0u, queued = 0u;
            int ok = 1;
            for (u32 i = 0u; i < ASYNC_URB_N && pkts_sub < rem_pkts; i++) {
                mset(&g_async_urbs[i], 0, sizeof(g_async_urbs[i]));
                g_async_urbs[i].type          = USBDEVFS_URB_TYPE_BULK;
                g_async_urbs[i].endpoint      = EP_IN;
                g_async_urbs[i].buffer        = g_async_buf[i];
                g_async_urbs[i].buffer_length = (s32)ASYNC_URB_LEN;
                if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_async_urbs[i]) < 0) {
                    ok = 0;
                    break;
                }
                pkts_sub++;
                queued++;
            }
            int stop_sub = !ok;
            while (queued > 0u) {
                struct usbdevfs_urb *reaped = NULL;
                s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped);
                if (rr == -11) { /* EAGAIN: wait for next URB completion with timeout */
                    struct pollfd pfd = { fd, POLLOUT, 0 };
                    struct timespec ts = { (s64)(timeout_ms / 1000u), (s64)((timeout_ms % 1000u) * 1000000u) };
                    s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
                    if (pr == -4) continue; /* EINTR */
                    if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) { ok = 0; break; }
                    continue;
                }
                if (rr < 0 || !reaped) { ok = 0; break; }
                if (spec_urb_reaped(reaped)) continue;
                queued--;
                if (reaped->status < 0) { ok = 0; break; }
                u32 alen = (u32)reaped->actual_length;
                if (alen > total - got) alen = total - got;
                if (alen > 0u) {
                    const u8 *s = (const u8 *)reaped->buffer;
                    u8 *d = dst + got;
                    /* 64-bit word copy (dst+got & g_async_buf are 8-byte aligned for 2048 B packets) */
                    u32 k = 0u;
                    for (; k + 8u <= alen; k += 8u) *(u64 *)(d + k) = *(const u64 *)(s + k);
                    for (; k < alen; k++) d[k] = s[k];
                    got += alen;
                }
                if (alen != 2048u) stop_sub = 1;
                if (!stop_sub && pkts_sub < rem_pkts) {
                    reaped->status        = 0;
                    reaped->actual_length = 0;
                    reaped->buffer_length = (s32)ASYNC_URB_LEN;
                    if (sys_ioctl(fd, USBDEVFS_SUBMITURB, reaped) < 0) {
                        stop_sub = 1;
                    } else {
                        pkts_sub++;
                        queued++;
                    }
                }
            }
            if (queued > 0u) {
                for (u32 i = 0u; i < ASYNC_URB_N; i++) sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_async_urbs[i]);
                while (queued > 0u) {
                    struct usbdevfs_urb *reaped = NULL;
                    if (sys_ioctl(fd, USBDEVFS_REAPURB, &reaped) < 0) break;
                    if (spec_urb_reaped(reaped)) continue;
                    queued--;
                }
            }
            if (!ok) return -1;
            if (got == total) return 0;
        }
    }

    while (got < total) {
        u32 rem = total - got;
        u32 chunk = rem > 65536u ? 65536u : rem;
        s64 n = bulk_xfer(fd, EP_IN, dst + got, chunk, timeout_ms);
        if (n < 0) return -1;
        if (n == 0) continue;
        got += (u32)n;
    }
    return 0;
}

static int s2_cmd(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                  struct odji_rsp *rsp, void *payload, u32 max_len, u32 tmo)
{
    if (g_spec_pending && spec_consume(fd, tmo) != 0) return -1;
    struct odji_req req = { ODJI_MAGIC, cmd, a0, a1, a2, a3 };
    if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) != (s64)sizeof(req)) return -1;
    if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0) return -1;
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != cmd) return -1;
    if (rsp->len > 0) {
        if (!payload || rsp->len > max_len) return -1;
        if (bulk_read_exact(fd, (u8 *)payload, rsp->len, tmo) != 0) return -1;
    }
    return 0;
}

/* Force a clean L1C 20 MHz (bw=5) -> 10 MHz (bw=4) RXDFE DMA clock transition.
 * Eliminates G3 0x0c dual-antenna DMA getting stuck in 16 B/sample (dup=1) half-updated
 * beats when stock L1C was sitting on bw=4 slot 0 or 2.4 GHz slot 1. Call AFTER CMD_TUNE_5G
 * (so cur_nf is valid 5 GHz and set_bw_code() executes real L1C slot transitions on G3). */
static void set_bw4_clean(int fd)
{
    struct odji_rsp rsp;
    u32 rb = 0;
    s2_cmd(fd, CMD_SET_BW, 5u, 0, 0, 0, &rsp, &rb, 4u, 3000);
    s2_cmd(fd, CMD_SET_BW, 4u, 0, 0, 0, &rsp, &rb, 4u, 3000);
}

/* ---- Read E3T CPU/SoC temperature in Celsius ---- */
static s32 read_soc_temp_c(void)
{
    char tmp[32];
    if (read_sys_str("/sys/class/thermal/thermal_zone0/temp", tmp, sizeof(tmp)) == 0) {
        s32 v = parse_dec(tmp);
        if (v > 1000) v /= 1000;
        if (v >= 0 && v <= 125) return v;
    }
    return 42;
}

/* ---- Atomic file writer ---- */
static int write_file_atomic(const char *tmp_path, const char *final_path, const void *buf, size_t len)
{
    s64 fd = sys_open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t off = 0;
    const u8 *p = (const u8 *)buf;
    while (off < len) {
        s64 n = sys_write((int)fd, p + off, len - off);
        if (n <= 0) { sys_close((int)fd); return -1; }
        off += (size_t)n;
    }
    sys_close((int)fd);
    sys_rename(tmp_path, final_path);
    return 0;
}

/* ---- Fixed-point 256-point Radix-2 FFT + FM Discriminator ---- */
/* Q15 sin table for angles 0..64 (0..pi/2), generated with round(32767*sin(k*pi/128)) */
static const s16 SIN_Q15[65] = {
        0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
     6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767
};

static s16 lut_sin(u32 idx256)
{
    idx256 &= 255u;
    if (idx256 <= 64u)  return SIN_Q15[idx256];
    if (idx256 <= 128u) return SIN_Q15[128u - idx256];
    if (idx256 <= 192u) return (s16)(-SIN_Q15[idx256 - 128u]);
    return (s16)(-SIN_Q15[256u - idx256]);
}
static s16 lut_cos(u32 idx256) { return lut_sin(idx256 + 64u); }

static void fft256(s32 *re, s32 *im)
{
    /* Bit-reversal permutation */
    for (u32 i = 1u, j = 0u; i < 256u; i++) {
        u32 bit = 128u;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            s32 tr = re[i]; re[i] = re[j]; re[j] = tr;
            s32 ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    /* Radix-2 DIT stages */
    for (u32 len = 2u; len <= 256u; len <<= 1) {
        u32 half = len >> 1;
        u32 step = 256u / len;
        for (u32 i = 0u; i < 256u; i += len) {
            u32 ang = 0u;
            for (u32 j = 0u; j < half; j++) {
                s32 wr = lut_cos(ang);
                s32 wi = -lut_sin(ang);
                u32 u = i + j, v = u + half;
                s32 tr = (s32)(((s64)re[v] * wr - (s64)im[v] * wi) >> 15);
                s32 ti = (s32)(((s64)re[v] * wi + (s64)im[v] * wr) >> 15);
                re[v] = (re[u] - tr) >> 1;
                im[v] = (im[u] - ti) >> 1;
                re[u] = (re[u] + tr) >> 1;
                im[u] = (im[u] + ti) >> 1;
                ang += step;
            }
        }
    }
}

/* Fast integer FM phase discriminator: returns instantaneous freq in [-127, +127] */
static inline s32 fast_fm_discrim(s32 i0, s32 q0, s32 i1, s32 q1)
{
    /* z1 * conj(z0) = (i1*i0 + q1*q0) + j*(q1*i0 - i1*q0) */
    s32 dot   = i1 * i0 + q1 * q0;
    s32 cross = q1 * i0 - i1 * q0;
    s32 ad = dot < 0 ? -dot : dot;
    s32 ac = cross < 0 ? -cross : cross;
    s32 denom = ad + ac + 1;
    /* Octant-approximate atan2 scaled to [-127, +127] */
    s32 r;
    if (dot >= 0) {
        r = (cross * 64) / denom;
    } else {
        s32 sgn = (cross >= 0) ? 1 : -1;
        r = sgn * (127 - (ad * 64) / denom);
    }
    return r;
}

/* ---- Global daemon & DSP state (static BSS) ---- */
#define ANALOG_IQ_BYTES  0x00140000u  /* 1,310,720 B (uncontested G3 SHARERAM max) */
static u8  g_iq_buf[ANALOG_IQ_BYTES]; /* I/Q or int8 FM baseband receive buffer */
/* the composite decoder (sdr/cvbs), static storage: the daemon has no allocator */
static u8  g_cvbs_mem[CVBS_STATE_BYTES] __attribute__((aligned(64)));
#define g_cv ((cvbs_t *)g_cvbs_mem)
static int g_cv_inited;
static u32 g_cv_fs;
static int g_sat_pct = 60;            /* analog.cmd set-sat: colour saturation, % of the standard level */
static int g_fp16_on = 1;             /* analog.cmd set-fp16 0|1: half-precision decode where the CPU has it (A/B) */
static int g_preset = 1;              /* 0 QUALITY (ARGB fields), 1 HYBRID (YUV fields, grain filter, default),
                                         2 FAST (HYBRID decode; sdr-view races the panel beam: SHM3_PRESENT_RACE) */
static int preset_parse(const char *v)
{
    if (starts_with(v, "fast")) return 2;
    if (starts_with(v, "hybrid")) return 1;
    s32 n = parse_dec(v);
    return n == 1 || n == 2 ? n : 0;
}
static u32 present_mode_now(void) { return g_preset == 2 ? SHM3_PRESENT_RACE : SHM3_PRESENT_FIELD; }
static int g_tnr_on = 1;              /* temporal filter: QUALITY luma TNR / HYBRID grain filter */
static int g_ntsc_vflip = 1;          /* analog.cmd set-ntsc-vflip: NTSC V axis sign, 1 = SMPTE 170M */
static int g_aspect_16_9  = 0;        /* 0 = 4:3 native FPV (480x360), 1 = 16:9 widescreen (640x360) */
static volatile int g_show_banner = 0; /* 0 = hide top debug bar (default), 1 = show top 16 px OSD bar */
static volatile int g_hud_side    = 1; /* 0 = OFF, 1 = RIGHT (default), 2 = LEFT */
static volatile int g_hud_layout  = 0; /* 0 = ORIGINAL G3 BAR (default), 1 = SIDE MIDDLE (4:3) */
static volatile int g_hud_font    = 0; /* 0 = DJI ITALIC, 1 = CLEAN SANS, 2 = TACTICAL, 3 = RETRO PIXEL */
static volatile int g_hud_size    = 1; /* 0 = SMALL, 1 = MEDIUM (default), 2 = LARGE, 3 = XLARGE */
static volatile int g_hud_color   = 0; /* 0 = AUTO SIGNAL, 1..7 = fixed color palette */
static int g_invert_fm    = 0;        /* 0 = standard FPV FM polarity, 1 = inverted */
static int g_std_override = 0;        /* 0 = AUTO, 1 = NTSC, 2 = PAL */
static volatile int g_video_mode  = 0; /* 0 = COLOR, 1 = B/W long range (7.68 MSPS); v9 RAW CLR (2) maps to 0 */
static volatile int g_deinterlace = 0; /* 0 = BOB (Fast), 1 = ELA (Sharp), 2 = WEAVE (Detail), 3 = ADAPTIVE (Auto) */
static int g_rf_hooked    = 0;        /* 0 = stock O4 digital, 1 = volatile analog RX hook active */
static u32 g_nf_override  = 0;        /* optional explicit NF hex override */
static u32 g_psd_db[256];             /* latest 256-bin FFT PSD (0..100 dB) */
static u32 g_psd_peak[256];       /* peak-hold PSD */
static u8  g_waterfall[120][256]; /* 120-row scrolling waterfall */
static u32 g_wf_row;
static s8  g_fm_scope[512];       /* demodulated FM baseband waveform preview */
static u32 g_scan_rms[11][8];     /* x100 RMS from last channel scan */
static s32 g_scan_db[11][8];      /* estimated dBm from last channel scan */
static u8  g_scan_hit[11][8];     /* 1 = active carrier above noise floor */
static char g_scan_mask_hex[24] = "0000000000000000000000";

static struct {
    struct sdr_canvas_hdr hdr;
    u32 pixels[CANVAS_W * CANVAS_H];
} g_canvas;

static sdr_shm3_t *g_shm = NULL;
static u32 g_shm_gen = 0u;           /* field id written into slot.gen (never 0) */
static volatile s32 g_scale_native = 0; /* 0 = FULL 1080 (smooth NEON 2.25x), 1 = NATIVE 2X (NTSC 1280x960 crisp) */
static u32 g_field_seq = 0u;         /* strip-path field counter: staged SHM rows belong to one field */
static int g_on_time_ref = 0;        /* committed field ended on natural schedule */

static int shm_ensure_mapped(void)
{
    if (g_shm) return 0;
    s64 fd = sys_open(PATH_SHM_BIN, O_RDWR | O_CREAT, 0666);
    if (fd < 0) return -1;
    if (sys_ftruncate((int)fd, sizeof(sdr_shm3_t)) < 0) {
        sys_close((int)fd);
        return -1;
    }
    void *m = sys_mmap(NULL, sizeof(sdr_shm3_t), PROT_READ | PROT_WRITE, MAP_SHARED, (int)fd, 0);
    sys_close((int)fd);
    if (m == (void *)-1 || !m) return -1;
    g_shm = (sdr_shm3_t *)m;
    __atomic_store_n(&g_shm->magic, 0u, __ATOMIC_RELEASE); /* readers ignore until fully set up */
    g_shm->version      = SDR_SHM3_VERSION;
    g_shm->hdr_size     = (u32)__builtin_offsetof(sdr_shm3_t, ovl);
    g_shm->nslots       = SHM3_NSLOTS;
    g_shm->max_w        = SHM3_MAX_W;
    g_shm->max_h        = SHM3_MAX_H;
    g_shm->ovl_w        = SHM3_OVL_W;
    g_shm->ovl_h        = SHM3_OVL_H;
    g_shm->mode         = 1u;
    g_shm->flags        = g_aspect_16_9 ? 0u : 1u;
    g_shm->present_mode = present_mode_now();
    g_shm->scaler_mode  = __atomic_load_n(&g_scale_native, __ATOMIC_RELAXED) ? SHM3_SCALER_NATIVE2X
                                                                             : SHM3_SCALER_SMOOTH;
    g_shm->active_slot  = 0u;
    g_shm->build_slot   = 1u;
    for (u32 i = 0u; i < SHM3_NSLOTS; i++) {
        g_shm->slot[i].gen = 0u;
        g_shm->slot[i].rows_ready = 0u;
        g_shm->slot[i].h = 0u;
    }
    for (u32 i = 0u; i < SHM3_OVL_W * SHM3_OVL_H; i++) g_shm->ovl[i] = 0u;
    __atomic_store_n(&g_shm->magic, SDR_SHM3_MAGIC, __ATOMIC_RELEASE);
    /* Tiny 64-byte sentinel for analog_menu's am_live_analog_active() & switch-aircraft check */
    struct sdr_canvas_hdr sentinel;
    mset(&sentinel, 0, sizeof(sentinel));
    sentinel.magic = SDR_CANVAS_MAGIC;
    sentinel.w     = CANVAS_W;
    sentinel.h     = CANVAS_H;
    sentinel.mode  = 1u;
    write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &sentinel, sizeof(sentinel));
    return 0;
}

static void shm_wake(void)
{
    u32 ps = __atomic_load_n(&g_shm->pub_seq, __ATOMIC_RELAXED) + 1u;
    if (ps == 0u) ps = 1u;
    __atomic_store_n(&g_shm->pub_seq, ps, __ATOMIC_RELEASE);
    /* Cross-process FUTEX_WAKE (not _PRIVATE!) wakes mod_sdr_view in < 30 us */
    sc6(SYS_futex, (u64)&g_shm->pub_seq, (u64)FUTEX_WAKE, 4u, 0, 0, 0);
}

static void shm_close_digital(void)
{
    if (g_shm) {
        g_shm->mode = 0u;
        __atomic_store_n(&g_shm->commit_seq, g_shm->commit_seq + 1u, __ATOMIC_RELEASE);
        shm_wake();
        sys_munmap(g_shm, sizeof(sdr_shm3_t));
        g_shm = NULL;
    }
    sys_unlink(PATH_SHM_BIN);
    sys_unlink(PATH_CANVAS_BIN);
}

/* Start a new frame in the build slot (two commits old): zero gen while geometry changes so a
 * reader never pairs a new gen with old dimensions/format, then publish the new gen. */
static u32 shm3_begin(u32 w, u32 h, u32 frame_h, u32 fmt)
{
    u32 s = sdr_shm3_next_slot(__atomic_load_n(&g_shm->active_slot, __ATOMIC_RELAXED));
    sdr_shm3_slot_t *sl = &g_shm->slot[s];
    if (++g_shm_gen == 0u) g_shm_gen = 1u;
    __atomic_store_n(&sl->gen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&sl->rows_ready, 0u, __ATOMIC_RELAXED);
    __asm__ volatile("dmb ish" ::: "memory");
    sl->w        = w;
    sl->h        = h;
    sl->stride   = SHM3_MAX_W;
    sl->frame_h  = frame_h;
    sl->fmt      = fmt;
    g_shm->present_mode = present_mode_now();     /* the racer decides per field, before any row is staged */
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(&sl->gen, g_shm_gen, __ATOMIC_RELEASE);
    __atomic_store_n(&g_shm->build_slot, s, __ATOMIC_RELEASE);
    return s;
}

/* Publish stored rows [0..rows) of the build slot as final so sdr-view can pre-scale to back buffer. */
static void shm3_stage(u32 s, u32 rows)
{
    sdr_shm3_slot_t *sl = &g_shm->slot[s];
    sl->ts_us = now_us();
    __atomic_store_n(&sl->rows_ready, rows, __ATOMIC_RELEASE);
    shm_wake();
}

static void shm3_commit(u32 s, u32 mode, u32 freq_mhz, s32 sig_db, u32 ant_sel,
                        u32 hsync_score, u32 flags, u32 hud_meta)
{
    sdr_shm3_slot_t *sl = &g_shm->slot[s];
    u64 t = now_us();
    sl->ts_us = t;
    g_shm->mode         = mode;
    g_shm->freq_mhz     = freq_mhz;
    g_shm->signal_db    = sig_db;
    g_shm->ant_sel      = ant_sel;
    g_shm->hsync_score  = hsync_score;
    g_shm->flags        = flags;
    g_shm->hud_meta     = hud_meta;
    g_shm->present_mode = present_mode_now();
    g_shm->scaler_mode  = __atomic_load_n(&g_scale_native, __ATOMIC_RELAXED) ? SHM3_SCALER_NATIVE2X
                                                                             : SHM3_SCALER_SMOOTH;
    g_shm->frame_ts_us  = t;
    __atomic_store_n(&sl->rows_ready, sl->h, __ATOMIC_RELEASE);
    __atomic_store_n(&g_shm->active_slot, s, __ATOMIC_RELEASE);
    __atomic_store_n(&g_shm->commit_seq, g_shm->commit_seq + 1u, __ATOMIC_RELEASE);
    shm_wake();
}

/* 640x360 UI screens (scan card): exact legacy 3x path on the presenter. */
static u32 *shm_acquire_draw_buf(u32 *out_slot)
{
    if (shm_ensure_mapped() == 0 && g_shm) {
        u32 s = shm3_begin(SHM3_UI_W, SHM3_UI_H, SHM3_UI_H, SHM3_FMT_UI | SHM3_FMT_NEAREST);
        if (out_slot) *out_slot = s;
        return g_shm->pixels[s];
    }
    if (out_slot) *out_slot = 0xffffffffu;
    return g_canvas.pixels;
}

static void shm_commit_draw_buf(u32 slot, u32 mode, u32 freq_mhz, s32 sig_db,
                                u32 ant_sel, u32 hsync_score, u32 seq)
{
    if (g_shm && slot < SHM3_NSLOTS) {
        for (u32 i = 0u; i < SHM3_OVL_W * SHM3_OVL_H; i++) g_shm->ovl[i] = 0u;
        shm3_commit(slot, mode, freq_mhz, sig_db, ant_sel, hsync_score, 0u, 0u);
        return;
    }
    g_canvas.hdr.magic       = SDR_CANVAS_MAGIC;
    g_canvas.hdr.w           = CANVAS_W;
    g_canvas.hdr.h           = CANVAS_H;
    g_canvas.hdr.seq         = seq;
    g_canvas.hdr.mode        = mode;
    g_canvas.hdr.freq_mhz    = freq_mhz;
    g_canvas.hdr.signal_db   = sig_db;
    g_canvas.hdr.ant_sel     = ant_sel;
    g_canvas.hdr.hsync_score = hsync_score;
    write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &g_canvas, sizeof(g_canvas));
}

/* Tiny 5x7 ASCII bitmap font (mixed-case + digits + symbols) for canvas HUD */
static u8 font5x7_row(char c, int r)
{
    static const u8 DIG[10][7] = {
        {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e},
        {0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}, {0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e},
        {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e},
        {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, {0x1f,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}
    };
    static const u8 LET[26][7] = {
        {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e},
        {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c},
        {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, {0x11,0x11,0x11,0x1f,0x11,0x11,0x11},
        {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0c},
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1f},
        {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, {0x11,0x19,0x15,0x13,0x11,0x11,0x11},
        {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11},
        {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, {0x1f,0x04,0x04,0x04,0x04,0x04,0x04},
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x11,0x11,0x11,0x11,0x11,0x0a,0x04},
        {0x11,0x11,0x11,0x15,0x15,0x1b,0x11}, {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11},
        {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}
    };
    static const u8 LOW[26][7] = {
        {0x00,0x00,0x0e,0x01,0x0f,0x11,0x0f}, {0x10,0x10,0x1e,0x11,0x11,0x11,0x1e},
        {0x00,0x00,0x0e,0x10,0x10,0x10,0x0e}, {0x01,0x01,0x0f,0x11,0x11,0x11,0x0f},
        {0x00,0x00,0x0e,0x11,0x1f,0x10,0x0e}, {0x06,0x08,0x1e,0x08,0x08,0x08,0x08},
        {0x00,0x0f,0x11,0x11,0x0f,0x01,0x0e}, {0x10,0x10,0x1e,0x11,0x11,0x11,0x11},
        {0x04,0x00,0x0c,0x04,0x04,0x04,0x0e}, {0x02,0x00,0x06,0x02,0x02,0x12,0x0c},
        {0x10,0x10,0x12,0x14,0x18,0x14,0x12}, {0x0c,0x04,0x04,0x04,0x04,0x04,0x06},
        {0x00,0x00,0x1a,0x15,0x15,0x15,0x11}, {0x00,0x00,0x16,0x19,0x11,0x11,0x11},
        {0x00,0x00,0x0e,0x11,0x11,0x11,0x0e}, {0x00,0x1e,0x11,0x11,0x1e,0x10,0x10},
        {0x00,0x0f,0x11,0x11,0x0f,0x01,0x01}, {0x00,0x00,0x16,0x19,0x10,0x10,0x10},
        {0x00,0x00,0x0f,0x10,0x0e,0x01,0x1e}, {0x08,0x08,0x1e,0x08,0x08,0x09,0x06},
        {0x00,0x00,0x11,0x11,0x11,0x13,0x0d}, {0x00,0x00,0x11,0x11,0x11,0x0a,0x04},
        {0x00,0x00,0x11,0x11,0x15,0x15,0x0a}, {0x00,0x00,0x11,0x0a,0x04,0x0a,0x11},
        {0x00,0x11,0x11,0x0f,0x01,0x02,0x0c}, {0x00,0x00,0x1f,0x02,0x04,0x08,0x1f}
    };
    if (r < 0 || r >= 7) return 0;
    if (c >= '0' && c <= '9') return DIG[c - '0'][r];
    if (c >= 'A' && c <= 'Z') return LET[c - 'A'][r];
    if (c >= 'a' && c <= 'z') return LOW[c - 'a'][r];
    if (c == '-') return (r == 3) ? 0x1f : 0;
    if (c == '+') return (r == 3) ? 0x1f : (r >= 1 && r <= 5) ? 0x04 : 0;
    if (c == '.') return (r == 6) ? 0x04 : 0;
    if (c == ':') return (r == 2 || r == 5) ? 0x04 : 0;
    if (c == '|') return 0x04;
    if (c == '/') return (r >= 1 && r <= 5) ? (u8)(1u << (r - 1)) : 0;
    return 0;
}

static void px_fill_buf(u32 *dst, u32 x, u32 y, u32 w, u32 h, u32 col)
{
    for (u32 j = 0; j < h && (y + j) < CANVAS_H; j++) {
        u32 *row = &dst[(y + j) * CANVAS_W];
        for (u32 i = 0; i < w && (x + i) < CANVAS_W; i++) row[x + i] = col;
    }
}

static void px_text_buf(u32 *dst, u32 x, u32 y, const char *s, u32 col)
{
    while (*s && x + 6 < CANVAS_W) {
        for (int r = 0; r < 7; r++) {
            u8 bits = font5x7_row(*s, r);
            for (int c = 0; c < 5; c++) {
                if (bits & (0x10u >> c)) {
                    if (y + (u32)r < CANVAS_H && x + (u32)c < CANVAS_W)
                        dst[(y + (u32)r) * CANVAS_W + (x + (u32)c)] = col;
                }
            }
        }
        x += 6;
        s++;
    }
}

static u32 band_lbl_to_idx(const char *lbl)
{
    if (!lbl || !lbl[0]) return 4u; /* R default */
    switch (lbl[0]) {
    case 'A': return 0u;
    case 'B': return 1u;
    case 'E': return 2u;
    case 'F': return 3u;
    case 'R': return 4u;
    case 'L': return 5u;
    case 'X': return 6u;
    case 'H': return 7u;
    case 'U': return 8u;
    case 'O': return 9u;
    case 'D': return 10u;
    default:  return 4u;
    }
}

static void px_fill(u32 x, u32 y, u32 w, u32 h, u32 col)
{
    px_fill_buf(g_canvas.pixels, x, y, w, h, col);
}

static void px_text(u32 x, u32 y, const char *s, u32 col)
{
    px_text_buf(g_canvas.pixels, x, y, s, col);
}

static u32 thermal_color(u8 v)
{
    /* Dark blue -> cyan -> green -> yellow -> bright red */
    u32 r, g, b;
    if (v < 64u)       { r = 4; g = v * 2u; b = 32u + v * 3u; }
    else if (v < 128u) { u32 t = v - 64u; r = 4; g = 128u + t * 2u; b = 224u - t * 3u; }
    else if (v < 192u) { u32 t = v - 128u; r = t * 4u; g = 255u; b = 32u - (t >> 1); }
    else               { u32 t = v - 192u; r = 255u; g = 255u - t * 4u; b = t * 2u; }
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

static const char *ant_chain_name(u32 idx)
{
    switch (idx) {
    case 0u: return "ANT2";
    case 1u: return "ANT3";
    case 2u: return "RX0";
    case 3u: return "RX1";
    case 4u: return "DUAL2+3";
    default: return "ANT2";
    }
}

static u32 g_live_fps = 0u;
static u64 g_fps_win_us = 0ULL;
static u32 g_fps_win_cnt = 0u;
static u32 g_auto_ant_idx = 3u;  /* Start on RX1 (0x02), probe all 4 chains on lock */
static s32 g_finetune_nf = 0;
static volatile int g_locked_ntsc = 0;

/* ---- Async Non-Blocking Analog MJPEG-in-AVI DVR Engine ----------------- */
static u32              g_dvr_ring[2][CANVAS_W * CANVAS_H] __attribute__((aligned(64)));
static dvr_u8           g_dvr_jpg[DVR_JPEG_CAP];
static dvr_idx_entry_t  g_dvr_idx[DVR_MAX_FRAMES];
static u8               g_dvr_stack[65536u] __attribute__((aligned(16)));
static volatile u32     g_dvr_wr = 0u;
static volatile u32     g_dvr_rd = 0u;
static volatile int     g_dvr_want = 0;
static volatile int     g_dvr_recording = 0;
static volatile u64     g_dvr_start_us = 0ULL;
static volatile u32     g_dvr_frames = 0u;
static int              g_dvr_thread_ok = 0;

/* ---- Live analog video publish (SHM v3) ----
 * The demod's native frame (640x480 NTSC / 640x576 PAL deinterlaced, or one field tagged
 * FIELD|parity for BOB/RAW) goes into the build slot and sdr-view scales it ONCE into the
 * 1080p OLED back buffer. Strips 0..2 are staged as they finish (video_stage_rows) and the
 * last strip commits the complete field atomically (0% tearing, low tail latency). */
static int g_stage_open = 0;
static u32 g_stage_slot = 0u, g_stage_rows = 0u, g_stage_total = 0u, g_stage_fmt = 0u;
static u32 g_stage_vsc  = 0u;

/* native geometry of the current field and its SHM3 format bits */
static void native_geom(int *rows, int *frame_h, unsigned *fmt)
{
    int full = 0, par = 0;
    cvbs_native_geometry(g_cv, rows, frame_h, &full);
    cvbs_field(g_cv, NULL, &par);
    *fmt = (full ? 0u : (SHM3_FMT_FIELD | (par ? SHM3_FMT_PARITY : 0u))) | (cvbs_is_yuv(g_cv) ? SHM3_FMT_YUV : 0u);
}

/* publish the finished rows of the open field (rows are final once a strip is done: concealed in place) */
static void video_stage_rows(int field_rows_done)
{
    if (shm_ensure_mapped() != 0 || !g_shm) return;
    int rows = 0, frame_h = 0;
    unsigned fmt = 0u;
    native_geom(&rows, &frame_h, &fmt);
    if (rows <= 0 || rows > (int)SHM3_MAX_H) return;
    if (g_stage_open && (g_stage_vsc != g_field_seq || g_stage_total != (u32)rows ||
                         g_stage_fmt != (u32)fmt)) {
        g_stage_open = 0;
    }
    if (!g_stage_open) {
        g_stage_slot  = shm3_begin(CVBS_W, (u32)rows, (u32)frame_h, (u32)fmt);
        g_stage_rows  = 0u;
        g_stage_total = (u32)rows;
        g_stage_fmt   = (u32)fmt;
        g_stage_vsc   = g_field_seq;
        g_stage_open  = 1;
    }
    int ready = cvbs_native_rows_ready(g_cv, field_rows_done);
    if (ready > (int)g_stage_rows) {
        cvbs_render_native_rows(g_cv, g_shm->pixels[g_stage_slot], (int)SHM3_MAX_W, (int)g_stage_rows, ready);
        g_stage_rows = (u32)ready;
        shm3_stage(g_stage_slot, g_stage_rows);
    }
}

/* FM-demodulated analog static over columns [x0..x1) of rows [y0..y1) (black outside). */
static void draw_static_rows(u32 *dst, u32 stride, u32 w, u32 x0, u32 x1, u32 y0, u32 y1,
                             u32 seq, const s8 *bb, u32 nbytes)
{
    u32 mask = 0u;
    if (nbytes >= 262144u) mask = 262143u;
    else if (nbytes >= 131072u) mask = 131071u;
    else if (nbytes >= 65536u) mask = 65535u;
    else if (nbytes >= 32768u) mask = 32767u;
    u32 base_off = (seq * 9973u) & mask;
    for (u32 y = y0; y < y1; y++) {
        u32 *row = dst + y * stride;
        for (u32 x = 0; x < x0; x++) row[x] = 0xff000000u;
        u32 row_off = (base_off + y * 983u) & mask;
        if (bb && mask) {
            for (u32 x = x0; x < x1; x++) {
                s32 s = (s32)bb[(row_off + x) & mask];
                s32 v = 128 + ((s * 3) >> 1);
                if (v < 0) v = 0; else if (v > 255) v = 255;
                u32 g = (u32)v;
                row[x] = 0xff000000u | (g << 16) | (g << 8) | g;
            }
        } else {
            for (u32 x = x0; x < x1; x++) row[x] = 0xff101010u;
        }
        for (u32 x = x1; x < w; x++) row[x] = 0xff000000u;
    }
}

/* Top debug OSD strip (16 px, OFF by default) and legacy REC pill (only when native 1080p HUD is OFF). */
static void draw_osd_640(u32 *dst, int cvbs_ok, const char *band_lbl, u32 ch_num, u32 freq_mhz,
                         s32 sig_db, u32 ant_sel, int show_banner, int rec_pill, u64 dvr_sec)
{
    if (show_banner) {
        px_fill_buf(dst, 0, 0, CANVAS_W, 16, 0xff08121c);
        char hud[128], *p = hud;
        p = buf_str(p, "ANALOG ");
        p = buf_str(p, band_lbl); p = buf_u64(p, ch_num);
        p = buf_str(p, " "); p = buf_u64(p, freq_mhz);
        if (g_finetune_nf != 0) {
            p = buf_str(p, g_finetune_nf > 0 ? "+" : "");
            p = buf_s64(p, g_finetune_nf);
        }
        p = buf_str(p, "M ");
        p = buf_s64(p, sig_db); p = buf_str(p, "dBm ");
        if (ant_sel == 0u) {
            p = buf_str(p, "AUTO:"); p = buf_str(p, ant_chain_name(g_auto_ant_idx));
        } else if (ant_sel >= 5u) {
            p = buf_str(p, "MRC:2+3");
        } else {
            p = buf_str(p, ant_chain_name(ant_sel - 1u));
        }
        p = buf_str(p, g_aspect_16_9 ? " 16:9 " : " 4:3 ");
        if (cvbs_ok) {
            const cvbs_stats_t *st = cvbs_stats(g_cv);
            p = buf_str(p, st->std == CVBS_PAL ? "PAL " : "NTSC ");
            p = buf_str(p, g_video_mode == 1 ? "FAST " : st->color ? "CLR " : "BW ");
            {
                static const char *const dtag[4] = { "BOB ", "ELA ", "WVE ", "ADP " };
                u32 dm = (u32)__atomic_load_n(&g_deinterlace, __ATOMIC_RELAXED);
                if (dm < 4u) p = buf_str(p, dtag[dm]);
            }
            if (g_live_fps > 0u) { p = buf_u64(p, g_live_fps); p = buf_str(p, "FPS"); }
        } else {
            if (g_video_mode == 1) p = buf_str(p, "FAST ");
            if (g_live_fps > 0u) { p = buf_u64(p, g_live_fps); p = buf_str(p, "FPS | "); }
            p = buf_str(p, "NO SIGNAL | HOLD UP: MENU");
        }
        *p = 0;
        px_text_buf(dst, 8, 5, hud, cvbs_ok ? 0xffe8f7ff : 0xff9ec0d8);
    }
    if (rec_pill) {
        u32 mm = (u32)((dvr_sec / 60ULL) % 100ULL);
        u32 ss = (u32)(dvr_sec % 60ULL);
        char rb[24];
        rb[0] = 'R'; rb[1] = 'E'; rb[2] = 'C'; rb[3] = ' ';
        rb[4] = (char)('0' + (mm / 10u)); rb[5] = (char)('0' + (mm % 10u));
        rb[6] = ':';
        rb[7] = (char)('0' + (ss / 10u)); rb[8] = (char)('0' + (ss % 10u));
        rb[9] = 0;
        px_fill_buf(dst, 562, 2, 74, 12, 0xff400a0a);
        if ((dvr_sec & 1ULL) == 0ULL) px_fill_buf(dst, 566, 5, 6, 6, 0xffff3838);
        px_text_buf(dst, 576, 5, rb, 0xffffd8d8);
    }
}

/* DVR encodes the 640x360 composed canvas AFTER shm3_commit so it never delays the OLED. */
static void dvr_submit_video(int cvbs_ok, const s8 *bb, u32 nbytes, u32 seq,
                             const char *band_lbl, u32 ch_num, u32 freq_mhz, s32 sig_db,
                             u32 ant_sel, int show_banner, int rec_pill, u64 dvr_sec)
{
    if (!g_dvr_thread_ok || !__atomic_load_n(&g_dvr_recording, __ATOMIC_ACQUIRE)) return;
    u32 wr = __atomic_load_n(&g_dvr_wr, __ATOMIC_RELAXED);
    u32 rd = __atomic_load_n(&g_dvr_rd, __ATOMIC_ACQUIRE);
    if ((wr - rd) >= 2u) return; /* SD busy: never stall live FPV feed! */
    u32 *dst = g_dvr_ring[wr & 1u];
    if (cvbs_ok) {
        cvbs_blit_640x360(g_cv, dst, g_aspect_16_9);
    } else {
        draw_static_rows(dst, CANVAS_W, CANVAS_W, g_aspect_16_9 ? 0u : 80u,
                         g_aspect_16_9 ? CANVAS_W : (CANVAS_W - 80u), 0u, CANVAS_H, seq, bb, nbytes);
    }
    draw_osd_640(dst, cvbs_ok, band_lbl, ch_num, freq_mhz, sig_db, ant_sel, show_banner, rec_pill, dvr_sec);
    __atomic_store_n(&g_dvr_wr, wr + 1u, __ATOMIC_RELEASE);
    sc6(SYS_futex, (u64)&g_dvr_wr, (u64)FUTEX_WAKE_PRIVATE, 1u, 0, 0, 0);
}

static void render_live_video_band(u32 freq_mhz, const char *band_lbl, u32 ch_num,
                                   s32 sig_db, u32 ant_sel, u32 hsync_score,
                                   u32 seq, int cvbs_ok, const s8 *bb, u32 nbytes)
{
    u64 tnow = now_us();
    if (g_fps_win_us == 0ULL) {
        g_fps_win_us = tnow;
        g_fps_win_cnt = 1u;
    } else {
        g_fps_win_cnt++;
        u64 dt = tnow - g_fps_win_us;
        if (dt >= 1000000ULL) {
            g_live_fps = (u32)((g_fps_win_cnt * 1000000ULL + (dt >> 1)) / dt);
            g_fps_win_us = tnow;
            g_fps_win_cnt = 0u;
        }
    }

    const int show_banner = __atomic_load_n(&g_show_banner, __ATOMIC_RELAXED) ? 1 : 0;
    int hud_side          = __atomic_load_n(&g_hud_side, __ATOMIC_RELAXED);
    int hud_layout        = __atomic_load_n(&g_hud_layout, __ATOMIC_RELAXED);
    int hud_font          = __atomic_load_n(&g_hud_font, __ATOMIC_RELAXED);
    int hud_size          = __atomic_load_n(&g_hud_size, __ATOMIC_RELAXED);
    int hud_color         = __atomic_load_n(&g_hud_color, __ATOMIC_RELAXED);
    if (hud_side < 0 || hud_side > 2) hud_side = 1;
    hud_layout = hud_layout ? 1 : 0;
    if (hud_font < 0 || hud_font > 3) hud_font = 0;
    if (hud_size < 0 || hud_size > 3) hud_size = 1;
    if (hud_color < 0 || hud_color > 7) hud_color = 0;
    const int recording   = __atomic_load_n(&g_dvr_recording, __ATOMIC_ACQUIRE) ? 1 : 0;
    const u64 dvr_sec     = (recording && g_dvr_start_us > 0ULL && tnow > g_dvr_start_us)
                                ? ((tnow - g_dvr_start_us) / 1000000ULL) : 0ULL;
    const int rec_pill    = (recording && hud_side == 0) ? 1 : 0;

    /* SHM flags:
     *   bit 0     : 4:3 pillarboxed
     *   bit 2     : live signal is 59.94 Hz NTSC
     *   bit 3     : locked field-complete marker
     *   bit 4     : left 4:3 pillarbox hosts SIDE MIDDLE HUD
     *   bit 5     : right 4:3 pillarbox hosts SIDE MIDDLE HUD
     *   bit 6     : native 1080p G3 Analog HUD enabled (hud_side != 0)
     *   bits 8..9 : hud_font (0..3)
     *   bits 10..11: hud_size (0..3)
     *   bits 12..14: hud_color (0..7)
     *   bit 15    : hud_layout (0=G3 BAR, 1=SIDE MIDDLE)
     *   bits 16..17: hud_side (0=OFF, 1=RIGHT, 2=LEFT)
     *   bit 18    : field ended on natural schedule
     *   bit 19    : bit 18 is meaningful */
    int std_ntsc = cvbs_ok ? (cvbs_stats(g_cv)->std == CVBS_NTSC) : (g_locked_ntsc ? 1 : 0);
    int left_mid  = (!g_aspect_16_9 && hud_side == 2 && hud_layout == 1) ? 1 : 0;
    int right_mid = (!g_aspect_16_9 && hud_side == 1 && hud_layout == 1) ? 1 : 0;
    u32 sflags = (g_aspect_16_9 ? 0u : 1u) |
                 (std_ntsc ? 4u : 0u) |
                 (cvbs_ok ? 8u : 0u) |
                 (left_mid  ? 16u : 0u) |
                 (right_mid ? 32u : 0u) |
                 ((hud_side != 0) ? 64u : 0u) |
                 (((u32)hud_font   & 3u) << 8)  |
                 (((u32)hud_size   & 3u) << 10) |
                 (((u32)hud_color  & 7u) << 12) |
                 (((u32)hud_layout & 1u) << 15) |
                 (((u32)hud_side   & 3u) << 16) |
                 ((cvbs_ok && g_on_time_ref) ? (1u << 18) : 0u) |
                 (1u << 19);
    u32 dvr_clamp = (dvr_sec > 8191ULL) ? 8191u : (u32)dvr_sec;
    u32 ch_m1     = (ch_num >= 1u && ch_num <= 8u) ? (ch_num - 1u) : 0u;
    u32 hud_meta  = (g_auto_ant_idx & 3u) |
                    ((band_lbl_to_idx(band_lbl) & 0xfu) << 2) |
                    ((ch_m1 & 7u) << 6) |
                    ((cvbs_ok ? 1u : 0u) << 9) |
                    ((recording ? 1u : 0u) << 10) |
                    ((dvr_clamp & 0x1fffu) << 11) |
                    (((u32)hud_side & 3u) << 24) |
                    ((show_banner ? 1u : 0u) << 26) |
                    (1u << 27); /* G3H_META_VALID_BIT */

    if (shm_ensure_mapped() != 0 || !g_shm) {
        if (cvbs_ok) {
            cvbs_blit_640x360(g_cv, g_canvas.pixels, g_aspect_16_9);
        } else {
            draw_static_rows(g_canvas.pixels, CANVAS_W, CANVAS_W, g_aspect_16_9 ? 0u : 80u,
                             g_aspect_16_9 ? CANVAS_W : (CANVAS_W - 80u), 0u, CANVAS_H, seq, bb, nbytes);
        }
        draw_osd_640(g_canvas.pixels, cvbs_ok, band_lbl, ch_num, freq_mhz, sig_db, ant_sel,
                     show_banner, rec_pill, dvr_sec);
        shm_commit_draw_buf(0xffffffffu, 1u, freq_mhz, sig_db, ant_sel, hsync_score, seq);
        g_stage_open = 0;
        /* No SHM3 (e.g. N3 /tmp SELinux): still feed the DVR ring, else every
         * recording on this path is just a 240-byte AVI header. */
        dvr_submit_video(cvbs_ok, bb, nbytes, seq, band_lbl, ch_num, freq_mhz, sig_db, ant_sel,
                         show_banner, rec_pill, dvr_sec);
        return;
    }

    u32 slot;
    if (cvbs_ok) {
        int rows = 0, frame_h = 0;
        unsigned fmt = 0u;
        native_geom(&rows, &frame_h, &fmt);
        if (rows > (int)SHM3_MAX_H) rows = (int)SHM3_MAX_H;
        if (!(g_stage_open && g_stage_vsc == g_field_seq &&
              g_stage_total == (u32)rows && g_stage_fmt == (u32)fmt)) {
            g_stage_slot = shm3_begin(CVBS_W, (u32)rows, (u32)frame_h, (u32)fmt);
            g_stage_rows = 0u;
        }
        slot = g_stage_slot;
        if ((int)g_stage_rows < rows) {
            cvbs_render_native_rows(g_cv, g_shm->pixels[slot], (int)SHM3_MAX_W, (int)g_stage_rows, rows);
        }
    } else {
        u32 fh = g_locked_ntsc ? 480u : 576u;
        slot = shm3_begin(CVBS_W, fh, fh, 0u);
        draw_static_rows(g_shm->pixels[slot], SHM3_MAX_W, CVBS_W, 0u, CVBS_W, 0u, fh,
                         seq, bb, nbytes);
    }
    g_stage_open = 0;

    {
        u32 *ovl = g_shm->ovl;
        for (u32 i = 0u; i < SHM3_OVL_W * SHM3_OVL_H; i++) ovl[i] = 0u;
        if (show_banner || rec_pill) {
            draw_osd_640(ovl, cvbs_ok, band_lbl, ch_num, freq_mhz, sig_db, ant_sel,
                         show_banner, rec_pill, dvr_sec);
        }
    }
    shm3_commit(slot, 1u, freq_mhz, sig_db, ant_sel, hsync_score, sflags, hud_meta);
    dvr_submit_video(cvbs_ok, bb, nbytes, seq, band_lbl, ch_num, freq_mhz, sig_db, ant_sel,
                     show_banner, rec_pill, dvr_sec);
}

static void render_live_video_canvas(u32 freq_mhz, const char *band_lbl, u32 ch_num,
                                     s32 sig_db, u32 ant_sel, u32 hsync_score,
                                     u32 seq, int cvbs_ok, const s8 *bb, u32 nbytes)
{
    render_live_video_band(freq_mhz, band_lbl, ch_num, sig_db, ant_sel, hsync_score,
                           seq, cvbs_ok, bb, nbytes);
}

static void render_canvas(u32 mode, u32 freq_mhz, const char *band_lbl, u32 ch_num,
                          s32 sig_db, u32 ant_sel, u32 hsync_score, u32 seq)
{
    g_canvas.hdr.magic       = SDR_CANVAS_MAGIC;
    g_canvas.hdr.w           = CANVAS_W;
    g_canvas.hdr.h           = CANVAS_H;
    g_canvas.hdr.seq         = seq;
    g_canvas.hdr.mode        = mode;
    g_canvas.hdr.freq_mhz    = freq_mhz;
    g_canvas.hdr.signal_db   = sig_db;
    g_canvas.hdr.ant_sel     = ant_sel;
    g_canvas.hdr.hsync_score = hsync_score;

    /* Background */
    px_fill(0, 0, CANVAS_W, CANVAS_H, 0xff08121a);

    /* Top HUD bar (24 px) */
    px_fill(0, 0, CANVAS_W, 24, 0xff102434);
    px_fill(0, 23, CANVAS_W, 1, 0xff2fd3c8);
    char hud[128], *p = hud;
    p = buf_str(p, "ODJI SPARROW2 SDR | ");
    p = buf_str(p, mode == 2 ? "SCANNING " : (mode == 1 ? "ANALOG " : "DIGITAL "));
    p = buf_str(p, band_lbl); p = buf_u64(p, ch_num);
    p = buf_str(p, " "); p = buf_u64(p, freq_mhz); p = buf_str(p, " MHZ | ");
    p = buf_s64(p, sig_db); p = buf_str(p, " DBM | ");
    p = buf_str(p, ant_sel == 2 ? "ANT3" : (ant_sel == 1 ? "ANT2" : "AUTO"));
    p = buf_str(p, " | SYNC "); p = buf_u64(p, hsync_score);
    px_text(8, 8, hud, 0xffe8f7ff);

    /* Left top: 256-bin live RF Spectrum (x=12..524, y=32..148 -> 512x116) */
    px_fill(12, 32, 512, 116, 0xff050c12);
    for (u32 gy = 48; gy < 148; gy += 24) px_fill(12, gy, 512, 1, 0xff142636);
    px_fill(12 + 256, 32, 1, 116, 0xff244056); /* center freq marker */
    for (u32 i = 0; i < 256; i++) {
        u32 v = g_psd_db[i]; if (v > 100u) v = 100u;
        u32 pk = g_psd_peak[i]; if (pk > 100u) pk = 100u;
        u32 h  = (v * 110u) / 100u;
        u32 hp = (pk * 110u) / 100u;
        u32 x  = 12u + i * 2u;
        if (h > 0) px_fill(x, 146u - h, 2, h, 0xff2fd3c8);
        px_fill(x, 146u - hp, 2, 2, 0xffb6ff3b);
    }
    px_text(16, 35, "LIVE 15.36 MSPS RF SPECTRUM (ANT2/3)", 0xff7de3ff);

    /* Left bottom: 120-row scrolling RF Waterfall (x=12..524, y=156..276) */
    for (u32 r = 0; r < 120u; r++) {
        u32 src_r = (g_wf_row + 120u - 1u - r) % 120u;
        u32 *dst = &g_canvas.pixels[(156u + r) * CANVAS_W + 12u];
        for (u32 i = 0; i < 256u; i++) {
            u32 col = thermal_color(g_waterfall[src_r][i]);
            dst[i * 2u] = col;
            dst[i * 2u + 1u] = col;
        }
    }
    px_text(16, 159, "WATERFALL", 0xffe8f7ff);

    /* Bottom strip: Demodulated FM Baseband Scope (x=12..524, y=284..352) */
    px_fill(12, 284, 512, 68, 0xff050c12);
    px_fill(12, 318, 512, 1, 0xff142636);
    for (u32 i = 0; i < 512u; i++) {
        s32 y = 318 - ((s32)g_fm_scope[i] * 28) / 128;
        if (y < 286) y = 286;
        if (y > 350) y = 350;
        g_canvas.pixels[(u32)y * CANVAS_W + 12u + i] = 0xffb6ff3b;
    }
    px_text(16, 287, "FM VIDEO DISCRIMINATOR BASEBAND", 0xff7c93a3);

    /* Right column: 5.8 GHz Raceband R1-R8 Live Channel Scanner Bars (x=532..632, y=32..352) */
    px_fill(532, 32, 100, 320, 0xff0c1a26);
    px_text(538, 38, "RACEBAND R1-R8", 0xffb6ff3b);
    for (u32 c = 0; c < 8u; c++) {
        u32 y = 56u + c * 36u;
        char lbl[16], *lp = lbl;
        lp = buf_str(lp, "R"); lp = buf_u64(lp, c + 1u);
        lp = buf_str(lp, " "); lp = buf_u64(lp, BAND_FREQ[4][c]);
        u32 col_txt = (BAND_FREQ[4][c] == freq_mhz) ? 0xffb6ff3b : 0xffe8f7ff;
        px_text(538, y, lbl, col_txt);
        /* Signal bar */
        s32 db = g_scan_db[4][c];
        if (db == 0) db = -105;
        s32 norm = db + 110;
        if (norm < 2) norm = 2;
        if (norm > 80) norm = 80;
        u32 bw = (u32)((norm * 86) / 80);
        u32 bcol = g_scan_hit[4][c] ? 0xffb6ff3b : 0xff2fd3c8;
        px_fill(538, y + 12u, 86, 10, 0xff142838);
        px_fill(538, y + 12u, bw, 10, bcol);
    }

    write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &g_canvas, sizeof(g_canvas));
}

static void save_canvas_ppm(const char *path)
{
    s64 fd = sys_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    const char *hdr = "P6\n640 360\n255\n";
    sys_write((int)fd, hdr, slen(hdr));
    static u8 row_rgb[CANVAS_W * 3u];
    for (u32 y = 0; y < CANVAS_H; y++) {
        for (u32 x = 0; x < CANVAS_W; x++) {
            u32 p = g_canvas.pixels[y * CANVAS_W + x];
            row_rgb[x * 3u + 0u] = (u8)((p >> 16) & 0xffu);
            row_rgb[x * 3u + 1u] = (u8)((p >> 8)  & 0xffu);
            row_rgb[x * 3u + 2u] = (u8)(p & 0xffu);
        }
        sys_write((int)fd, row_rgb, sizeof(row_rgb));
    }
    sys_close((int)fd);
}

/* ---- Build 88-bit hex scan_mask matching analog_menu.c (11 bands x 8 channels) ---- */
static void update_scan_mask_hex(void)
{
    static const char H[] = "0123456789abcdef";
    /* analog_menu.c checks bit (b*8 + c) from LSB of the hex string (22 hex digits = 88 bits) */
    for (int nib = 21; nib >= 0; nib--) {
        u32 v = 0;
        for (int k = 0; k < 4; k++) {
            int bit = nib * 4 + k;
            int b = bit / 8;
            int c = bit % 8;
            if (b < 11 && c < 8 && g_scan_hit[b][c]) v |= (1u << k);
        }
        g_scan_mask_hex[21 - nib] = H[v & 0xfu];
    }
    g_scan_mask_hex[22] = 0;
}

/* ---- Background status worker: keeps sysfs thermal read + /data rename off RT paths ---- */
static u8           g_aux_stack[32768u] __attribute__((aligned(16)));
static volatile int g_aux_ok      = 0;
static volatile u32 g_aux_seq     = 0u;
static volatile u32 g_aux_pending = 0u;
static volatile s32 g_aux_link    = 0;
static volatile s32 g_aux_dbm     = -110;
static volatile u32 g_aux_frames  = 0u;
static volatile u32 g_aux_uptime  = 0u;

static volatile u32   g_bb_band           = 4u;
static volatile u32   g_bb_ch             = 5u;
/* O05: publish the committed channel so analog.status (tuned_band/tuned_ch, which the
 * menu adopts on open) matches it even before the next stream epoch stores g_bb_*. */
#define PUBLISH_TUNED_CH() do { \
        __atomic_store_n(&g_bb_band, cur_band, __ATOMIC_RELAXED); \
        __atomic_store_n(&g_bb_ch,   cur_ch,   __ATOMIC_RELAXED); \
    } while (0)

/* Live decoder numbers for analog.status (the menu's LIVE STATS and ANTENNA rows), set once per perf window. */
static volatile u32 g_st_dec_us = 0u, g_st_conc_pct = 0u, g_st_fp16 = 0u, g_st_chain = 0u, g_st_dual_fb = 0u;
static volatile u32 g_st_valid = 0u;

static void write_analog_status_now(int link, s32 signal_db, u32 frames, u32 uptime_s)
{
    char buf[512], *p = buf;
    s32 tc = read_soc_temp_c();
    int rf_hk = __atomic_load_n(&g_rf_hooked, __ATOMIC_RELAXED);
    p = buf_str(p, "link=");      p = buf_u64(p, (u64)(link ? 1 : 0)); p = buf_str(p, "\n");
    p = buf_str(p, "armed=0\n");
    p = buf_str(p, "signal_db="); p = buf_s64(p, signal_db);           p = buf_str(p, "\n");
    p = buf_str(p, "temp_c=");    p = buf_s64(p, tc);                  p = buf_str(p, "\n");
    p = buf_str(p, "frames=");    p = buf_u64(p, frames);              p = buf_str(p, "\n");
    p = buf_str(p, "uptime_s=");  p = buf_u64(p, uptime_s);            p = buf_str(p, "\n");
    p = buf_str(p, "recording="); p = buf_u64(p, (u64)(__atomic_load_n(&g_dvr_recording, __ATOMIC_ACQUIRE) ? 1 : 0)); p = buf_str(p, "\n");
    p = buf_str(p, "die=");       p = buf_str(p, rf_hk ? "Sparrow2-Analog-RX\n" : "Stock-O4-Digital\n");
    p = buf_str(p, "air_model=Sparrow2-Internal-SDR\n");
    p = buf_str(p, "air_sw=");    p = buf_str(p, rf_hk ? "s2-volatile-rx\n" : "stock-o4\n");
    p = buf_str(p, "air_hw=Sparrow2-RXDFE\n");
    p = buf_str(p, "scan_mask="); p = buf_str(p, g_scan_mask_hex);     p = buf_str(p, "\n");
    p = buf_str(p, "tuned_band="); p = buf_u64(p, __atomic_load_n(&g_bb_band, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
    p = buf_str(p, "tuned_ch=");   p = buf_u64(p, __atomic_load_n(&g_bb_ch, __ATOMIC_RELAXED));   p = buf_str(p, "\n");
    p = buf_str(p, "version=" ANALG3N_VERSION "\n");
    if (__atomic_load_n(&g_st_valid, __ATOMIC_RELAXED)) {
        p = buf_str(p, "fps=");        p = buf_u64(p, (u64)g_live_fps);                                        p = buf_str(p, "\n");
        p = buf_str(p, "dec_us=");     p = buf_u64(p, (u64)__atomic_load_n(&g_st_dec_us, __ATOMIC_RELAXED));   p = buf_str(p, "\n");
        p = buf_str(p, "conc_pct=");   p = buf_u64(p, (u64)__atomic_load_n(&g_st_conc_pct, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
        p = buf_str(p, "fp16=");       p = buf_u64(p, (u64)__atomic_load_n(&g_st_fp16, __ATOMIC_RELAXED));    p = buf_str(p, "\n");
        p = buf_str(p, "ant_active="); p = buf_str(p, ant_chain_name(__atomic_load_n(&g_st_chain, __ATOMIC_RELAXED))); p = buf_str(p, "\n");
        p = buf_str(p, "dual_fallback="); p = buf_u64(p, (u64)__atomic_load_n(&g_st_dual_fb, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
    }
    write_file_atomic(PATH_ANALOG_TMP, PATH_ANALOG_ST, buf, (size_t)(p - buf));
}

static void write_analog_status(int link, s32 signal_db, u32 frames, u32 uptime_s)
{
    if (!__atomic_load_n(&g_aux_ok, __ATOMIC_ACQUIRE)) {
        write_analog_status_now(link, signal_db, frames, uptime_s);
        return;
    }
    __atomic_store_n(&g_aux_link,   link,      __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_dbm,    signal_db, __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_frames, frames,    __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_uptime, uptime_s,  __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_pending, 1u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_aux_seq, 1u, __ATOMIC_RELEASE);
    sc6(SYS_futex, (u64)&g_aux_seq, (u64)FUTEX_WAKE_PRIVATE, 1u, 0, 0, 0);
}

static void aux_worker_main(void)
{
    sc6(SYS_setpriority, 0, 0, (u64)(s64)4, 0, 0, 0); /* background: never preempt USB3/demod */
    u32 seen = 0u;
    for (;;) {
        u32 seq = __atomic_load_n(&g_aux_seq, __ATOMIC_ACQUIRE);
        if (seq != seen || __atomic_exchange_n(&g_aux_pending, 0u, __ATOMIC_ACQ_REL)) {
            seen = seq;
            __atomic_store_n(&g_aux_pending, 0u, __ATOMIC_RELAXED);
            write_analog_status_now(__atomic_load_n(&g_aux_link,   __ATOMIC_RELAXED),
                                    __atomic_load_n(&g_aux_dbm,    __ATOMIC_RELAXED),
                                    __atomic_load_n(&g_aux_frames, __ATOMIC_RELAXED),
                                    __atomic_load_n(&g_aux_uptime, __ATOMIC_RELAXED));
            continue;
        }
        sc6(SYS_futex, (u64)&g_aux_seq, (u64)FUTEX_WAIT_PRIVATE, (u64)seq, 0, 0, 0);
    }
}

/* ---- Process raw auto-shifted int8 I/Q field 100% on E3T Cortex-A55 (ZERO M7 FM math!) ---- */
static u32 g_nolock_streak = 0;
static u32 g_poor_streak   = 0;
static volatile s32 g_rf_gain_mode = 0;  /* 0=AUTO, 1=LOW, 2=MED, 3=HIGH, 4=MAX, 100..113=exact idx */
static volatile s32 g_rf_gain_idx  = 12; /* 0..13 (12 = stock 0 dB: r21=0x7c, r25=0x16) */
static u32          g_agc_hi_streak  = 0u;
static u32          g_agc_low_streak = 0u;

static void apply_rf_gain_idx(int fd, s32 idx)
{
    if (idx < 0) idx = 0;
    if (idx > 13) idx = 13;
    if (fd >= 0) {
        struct odji_rsp rsp;
        u32 res[4] = {0};
        if (s2_cmd(fd, CMD_SET_RX_GAIN, (u32)idx, 0u, 0u, 0u,
                   &rsp, res, sizeof(res), 1000) == 0) {
            g_rf_gain_idx = idx;
            char lbuf[128], *lp = lbuf;
            lp = buf_str(lp, "[sdr] HW RFIC gain -> idx="); lp = buf_u64(lp, (u64)idx);
            lp = buf_str(lp, " r21=0x"); lp = buf_hex16(lp, res[0]);
            lp = buf_str(lp, " r25=0x"); lp = buf_hex16(lp, res[1]);
            lp = buf_str(lp, " tpls=");  lp = buf_u64(lp, res[2]);
            lp = buf_str(lp, " rb=0x");  lp = buf_hex16(lp, res[3]);
            *lp++ = '\n';
            sys_write(1, lbuf, (size_t)(lp - lbuf));
        }
    }
}
static int g_pol_locked    = 0;
static u64 g_last_good_us  = 0;
static s32 g_ant_scores[4] = { -1000, -1000, -1000, -1000 };
static volatile u32 g_ant_probe_rem = 1u; /* Single 4 ms 4-chain blitz probe on fresh lock */
/* DUAL (0x0c) stuck in dup=1 even after the bw re-clock: the 16 B/sample MRC loop runs below
 * real time on the M7 (measured ~6-11 overruns per 82 ms epoch, usb_ms ~120), so every field
 * has a 3 ms hole and lock never holds (black/white flashes, torn frames). Use the best
 * single chain (AUTO) instead until the antenna setting or analog mode is changed. */
static int g_dual_fallback = 0;
/* DUAL dropped the radio off USB: stay on one antenna (across re-entry too) until the user
 * actually changes the antenna setting. */
static int g_dual_crashed = 0;
static volatile u32 g_ant_probe_idx = 0u;

/* Fast Raceband R1-R8 scan (~0.35 s) used on initial Analog entry when default channel is empty */
static int quick_scan_raceband(int fd, u32 *io_band, u32 *io_ch, u32 *io_freq)
{
    struct odji_rsp rsp;
    u32 rms_vals[8] = {0};
    u32 best_rms = 0, best_c = 0;
    for (u32 c = 0; c < 8u; c++) {
        u32 nf = mhz_to_nf(BAND_FREQ[4][c]);
        if (!nf) continue;
        u32 res[8] = {0};
        if (s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, &rsp, res, sizeof(res), 2500) == 0) {
            u32 r = res[4] > res[6] ? res[4] : res[6]; /* max(ANT2, ANT3) x100 */
            rms_vals[c] = r;
            if (r > best_rms) { best_rms = r; best_c = c; }
        }
    }
    /* Compute median noise floor across R1..R8 */
    u32 sorted[8];
    for (u32 i = 0; i < 8u; i++) sorted[i] = rms_vals[i];
    for (u32 i = 0; i < 8u; i++) {
        for (u32 j = i + 1u; j < 8u; j++) {
            if (sorted[j] < sorted[i]) { u32 t = sorted[i]; sorted[i] = sorted[j]; sorted[j] = t; }
        }
    }
    u32 med = sorted[4];
    if (best_rms >= med * 2u + 450u) {
        *io_band = 4u;
        *io_ch   = best_c + 1u;
        *io_freq = BAND_FREQ[4][best_c];
        char msg[128], *mp = msg;
        mp = buf_str(mp, "s2_sdr_daemon: auto-locked active VTX on R");
        mp = buf_u64(mp, best_c + 1u);
        mp = buf_str(mp, " ("); mp = buf_u64(mp, *io_freq);
        mp = buf_str(mp, " MHz, rms="); mp = buf_u64(mp, best_rms / 100u);
        mp = buf_str(mp, " vs med="); mp = buf_u64(mp, med / 100u);
        mp = buf_str(mp, ")\n");
        out_str(msg);
        return 1;
    }
    return 0;
}

/* ---- Process live I/Q buffer: FFT + Waterfall + FM Discriminator + FM-CVBS Video + RSSI ---- */
static s32 process_iq_frame(const u8 *raw, u32 nbytes, u32 ant_sel, int single_ant,
                            u32 *out_hsync, int *out_cvbs_ok)
{
    u32 npairs = nbytes / 8u;
    if (npairs < 512u) {
        if (out_hsync) *out_hsync = 0;
        if (out_cvbs_ok) *out_cvbs_ok = 0;
        return -110;
    }
    const s16 *s = (const s16 *)raw;

    /* Measure RMS & DC on first 4096 samples */
    u32 n_meas = npairs < 4096u ? npairs : 4096u;
    s64 si2 = 0, sq2 = 0, si3 = 0, sq3 = 0;
    for (u32 k = 0; k < n_meas; k++) {
        si2 += s[4u * k + 0u]; sq2 += s[4u * k + 1u];
        si3 += s[4u * k + 2u]; sq3 += s[4u * k + 3u];
    }
    s32 mi2 = (s32)(si2 / (s64)n_meas), mq2 = (s32)(sq2 / (s64)n_meas);
    s32 mi3 = (s32)(si3 / (s64)n_meas), mq3 = (s32)(sq3 / (s64)n_meas);
    u64 e2 = 0, e3 = 0;
    for (u32 k = 0; k < n_meas; k++) {
        s32 di2 = s[4u * k + 0u] - mi2, dq2 = s[4u * k + 1u] - mq2;
        s32 di3 = s[4u * k + 2u] - mi3, dq3 = s[4u * k + 3u] - mq3;
        e2 += (u64)(di2 * di2 + dq2 * dq2);
        e3 += (u64)(di3 * di3 + dq3 * dq3);
    }
    u32 rms2 = isqrt32((u32)((e2 * 100ULL) / n_meas)); /* x10 */
    u32 rms3 = isqrt32((u32)((e3 * 100ULL) / n_meas));
    u32 use_a3 = single_ant ? 0u : ((ant_sel == 2u) || (ant_sel == 0u && rms3 > rms2));
    u32 off = use_a3 ? 2u : 0u;
    s32 mi = use_a3 ? mi3 : mi2, mq = use_a3 ? mq3 : mq2;
    u32 rms_x10 = use_a3 ? rms3 : rms2;

    if (out_cvbs_ok) *out_cvbs_ok = 0;

    /* Averaged 256-point FFT across up to 16 non-overlapping blocks */
    u32 nblks = npairs / 256u;
    if (nblks > 16u) nblks = 16u;
    u64 psd_acc[256];
    mset(psd_acc, 0, sizeof(psd_acc));
    for (u32 b = 0; b < nblks; b++) {
        s32 re[256], im[256];
        for (u32 k = 0; k < 256u; k++) {
            u32 idx = b * 256u + k;
            /* Hann window: (1 - cos(2*pi*k/256))/2 */
            s32 w = (32768 - (s32)lut_cos(k)) >> 1; /* 0..32767 */
            re[k] = (((s32)s[4u * idx + off]     - mi) * w) >> 11;
            im[k] = (((s32)s[4u * idx + off + 1] - mq) * w) >> 11;
        }
        fft256(re, im);
        for (u32 k = 0; k < 256u; k++) {
            u32 sk = (k + 128u) & 255u; /* fftshift */
            psd_acc[sk] += (u64)((s64)re[k] * re[k] + (s64)im[k] * im[k]);
        }
    }
    for (u32 k = 0; k < 256u; k++) {
        u32 pavg = (u32)(psd_acc[k] / (nblks ? nblks : 1u));
        u32 mag  = isqrt32(pavg);
        u32 db   = (u32)approx_20log10(mag + 1u);
        if (db > 100u) db = 100u;
        g_psd_db[k] = db;
        if (db > g_psd_peak[k]) g_psd_peak[k] = db;
        else if (g_psd_peak[k] > 0) g_psd_peak[k]--;
        u32 wf = (db * 255u) / 85u;
        g_waterfall[g_wf_row][k] = (u8)(wf > 255u ? 255u : wf);
    }
    g_wf_row = (g_wf_row + 1u) % 120u;

    /* Fast FM discriminator over 2048 samples -> 512-pt decimated baseband scope + H-sync score */
    u32 n_fm = npairs < 2048u ? npairs : 2048u;
    s32 pi = s[off] - mi, pq = s[off + 1u] - mq;
    u32 sync_dips = 0;
    for (u32 k = 1u; k < n_fm; k++) {
        s32 ci = s[4u * k + off] - mi, cq = s[4u * k + off + 1u] - mq;
        s32 f  = fast_fm_discrim(pi, pq, ci, cq);
        pi = ci; pq = cq;
        if (f < -75) sync_dips++;
        if ((k & 3u) == 0u && (k >> 2) < 512u) g_fm_scope[k >> 2] = (s8)f;
    }
    if (out_hsync) {
        u32 sc = (sync_dips * 100u) / 160u;
        *out_hsync = sc > 100u ? 100u : sc;
    }

    /* Calibrated dBm estimate: rms_x10=30 (rms=3.0 noise floor) -> ~-102 dBm, rms=1000 -> -52 dBm */
    s32 dbm = -112 + approx_20log10(rms_x10 + 1u) - 10;
    if (dbm < -115) dbm = -115;
    if (dbm > -20)  dbm = -20;
    return dbm;
}

/* Live scan progress card rendered directly into zero-copy SHM so the screen never freezes! */
static u32 g_scan_seq = 1u;
static void render_scan_progress(u32 done, u32 total, u32 cur_b, u32 cur_c, u32 cur_mhz,
                                 u32 best_b, u32 best_c, s32 best_db)
{
    u32 slot = 0u;
    u32 *dst = shm_acquire_draw_buf(&slot);

    px_fill_buf(dst, 0, 0, CANVAS_W, CANVAS_H, 0xff08121c);
    px_fill_buf(dst, 110, 112, 420, 136, 0xff102436);
    px_fill_buf(dst, 110, 112, 420, 2, 0xff2fd3c8);
    px_fill_buf(dst, 110, 246, 420, 2, 0xff2fd3c8);
    px_fill_buf(dst, 110, 112, 2, 136, 0xff2fd3c8);
    px_fill_buf(dst, 528, 112, 2, 136, 0xff2fd3c8);

    px_text_buf(dst, 132, 128, "AUTO SCANNING 5.8 GHZ ANALOG CHANNELS", 0xffe8f7ff);
    char l1[96], *p = l1;
    p = buf_str(p, "CHECKING ");
    p = buf_str(p, BAND_NAMES[cur_b]); p = buf_u64(p, cur_c + 1u);
    p = buf_str(p, " "); p = buf_u64(p, cur_mhz); p = buf_str(p, " MHZ   (");
    p = buf_u64(p, done); p = buf_str(p, " / "); p = buf_u64(p, total); p = buf_str(p, ")");
    px_text_buf(dst, 132, 152, l1, 0xff7de3ff);

    /* Progress bar */
    px_fill_buf(dst, 132, 174, 376, 16, 0xff061018);
    u32 pw = total ? (done * 372u) / total : 0u;
    if (pw > 372u) pw = 372u;
    if (pw > 0u) px_fill_buf(dst, 134, 176, pw, 12, 0xff2fd3c8);

    char l2[96], *q = l2;
    q = buf_str(q, "STRONGEST: ");
    q = buf_str(q, BAND_NAMES[best_b]); q = buf_u64(q, best_c + 1u);
    q = buf_str(q, " "); q = buf_u64(q, BAND_FREQ[best_b][best_c]);
    q = buf_str(q, " MHZ  "); q = buf_s64(q, best_db); q = buf_str(q, " DBM");
    px_text_buf(dst, 132, 206, l2, 0xffb6ff3b);
    px_text_buf(dst, 132, 224, "TUNING AUTOMATICALLY WHEN DONE...", 0xff9ec0d8);

    shm_commit_draw_buf(slot, 2u, cur_mhz, best_db, 0u, 0u, ++g_scan_seq);
}

/* ---- Live hardware 5.8 GHz channel scan (common=A,B,E,F,R,H | all=all 11 bands) ---- */
static u32 run_live_scan(int fd, int scan_all, u32 *out_best_b, u32 *out_best_c, s32 *out_best_db)
{
    struct odji_rsp rsp;
    u32 rb = 0;
    /* Set 10 MHz BW (bw=4, 15.36 MSPS) for optimal 8 MHz analog channel selectivity */
    s2_cmd(fd, CMD_SET_BW, 4u, 0, 0, 0, &rsp, &rb, 4u, 3000);

    mset(g_scan_rms, 0, sizeof(g_scan_rms));
    mset(g_scan_db,  0, sizeof(g_scan_db));
    mset(g_scan_hit, 0, sizeof(g_scan_hit));

    static char report[8192];
    char *rp = report;
    rp = buf_str(rp, "# ODJI Sparrow2 Live 5 GHz Hardware Channel Scan\n");
    rp = buf_str(rp, "# band ch freq_mhz nf_hex rms2 rms3 pk2 pk3 est_dbm hit\n");

    u32 total_ch = 0u;
    for (u32 b = 0; b < 11u; b++) {
        if (!scan_all && b >= 5u && b != 9u) continue;
        for (u32 c = 0; c < 8u; c++) {
            if (mhz_to_nf(BAND_FREQ[b][c]) != 0u) total_ch++;
        }
    }

    u32 scanned = 0;
    u32 rms_list[88];
    u32 best_rms = 0, best_b = 4, best_c = 0;
    s32 best_db = -110;

    for (u32 b = 0; b < 11u; b++) {
        if (!scan_all && b >= 5u && b != 9u) continue; /* common: A,B,E,F,R + H */
        for (u32 c = 0; c < 8u; c++) {
            u32 mhz = BAND_FREQ[b][c];
            u32 nf  = mhz_to_nf(mhz);
            if (nf == 0u) continue;
            u32 res[8] = {0};
            if (s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, &rsp, res, sizeof(res), 4000) != 0)
                continue;
            u32 rms = res[4] > res[6] ? res[4] : res[6]; /* max(ANT2, ANT3) x100 */
            s32 dbm = -112 + approx_20log10((rms / 10u) + 1u) - 10;
            if (dbm < -115) dbm = -115;
            if (dbm > -20)  dbm = -20;
            g_scan_rms[b][c] = rms;
            g_scan_db[b][c]  = dbm;
            if (scanned < 88u) rms_list[scanned] = rms;
            scanned++;
            if (rms > best_rms) { best_rms = rms; best_b = b; best_c = c; best_db = dbm; }
            if (scanned == 1u || (scanned & 1u) == 0u || scanned == total_ch) {
                render_scan_progress(scanned, total_ch, b, c, mhz, best_b, best_c, best_db);
            }
        }
    }

    /* Simple bubble sort to find median noise floor RMS */
    for (u32 i = 0; i < scanned; i++) {
        for (u32 j = i + 1; j < scanned; j++) {
            if (rms_list[j] < rms_list[i]) {
                u32 t = rms_list[i]; rms_list[i] = rms_list[j]; rms_list[j] = t;
            }
        }
    }
    u32 med_rms = scanned ? rms_list[scanned / 2u] : 350u;
    u32 thresh  = med_rms * 2u + 400u; /* > +6 dB over median noise floor */

    u32 hits = 0;
    for (u32 b = 0; b < 11u; b++) {
        for (u32 c = 0; c < 8u; c++) {
            if (g_scan_rms[b][c] == 0u) continue;
            if (g_scan_rms[b][c] >= thresh) { g_scan_hit[b][c] = 1u; hits++; }
            u32 nf = mhz_to_nf(BAND_FREQ[b][c]);
            rp = buf_str(rp, BAND_NAMES[b]); rp = buf_str(rp, " ");
            rp = buf_u64(rp, c + 1u);        rp = buf_str(rp, " ");
            rp = buf_u64(rp, BAND_FREQ[b][c]); rp = buf_str(rp, " 0x");
            rp = buf_hex16(rp, nf);          rp = buf_str(rp, " ");
            rp = buf_u64(rp, g_scan_rms[b][c] / 100u); rp = buf_str(rp, ".");
            if ((g_scan_rms[b][c] % 100u) < 10u) rp = buf_str(rp, "0");
            rp = buf_u64(rp, g_scan_rms[b][c] % 100u); rp = buf_str(rp, " ");
            rp = buf_s64(rp, g_scan_db[b][c]); rp = buf_str(rp, " ");
            rp = buf_u64(rp, g_scan_hit[b][c]); rp = buf_str(rp, "\n");
        }
    }
    update_scan_mask_hex();
    write_file_atomic(ODJI_DIR "/scan-results.txt.tmp", PATH_SCAN_TXT, report, (size_t)(rp - report));

    if (out_best_b) *out_best_b = best_b;
    if (out_best_c) *out_best_c = best_c;
    if (out_best_db) *out_best_db = best_db;

    char summary[160], *sp = summary;
    sp = buf_str(sp, "SCAN DONE: ch="); sp = buf_u64(sp, scanned);
    sp = buf_str(sp, " hits="); sp = buf_u64(sp, hits);
    sp = buf_str(sp, " med_rms="); sp = buf_u64(sp, med_rms / 100u);
    sp = buf_str(sp, " best="); sp = buf_str(sp, BAND_NAMES[best_b]); sp = buf_u64(sp, best_c + 1u);
    sp = buf_str(sp, "("); sp = buf_u64(sp, BAND_FREQ[best_b][best_c]); sp = buf_str(sp, "MHz ");
    sp = buf_s64(sp, best_db); sp = buf_str(sp, "dBm) mask="); sp = buf_str(sp, g_scan_mask_hex);
    sp = buf_str(sp, "\n");
    out_str(summary);
    return scanned;
}

/* ---- Run on-device volatile RF switcher script (/vendor/odji or /data/local/tmp/odji) ---- */
static int run_rf_switch(const char *action)
{
    const char *script = PATH_RF_SWITCH;
    s64 vfd = sys_open(PATH_RF_SWITCH_V, O_RDONLY, 0);
    if (vfd >= 0) {
        sys_close((int)vfd);
        script = PATH_RF_SWITCH_V;
    }
    s64 pid = sc6(SYS_clone, (u64)SIGCHLD, 0, 0, 0, 0, 0);
    if (pid < 0) return -1;
    if (pid == 0) {
        const char *argv[4];
        argv[0] = "/system/bin/sh";
        argv[1] = script;
        argv[2] = action;
        argv[3] = NULL;
        const char *envp[2];
        envp[0] = "PATH=/system/bin:/vendor/bin:/vendor/odji:/data/local/tmp";
        envp[1] = NULL;
        sc6(SYS_execve, (u64)argv[0], (u64)argv, (u64)envp, 0, 0, 0);
        sc6(SYS_exit_group, 127, 0, 0, 0, 0, 0);
    }
    int status = 0;
    for (;;) {
        s64 w = sc6(SYS_wait4, (u64)pid, (u64)&status, 0, 0, 0, 0);
        if (w == -4) continue; /* EINTR */
        if (w < 0) return -1;
        break;
    }
    return ((status & 0x7f) == 0) ? ((status >> 8) & 0xff) : -1;
}

static int probe_hook_live(int *fdp)
{
    struct odji_rsp rsp;
    u32 pinfo[8] = {0};
    if (*fdp < 0) *fdp = open_sparrow2_bulk10();
    if (*fdp < 0) return 0;
    /* A pipelined epoch still queued at the M7 (retune while streaming): read it the normal
     * way. Drained raw below, s2_cmd(PING) would then wait for it again, time out and send
     * every channel change through a full radio setup (2026-12-10). */
    if (g_spec_pending) spec_consume(*fdp, 3000);
    /* After a failed stream the M7 may still be sending the abandoned epoch; its data would
     * land in the PING's 24-byte header read. Drop it (<= 256 x 64 KiB, stops at 100 ms idle). */
    for (u32 i = 0u; i < 256u; i++) {
        if (bulk_xfer(*fdp, EP_IN, g_async_buf[0], 65536u, 100u) <= 0) break;
    }
    if (s2_cmd(*fdp, CMD_PING, 0, 0, 0, 0, &rsp, pinfo, sizeof(pinfo), 1000) == 0) {
        g_rf_hooked = 1;
        u32 cp_rdy = 0u;
        if (s2_cmd(*fdp, CMD_R32, CP_CTRL_ADDR, 1u, 0, 0, &rsp, &cp_rdy, 4u, 500) == 0 &&
            rsp.len >= 4u && cp_rdy == CP_READY_MAGIC) {
            __atomic_store_n(&g_cp_ready, 1u, __ATOMIC_RELEASE);
            out_str("s2_sdr_daemon: Sparrow2 CP 624MHz DSP offload ACTIVE (15.36 MSPS 360-MRC + IF filter)\n");
        } else {
            __atomic_store_n(&g_cp_ready, 0u, __ATOMIC_RELEASE);
        }
        return 1;
    }
    close_sparrow2_bulk10(*fdp);
    *fdp = -1;
    g_rf_hooked = 0;
    __atomic_store_n(&g_cp_ready, 0u, __ATOMIC_RELEASE);
    return 0;
}

static int ensure_analog_rf(int *fdp)
{
    if (probe_hook_live(fdp)) return 0;
    /* Hide analog-menu overlay so user sees the centered volatile RF setup popup cleanly */
    sys_unlink(PATH_ANALOG_ON);
    out_str("s2_sdr_daemon: running on-device volatile Analog RF setup...\n");
    int rc = run_rf_switch("setup");
    if (rc != 0) {
        err_str("s2_sdr_daemon: volatile Analog RF setup failed\n");
        g_rf_hooked = 0;
        return -1;
    }
    if (probe_hook_live(fdp)) {
        out_str("s2_sdr_daemon: volatile Analog RF online\n");
        return 0;
    }
    err_str("s2_sdr_daemon: post-setup ping failed\n");
    g_rf_hooked = 0;
    return -1;
}

static void revert_to_stock_digital(int *fdp)
{
    sys_unlink(PATH_ANALOG_ON);
    shm_close_digital();
    if (*fdp >= 0) {
        close_sparrow2_bulk10(*fdp);
        *fdp = -1;
    }
    out_str("s2_sdr_daemon: reverting Sparrow2 to stock DJI O4 digital RF...\n");
    run_rf_switch("revert");
    g_rf_hooked = 0;
}

static void load_analog_conf(u32 *band, u32 *ch, u32 *freq, u32 *ant)
{
    static char buf[2048];
    s64 fd = sys_open(PATH_ANALOG_CONF, O_RDONLY, 0);
    if (fd < 0) return;
    s64 n = sys_read((int)fd, buf, sizeof(buf) - 1);
    sys_close((int)fd);
    if (n <= 0) return;
    buf[n] = 0;
    /* O09: band= / channel= are parsed into locals and committed only as a tunable
     * pair, so a legacy conf holding an untunable channel keeps the prior tunable one. */
    int cf_b = -1, cf_c = -1;
    const u32 e_band = *band, e_ch = *ch;
    char *line = buf;
    while (*line) {
        char *nl = line;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        char saved = *nl; *nl = 0;
        if (starts_with(line, "aspect=")) {
            int v = parse_dec(line + 7);
            g_aspect_16_9 = (v == 1 || v == 2) ? 1 : 0;
        } else if (starts_with(line, "banner=")) {
            int v = parse_dec(line + 7);
            __atomic_store_n(&g_show_banner, v ? 1 : 0, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_side=")) {
            int v = parse_dec(line + 9);
            if (v < 0) v = 0;
            if (v > 2) v = 2;
            __atomic_store_n(&g_hud_side, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_layout=")) {
            int v = parse_dec(line + 11) ? 1 : 0;
            __atomic_store_n(&g_hud_layout, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_font=")) {
            int v = parse_dec(line + 9);
            if (v < 0) v = 0;
            if (v > 3) v = 3;
            __atomic_store_n(&g_hud_font, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_size=")) {
            int v = parse_dec(line + 9);
            if (v < 0) v = 0;
            if (v > 3) v = 3;
            __atomic_store_n(&g_hud_size, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_color=")) {
            int v = parse_dec(line + 10);
            if (v < 0) v = 0;
            if (v > 7) v = 7;
            __atomic_store_n(&g_hud_color, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "ant_hud=")) {
            int v = parse_dec(line + 8);
            if (v == 0)      { __atomic_store_n(&g_hud_side, 0, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED); }
            else if (v == 1) { __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED); }
            else if (v == 2) { __atomic_store_n(&g_hud_side, 2, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED); }
            else if (v == 3) { __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED); }
        } else if (starts_with(line, "standard=")) {
            g_std_override = parse_dec(line + 9);
        } else if (starts_with(line, "video_mode=")) {
            const char *vv = line + 11;
            if (starts_with(vv, "fast") || starts_with(vv, "bw")) g_video_mode = 1;
            else if (starts_with(vv, "raw")) g_video_mode = 0;       /* v9 RAW CLR: v10 decodes it as QUALITY */
            else if (starts_with(vv, "quality")) g_video_mode = 0;
            else {
                int v = parse_dec(vv);
                if (v >= 0 && v <= 2) g_video_mode = (v == 1) ? 1 : 0;
            }
        } else if (starts_with(line, "deinterlace=")) {
            const char *dv = line + 12;
            if (starts_with(dv, "bob")) __atomic_store_n(&g_deinterlace, 0, __ATOMIC_RELAXED);
            else if (starts_with(dv, "ela")) __atomic_store_n(&g_deinterlace, 1, __ATOMIC_RELAXED);
            else if (starts_with(dv, "weave")) __atomic_store_n(&g_deinterlace, 2, __ATOMIC_RELAXED);
            else if (starts_with(dv, "adaptive") || starts_with(dv, "auto") || starts_with(dv, "yadif")) __atomic_store_n(&g_deinterlace, 3, __ATOMIC_RELAXED);
            else {
                int v = parse_dec(dv);
                if (v >= 0 && v <= 3) __atomic_store_n(&g_deinterlace, v, __ATOMIC_RELAXED);
            }
        } else if (starts_with(line, "preset=")) {
            g_preset = preset_parse(line + 7);
        } else if (starts_with(line, "temporal_filter=")) {
            g_tnr_on = !starts_with(line + 16, "off") && !(line[16] == '0');
        } else if (starts_with(line, "color_sat=")) {
            s32 sp = parse_dec(line + 10);
            g_sat_pct = sp < 0 ? 0 : sp > 200 ? 200 : sp;
        } else if (starts_with(line, "scale_mode=")) {
            __atomic_store_n(&g_scale_native, parse_dec(line + 11) ? 1 : 0, __ATOMIC_RELAXED);
        } else if (starts_with(line, "gain=")) {
            int gidx = -1;
            if (sdr_gain_parse(line + 5, &gidx)) {
                g_rf_gain_mode = (gidx < 0) ? 0 : (100 + gidx);
                if (gidx >= 0) g_rf_gain_idx = gidx;
            }
        } else if (starts_with(line, "antenna=")) {
            int v = parse_dec(line + 8);
            if (v >= 0 && v <= 8) *ant = (v >= 5) ? 5u : (u32)v;
        } else if (starts_with(line, "fine_tune=") || starts_with(line, "finetune=")) {
            /* The menu saves "fine_tune=" (auto | -3..3 MHz); "finetune=" is the old key. AUTO is
             * the nominal channel for now (no carrier tracking yet). 1 nf step = 1 MHz. */
            const char *fv = line + (line[4] == '_' ? 10 : 9);
            int v = starts_with(fv, "auto") ? 0 : parse_dec(fv);
            if (v >= -3 && v <= 3) g_finetune_nf = v;
        } else if (starts_with(line, "band=")) {
            for (u32 bi = 0; bi < 11u; bi++)
                if (BAND_NAMES[bi][0] == line[5]) cf_b = (int)bi;
        } else if (starts_with(line, "channel=")) {
            int v = parse_dec(line + 8);
            if (v >= 0 && v < 8) cf_c = v + 1;
        } else if (starts_with(line, "freq_mhz=")) {
            int v = parse_dec(line + 9);
            if (mhz_to_nf((u32)v)) *freq = (u32)v;
        }
        if (!saved) break;
        line = nl + 1;
        while (*line == '\n' || *line == '\r') line++;
    }
    if (cf_b >= 0 || cf_c >= 0) {
        u32 vb = (cf_b >= 0) ? (u32)cf_b : e_band;
        u32 vc = (cf_c >= 0) ? (u32)cf_c : e_ch;
        if (vc >= 1u && vc <= 8u && mhz_to_nf(BAND_FREQ[vb][vc - 1u])) {
            *band = vb; *ch = vc;
        } else {   /* untunable pair (legacy conf): keep the prior tunable channel */
            *band = e_band; *ch = e_ch;
        }
    }
}

/* ---- Load persisted scan-results.txt so Raceband R1-R8 bars show immediately ---- */
static void load_saved_scan_results(void)
{
    static char buf[8192];
    s64 fd = sys_open(PATH_SCAN_TXT, O_RDONLY, 0);
    if (fd < 0) return;
    s64 n = sys_read((int)fd, buf, sizeof(buf) - 1);
    sys_close((int)fd);
    if (n <= 0) return;
    buf[n] = 0;
    char *line = buf;
    while (*line) {
        char *nl = line;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        char saved = *nl; *nl = 0;
        if (line[0] && line[0] != '#') {
            int bi = -1;
            for (int b = 0; b < 11; b++) if (BAND_NAMES[b][0] == line[0]) { bi = b; break; }
            if (bi >= 0 && line[1] == ' ') {
                const char *p = line + 2;
                int ch = parse_dec(p);
                /* skip ch, freq, nf, rms -> parse est_dbm & hit */
                for (int f = 0; f < 4 && *p; f++) {
                    while (*p && *p != ' ') p++;
                    while (*p == ' ') p++;
                }
                s32 dbm = parse_dec(p);
                while (*p && *p != ' ') p++;
                while (*p == ' ') p++;
                int hit = parse_dec(p);
                if (ch >= 1 && ch <= 8) {
                    g_scan_db[bi][ch - 1] = dbm;
                    g_scan_hit[bi][ch - 1] = (u8)(hit ? 1 : 0);
                }
            }
        }
        if (!saved) break;
        line = nl + 1;
        while (*line == '\n' || *line == '\r') line++;
    }
    update_scan_mask_hex();
}

/* ---- Zero-Queue Lock-Free Streaming Ring + Rolling Half-Field Beam-Racing Pipeline (v9.0) ----
 * Sparrow2 streams continuous 8 KiB (0.53 ms!) FM-S8 chunks over USB 3.0 in ~41 ms warm epochs
 * (0 inter-field drain stalls, 0 command roundtrips inside an epoch, 0 CherryUSB deadlock risk).
 * USB thread writes every 2048 B (133 us!) async URB directly into a 1 MiB circular ring (g_bb_ring)
 * and wakes demod_worker_main at the EXACT packet completing each half-field (~10 ms PAL / ~8.3 ms NTSC).
 * ZERO 2-slot blocking FIFO -> ZERO stale queued fields -> ~25-35 ms glass-to-glass latency! */
#define FM_FIELD_PAL_B       315392u              /* 20.53 ms @ 15.36M (>>1 = 157,696 B @ 7.68M) */
#define FM_FIELD_NTSC_B      262144u              /* 17.07 ms @ 15.36M (>>1 = 131,072 B @ 7.68M) */
#define FM_FIELD_PAL_10M_B   212992u              /* 20.80 ms @ 10.24M = 26x8192 B = 325.0 PAL lines */
#define FM_FIELD_NTSC_10M_B  180224u              /* 17.60 ms @ 10.24M = 22x8192 B = 276.9 NTSC lines */
#define FM_EPOCH_PAL_B       1261568u             /* 82.13 ms @ 15.36M */
#define FM_EPOCH_NTSC_B      1048576u             /* 68.27 ms @ 15.36M */
#define FM_EPOCH_PAL_10M_B   843776u              /* 82.40 ms @ 10.24M = 103x8192 B (4 PAL fields, ovr=0!) */
#define FM_EPOCH_NTSC_10M_B  704512u              /* 68.80 ms @ 10.24M = 86x8192 B  (4 NTSC fields, ovr=0!) */
#define RAW_IQ8_FIELD_BYTES 614400u
#define BB_RING_SZ          1048576u              /* 1 MiB = 68.3 ms @ 15.36 MSPS (> 3.3 PAL fields) */
#define BB_RING_MASK        (BB_RING_SZ - 1u)

static u8             g_bb_ring[BB_RING_SZ]       __attribute__((aligned(64)));
static volatile u64   g_bb_wr             = 0ULL;
static volatile u64   g_bb_epoch_start_wr = 0ULL;
static volatile u64   g_bb_wake_target    = ~0ULL;
static volatile u32   g_bb_wake_seq       = 0u;
static volatile u32   g_bb_epoch          = 0u;
static volatile u32   g_bb_pk_iq          = 0u;
static volatile u32   g_bb_overruns       = 0u;
static volatile u32   g_bb_tx_diag        = 0u; /* bits 0..5=M7 start lag (0.25 ms), 6..8=tx_full_waits, 9=dup2 */
static volatile u32   g_bb_usb_ms         = 0u;
static volatile u32   g_bb_iq_pref        = 0u;
static volatile u32   g_pipe_click_x1000  = 0u;
static volatile u64   g_last_div_probe_us = 0ULL;
static volatile u64   g_probe_gap_us      = 2500000ULL; /* AUTO re-probe cooldown: doubles to max 10 s while the same chain keeps winning; reset to 2.5 s on lock loss or retune */
static volatile u32   g_bb_freq           = 5806u;
static volatile u32   g_bb_ant            = 0u;
static volatile u32   g_bb_chain          = 3u;
static volatile u32   g_bb_vmode          = 0u;
static volatile u32   g_bb_reset_epoch    = 0u;
static volatile int   g_bb_active         = 0;
static volatile int   g_bb_pause_req      = 0;
static volatile u32   g_bb_paused         = 1u;
static int            g_usb_2k_framing    = 0;

static volatile u32   g_pipe_frames       = 0u;
static volatile u32   g_shm_seq_counter   = 0u;
static volatile s32   g_pipe_dbm          = -105;
static volatile u32   g_pipe_hsync        = 0u;
static volatile u64   g_pipe_t_start      = 0ULL;
static volatile u32   g_last_pk_iq        = 0u;
static u8             g_worker_stack[65536u] __attribute__((aligned(16)));

static __attribute__((naked, noinline)) s64 spawn_worker_thread(void (*fn)(void), void *stack_top, u64 flags)
{
    __asm__ volatile(
        "sub x1, x1, #16\n\t"
        "str x0, [x1]\n\t"
        "mov x0, x2\n\t"
        "mov x2, #0\n\t"
        "mov x3, #0\n\t"
        "mov x4, #0\n\t"
        "mov x8, #220\n\t"
        "svc #0\n\t"
        "cbnz x0, 1f\n\t"
        "ldr x9, [sp]\n\t"
        "blr x9\n\t"
        "mov x0, #0\n\t"
        "mov x8, #93\n\t"
        "svc #0\n\t"
        "1:\n\t"
        "ret\n\t"
    );
}

/* ---- Adaptive 2/3-Core Zero-Livelock Futex Slice Pool for E3T Quad Cortex-A55 ----
 * Uses 2 threads (demod + 1 helper) on quarter-strips (<100 rows) so demod(2) + sdr-view(2)
 * fit cleanly in 4 Cortex-A55 cores with ZERO oversubscription, and 3 threads on full fields!
 * Futex completion barrier eliminates spin-wait livelock completely if a helper is preempted. */
static u8                       g_par_stack[2][65536u] __attribute__((aligned(16)));
static volatile u32             g_par_kick[2] = { 0u, 0u };
/* O08: helpers only spin-wait during a decode (back-to-back parfors). Cleared for the
 * render/blit parfor so they sleep before sdr-view's equal-priority upscale threads wake. */
static volatile u32             g_par_hot     = 0u;
static volatile u32             g_par_done[2] = { 0u, 0u };
static volatile u32             g_par_active  = 1u;
static volatile u32             g_par_waiter  = 0u;
static volatile int             g_par_rows    = 0;
static volatile cvbs_slice_fn g_par_fn     = NULL;
static void *volatile           g_par_ctx     = NULL;
static int                      g_par_ok      = 0;

static void futex_wait(volatile u32 *addr, u32 expected)
{
    sc6(SYS_futex, (u64)addr, (u64)FUTEX_WAIT_PRIVATE, (u64)expected, 0, 0, 0);
}

static void futex_wait_us(volatile u32 *addr, u32 expected, u64 us)
{
    struct { s64 sec, nsec; } ts = { (s64)(us / 1000000ULL), (s64)(us % 1000000ULL) * 1000 };
    sc6(SYS_futex, (u64)addr, (u64)FUTEX_WAIT_PRIVATE, (u64)expected, (u64)&ts, 0, 0);
}

static void futex_wake(volatile u32 *addr, u32 count)
{
    sc6(SYS_futex, (u64)addr, (u64)FUTEX_WAKE_PRIVATE, (u64)count, 0, 0, 0);
}

/* Debug capture ("bbdump <MiB>" in analog.cmd): the FM stream exactly as the decoder sees it,
 * plus one event per epoch header (ring position, M7 status word, time). Main thread only
 * (bb_ring_push and the epoch headers both run there); written to PATH_BBDUMP when full. */
#define PATH_BBDUMP ODJI_DIR "/bbdump.bin"
static u32  g_fail_stream = 0u; /* debug "failstream N": fail the next N epochs (tests recovery) */
static u8  *g_dump_buf = NULL;
static u64  g_dump_cap = 0ULL, g_dump_len = 0ULL, g_dump_wr0 = 0ULL;
static u32  g_dump_nev = 0u;
static u64  g_dump_ev[1024][3];

static void dump_note(u64 wr, u32 status)
{
    if (!g_dump_buf || g_dump_len >= g_dump_cap || g_dump_len == 0ULL || g_dump_nev >= 1024u) return;
    g_dump_ev[g_dump_nev][0] = wr;
    g_dump_ev[g_dump_nev][1] = status;
    g_dump_ev[g_dump_nev][2] = now_us();
    g_dump_nev++;
}

/* Gap fill (ported from djAI; analog.cmd: set-gapfill 0|1). With a signal on air the stock receiver
 * seizes the RX DMA for 6.000 ms (~17/s next to a VTX, see the hook's g_diag). The hook (FM flag 8192)
 * then emits marker bytes (+127 / -128 alternating) for the samples that never arrived, so the sample
 * timeline stays intact. bb_ring_push() replaces the marker by the blank level and records the hole; the
 * strip decoder leaves rows inside a hole to the concealment instead of losing the field. */
#define FM_FLAG_GAP_FILL 8192u
static volatile u32 g_gapfill = 1u;
/* Circle-fit DC for the CP offload (ported from djAI; analog.cmd: set-dcfit 0|1): the hook fits the
 * receiver's stepping DC offset per <= 512 samples instead of the CP's slow mean tracker. */
#define FM_FLAG_DC_FIT 16384u
static volatile u32 g_dcfit = 1u;
/* 24 KiB USB TX requests in the hook (ported from djAI): 12x fewer USB transfers. */
#define FM_FLAG_BIGREQ 4096u
static volatile u32 g_bigreq = 1u;
static volatile u32 g_fill_byte;          /* raw int8 blank level, set once a strip has measured it */
/* Holes (marker runs) in absolute stream positions. Single writer: the stream thread. */
#define BB_HOLES 32u
static struct { u64 s, e; } g_bb_holes[BB_HOLES];
static volatile u32 g_bb_hole_n;          /* holes recorded so far (index = n % BB_HOLES) */
static volatile u64 g_bb_hole_open;       /* start + 1 of a hole that still runs at the ring head, else 0 */

static inline int bb_is_mark(u8 b) { return (b == 0x7fu || b == 0x80u) ? 1 : 0; }
static inline int bb_mark8(const u8 *p)
{
    if (!bb_is_mark(p[0]) || (u8)(p[0] ^ p[1]) != 0xffu) return 0;
    return (p[2] == p[0] && p[3] == p[1] && p[4] == p[0] && p[5] == p[1] && p[6] == p[0] && p[7] == p[1]) ? 1 : 0;
}
static void bb_hole_record(u64 s, u64 e)
{
    u32 n = g_bb_hole_n;
    g_bb_holes[n % BB_HOLES].s = s;
    g_bb_holes[n % BB_HOLES].e = e;
    __atomic_store_n(&g_bb_hole_n, n + 1u, __ATOMIC_RELEASE);
}
static void bb_ring_fill(u64 pos, u32 n, u8 v)
{
    for (u32 k = 0u; k < n; k++) g_bb_ring[(u32)((pos + k) & (u64)BB_RING_MASK)] = v;
}
/* Find marker runs (>= 256 B) in a chunk about to land at stream position wr; returns the ranges to blank */
static u32 bb_hole_scan(const u8 *src, u32 n, u64 wr, u32 pa[4], u32 pb[4])
{
    u32 np = 0u, i = 0u;
    u64 open = g_bb_hole_open;
    if (open) {
        while (i < n && bb_is_mark(src[i])) i++;
        pa[np] = 0u; pb[np] = i; np++;
        if (i >= n) return np;
        bb_hole_record(open - 1ULL, wr + i);
        __atomic_store_n(&g_bb_hole_open, 0ULL, __ATOMIC_RELEASE);
    }
    for (; i + 8u <= n && np < 4u; i += 64u) {
        if (!bb_mark8(src + i)) continue;
        u32 a = i, b = i + 8u;
        while (a > 0u && bb_is_mark(src[a - 1u])) a--;
        while (b < n && bb_is_mark(src[b])) b++;
        if (b < n && b - a < 256u) { i = b & ~63u; continue; }
        u64 hs = wr + a;
        if (a == 0u) {   /* the run may have started in the tail of the previous chunk */
            u32 back = 0u;
            while (back < 128u && hs > 0ULL && bb_is_mark(g_bb_ring[(u32)((hs - 1ULL) & (u64)BB_RING_MASK)])) { hs--; back++; }
            if (back) bb_ring_fill(hs, back, (u8)(g_fill_byte & 0xffu));
        }
        pa[np] = a; pb[np] = b; np++;
        if (b >= n) { __atomic_store_n(&g_bb_hole_open, hs + 1ULL, __ATOMIC_RELEASE); return np; }
        bb_hole_record(hs, wr + b);
        i = b & ~63u;
    }
    return np;
}

/* Arrival times of the stream: (write position after a push, CLOCK_MONOTONIC us), single writer (the stream
 * thread). The decode worker looks up when the samples that closed a field arrived ([perf] arr2buf_us). */
#define BB_PT_N 128u
static volatile u64 g_pt_wr[BB_PT_N], g_pt_us[BB_PT_N];
static volatile u32 g_pt_i;

/* When the stream first reached `pos` (0 if that push is no longer in the table). */
static u64 bb_arrival_us(u64 pos)
{
    const u32 n = __atomic_load_n(&g_pt_i, __ATOMIC_ACQUIRE);
    u64 t = 0ULL;
    for (u32 k = 1u; k <= BB_PT_N - 8u && k <= n; k++) {      /* newest first; stay clear of the slots being rewritten */
        const u32 j = (n - k) & (BB_PT_N - 1u);
        if (g_pt_wr[j] < pos) break;
        t = g_pt_us[j];
    }
    return t;
}

static void bb_ring_push(const u8 *src, u32 n)
{
    if (n == 0u) return;
    u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_RELAXED);
    if (g_dump_buf && g_dump_len < g_dump_cap) {
        if (g_dump_len == 0ULL) g_dump_wr0 = wr;
        u64 k = g_dump_cap - g_dump_len;
        if (k > n) k = n;
        for (u64 i = 0u; i < k; i++) g_dump_buf[g_dump_len + i] = src[i];
        g_dump_len += k;
    }
    u32 hpa[4], hpb[4];
    const u32 hnp = g_gapfill ? bb_hole_scan(src, n, wr, hpa, hpb) : 0u;
    if (!g_gapfill) __atomic_store_n(&g_bb_hole_open, 0ULL, __ATOMIC_RELEASE);   /* set-gapfill 0 mid-hole */
    u32 off = (u32)(wr & (u64)BB_RING_MASK);
    u32 first = BB_RING_SZ - off;
    if (first > n) first = n;
    u8 *d0 = g_bb_ring + off;
    u32 k = 0u;
    if (((u64)d0 & 7u) == 0u && ((u64)src & 7u) == 0u) {
        for (; k + 8u <= first; k += 8u) *(u64 *)(d0 + k) = *(const u64 *)(src + k);
    }
    for (; k < first; k++) d0[k] = src[k];
    if (first < n) {
        u32 rem = n - first;
        const u8 *s1 = src + first;
        u8 *d1 = g_bb_ring;
        k = 0u;
        if (((u64)s1 & 7u) == 0u) {
            for (; k + 8u <= rem; k += 8u) *(u64 *)(d1 + k) = *(const u64 *)(s1 + k);
        }
        for (; k < rem; k++) d1[k] = s1[k];
    }
    for (u32 h = 0u; h < hnp; h++)
        if (hpb[h] > hpa[h]) bb_ring_fill(wr + hpa[h], hpb[h] - hpa[h], (u8)(g_fill_byte & 0xffu));
    u64 nwr = wr + (u64)n;
    __atomic_store_n(&g_bb_wr, nwr, __ATOMIC_RELEASE);
    {
        const u32 pi = g_pt_i;
        g_pt_us[pi & (BB_PT_N - 1u)] = now_us();
        g_pt_wr[pi & (BB_PT_N - 1u)] = nwr;
        __atomic_store_n(&g_pt_i, pi + 1u, __ATOMIC_RELEASE);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* store-load: pairs with the fence in bb_wait_for_wr */
    u64 tgt = __atomic_load_n(&g_bb_wake_target, __ATOMIC_RELAXED);
    if (nwr >= tgt) {
        __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
        u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
        futex_wake(&g_bb_wake_seq, 1u);
    }
}

static void bb_signal_epoch(int reset_demod)
{
    if (reset_demod) {
        u32 re = __atomic_load_n(&g_bb_reset_epoch, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_bb_reset_epoch, re, __ATOMIC_RELEASE);
    }
    u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
    dump_note(wr, 0xffffffffu); /* worker epoch reset marker */
    __atomic_store_n(&g_bb_epoch_start_wr, wr, __ATOMIC_RELEASE);
    u32 ep = __atomic_load_n(&g_bb_epoch, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_epoch, ep, __ATOMIC_RELEASE);
    u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
    futex_wake(&g_bb_wake_seq, 1u);
}

static void bb_pause_worker(void)
{
    __atomic_store_n(&g_bb_pause_req, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_active, 0, __ATOMIC_RELEASE);
    u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
    futex_wake(&g_bb_wake_seq, 1u);
    for (int i = 0; i < 400; i++) {
        if (__atomic_load_n(&g_bb_paused, __ATOMIC_ACQUIRE) != 0u) break;
        sleep_ms(1);
    }
}

static void bb_resume_worker(void)
{
    __atomic_store_n(&g_bb_pause_req, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_active, 1, __ATOMIC_RELEASE);
    u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
    futex_wake(&g_bb_wake_seq, 1u);
}

/* ---- FAST preset radio front end: tinkerglass's receive hook + cleaner (sdr/tg, AGPL) in s2_tg_radio ----
 * s2_tg_radio loads its own hook into the radio (replacing ours), streams all four antennas at 20 MHz, combines
 * them (MRC) and writes the FM discriminator, in the format of our own stream, to a shared ring (tg/tg_shm.h).
 * The main loop copies it into g_bb_ring; the decoder and the display are unchanged. */
#include "tg/tg_shm.h"
#define TG_BIN_V   "/vendor/odji/s2_tg_radio"
#define TG_HOOK_V  "/vendor/odji/tg_radio_hook.bin"
#define TG_BIN     ODJI_DIR "/s2_tg_radio"
#define TG_HOOK    ODJI_DIR "/tg_radio_hook.bin"
#define SYS_kill   129
#define SIGTERM_   15
#define WNOHANG_   1
static volatile u32 g_tg_on;            /* the decoder reads the tinkerglass stream (15.36 MS/s, as the CP's) */
static volatile s32 g_tg_dbm = -110;
static int g_tg_loaded;                 /* the radio runs tinkerglass's hook */
static s64 g_tg_pid = -1;
static tg_shm_t *g_tg;
static u64 g_tg_rd;
static u32 g_tg_sid;
static u64 g_tg_retry_us;

static const char *tg_path(const char *v, const char *d)
{
    s64 f = sys_open(v, O_RDONLY, 0);
    if (f >= 0) { sys_close((int)f); return v; }
    return d;
}

/* Runs s2_tg_radio with up to 5 arguments; wait: its exit code (-1 failed), else its pid */
static s64 tg_exec5(const char *a1, const char *a2, const char *a3, const char *a4, const char *a5, int wait)
{
    const char *argv[7] = { tg_path(TG_BIN_V, TG_BIN), a1, a2, a3, a4, a5, NULL };
    s64 pid = sc6(SYS_clone, (u64)SIGCHLD, 0, 0, 0, 0, 0);
    if (pid < 0) return -1;
    if (pid == 0) {
        const char *envp[2] = { "PATH=/system/bin:/vendor/bin", NULL };
        sc6(SYS_execve, (u64)argv[0], (u64)argv, (u64)envp, 0, 0, 0);
        sc6(SYS_exit_group, 127, 0, 0, 0, 0, 0);
    }
    if (!wait) return pid;
    int status = 0;
    for (;;) {
        s64 w = sc6(SYS_wait4, (u64)pid, (u64)&status, 0, 0, 0, 0);
        if (w == -4) continue;
        if (w < 0) return -1;
        break;
    }
    return ((status & 0x7f) == 0) ? ((status >> 8) & 0xff) : -1;
}

/* Our antenna setting in FAST: AUTO all four combined (MRC), DUAL the best pair (the hook picks it, a pair stays
 * >= 40 ms, pair.c combines), a single antenna the best single one (the hook switches per ms) */
static u32 g_tg_ants;
static u32 tg_antennas(u32 ant) { return ant == 0u ? 4u : ant >= 5u ? 2u : 1u; }

static void tg_stop(int to_stock)
{
    if (g_tg_pid > 0) {
        sc6(SYS_kill, (u64)g_tg_pid, SIGTERM_, 0, 0, 0, 0);
        int status = 0;
        for (int i = 0; i < 100; i++) {            /* it stops the radio's stream first: give it 2 s */
            if (sc6(SYS_wait4, (u64)g_tg_pid, (u64)&status, WNOHANG_, 0, 0, 0) != 0) break;
            sleep_ms(20);
            if (i == 99) { sc6(SYS_kill, (u64)g_tg_pid, 9, 0, 0, 0, 0); sc6(SYS_wait4, (u64)g_tg_pid, (u64)&status, 0, 0, 0, 0); }
        }
        g_tg_pid = -1;
    }
    if (__atomic_load_n(&g_tg_on, __ATOMIC_RELAXED)) {
        bb_pause_worker();
        __atomic_store_n(&g_tg_on, 0u, __ATOMIC_RELEASE);
    }
    if (g_tg) { sys_munmap(g_tg, TG_SHM_HDR + TG_RING); g_tg = NULL; }
    if (to_stock && g_tg_loaded) {
        out_str("s2_sdr_daemon: FAST: radio back to stock\n");
        tg_exec5("stock", NULL, NULL, NULL, NULL, 1);
        g_tg_loaded = 0;
    }
}

/* Radio with tinkerglass's hook, streaming freq: 0, or -1 (the caller retries later) */
static int tg_start(u32 freq, u32 band, u32 ch, u32 ant)
{
    tg_stop(0);
    if (!g_tg_loaded) {
        out_str("s2_sdr_daemon: FAST: loading the tinkerglass radio hook...\n");
        if (tg_exec5("load", tg_path(TG_HOOK_V, TG_HOOK), NULL, NULL, NULL, 1) != 0) {
            err_str("s2_sdr_daemon: FAST: hook load failed, radio is stock\n");
            return -1;
        }
        g_tg_loaded = 1;
        g_rf_hooked = 0;
        __atomic_store_n(&g_cp_ready, 0u, __ATOMIC_RELEASE);
    }
    char fb[16], *fp = fb;
    fp = buf_u64(fp, freq); *fp = 0;
    sys_unlink(TG_SHM_PATH);
    g_tg_ants = tg_antennas(ant);
    const char *an = g_tg_ants == 4u ? "4" : g_tg_ants == 2u ? "2" : "1";
    g_tg_pid = tg_exec5("stream", "-f", fb, "-a", an, 0);
    if (g_tg_pid < 0) return -1;
    for (int i = 0; i < 150 && !g_tg; i++) {     /* the ring file, once the radio streams (3 s at most) */
        sleep_ms(20);
        s64 f = sys_open(TG_SHM_PATH, O_RDWR, 0);
        if (f < 0) continue;
        void *m = sys_mmap(NULL, TG_SHM_HDR + TG_RING, PROT_READ | PROT_WRITE, MAP_SHARED, (int)f, 0);
        sys_close((int)f);
        if (m == (void *)-1) continue;
        tg_shm_t *t = (tg_shm_t *)m;
        if (__atomic_load_n(&t->magic, __ATOMIC_ACQUIRE) != TG_SHM_MAGIC) { sys_munmap(m, TG_SHM_HDR + TG_RING); continue; }
        g_tg = t;
    }
    while (g_tg && g_tg->state == TG_ST_STARTING && sc6(SYS_wait4, (u64)g_tg_pid, 0, WNOHANG_, 0, 0, 0) == 0) sleep_ms(20);
    if (!g_tg || g_tg->state != TG_ST_STREAMING) {
        err_str("s2_sdr_daemon: FAST: the radio does not stream\n");
        tg_stop(0);
        return -1;
    }
    g_tg_sid = g_tg->stream_id;
    g_tg_rd = __atomic_load_n(&g_tg->wr, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_bb_freq,  freq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_band,  band, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_ch,    ch,   __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_ant,   ant,  __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_chain, 4u,   __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_vmode, 0u,   __ATOMIC_RELEASE);
    __atomic_store_n(&g_tg_on, 1u, __ATOMIC_RELEASE);
    bb_signal_epoch(1);
    bb_resume_worker();
    out_str(g_tg_ants == 4u ? "s2_sdr_daemon: FAST: tinkerglass radio streaming (4 antennas combined, 20 MHz)\n"
          : g_tg_ants == 2u ? "s2_sdr_daemon: FAST: tinkerglass radio streaming (best pair combined, 20 MHz)\n"
                            : "s2_sdr_daemon: FAST: tinkerglass radio streaming (best antenna, 20 MHz)\n");
    return 0;
}

/* One pass of the main loop in FAST: 50 ms of copying what the radio writes, frame by frame (one every 0.26 ms),
 * so the command files are still read 20 times a second. 0, or -1: the stream ended */
static int tg_pump(void)
{
    const u64 until = now_us() + 50000ULL;
    if (g_tg->stream_id != g_tg_sid || g_tg->state == TG_ST_FAILED || g_tg->state == TG_ST_STOPPED ||
        sc6(SYS_wait4, (u64)g_tg_pid, 0, WNOHANG_, 0, 0, 0) != 0) return -1;
    while (now_us() < until) {
        struct { s64 sec, nsec; } ts = { 0, 20000000 };
        const u32 seq = __atomic_load_n(&g_tg->seq, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&g_tg->wr, __ATOMIC_ACQUIRE) == g_tg_rd)
            sc6(SYS_futex, (u64)&g_tg->seq, 0 /* FUTEX_WAIT, shared */, (u64)seq, (u64)&ts, 0, 0);
        const u64 wr = __atomic_load_n(&g_tg->wr, __ATOMIC_ACQUIRE);
        const u8 *ring = (const u8 *)g_tg + TG_SHM_HDR;
        if (wr - g_tg_rd > TG_RING - (256u << 10)) {  /* we fell behind: what was overwritten becomes a hole */
            static u8 mk[1024];
            if (!mk[0]) for (u32 i = 0u; i < sizeof(mk); i += 2u) { mk[i] = 0x7fu; mk[i + 1u] = 0x80u; }
            bb_ring_push(mk, sizeof(mk));
            g_tg_rd = wr - (TG_RING / 2u);
        }
        while (g_tg_rd < wr) {
            const u32 off = (u32)(g_tg_rd & (TG_RING - 1u));
            u32 n = TG_RING - off;
            if ((u64)n > wr - g_tg_rd) n = (u32)(wr - g_tg_rd);
            if (n > 65536u) n = 65536u;               /* bb_ring_push wakes the decoder per chunk */
            bb_ring_push(ring + off, n);
            g_tg_rd += n;
        }
    }
    g_tg_dbm = g_tg->signal_db;
    g_tg->locked = __atomic_load_n(&g_pipe_hsync, __ATOMIC_RELAXED) >= 50u;
    return 0;
}

/* Stream exact `total` bytes directly from USB 3.0 Bulk IN into g_bb_ring as EVERY 2048 B
 * (133 us!) async URB completes! Remembers 2048 B CherryUSB framing after first transfer so
 * subsequent epochs skip the sync probe and launch all 16 async URBs immediately! */
static void spec_submit(int fd, const struct odji_req *next)
{
    if (!next || g_spec_disabled || g_spec_pending || g_spec_urb_live) return;
    g_spec_req = *next;
    g_spec_sent_ok = 0;
    mset(&g_spec_urb, 0, sizeof(g_spec_urb));
    g_spec_urb.type          = USBDEVFS_URB_TYPE_BULK;
    g_spec_urb.endpoint      = EP_OUT;
    g_spec_urb.buffer        = &g_spec_req;
    g_spec_urb.buffer_length = (s32)sizeof(g_spec_req);
    if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_spec_urb) < 0) return;
    g_spec_pending  = 1;
    g_spec_urb_live = 1;
}

/* Finish the OUT URB: cancel it if the M7 has not taken it yet (no-op once it completed),
 * then reap it. Only called with no IN URB in flight, so the reap returns it. */
static void spec_reap_out(int fd)
{
    if (!g_spec_urb_live) return;
    sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_spec_urb);
    while (g_spec_urb_live) {
        struct usbdevfs_urb *u = NULL;
        if (sys_ioctl(fd, USBDEVFS_REAPURB, &u) < 0) { g_spec_urb_live = 0; break; }
        spec_urb_reaped(u);
    }
}

/* Header of an epoch whose request was queued early. Resend only if the request provably
 * never left the host (OUT URB cancelled before completing); if the M7 has it, it is just
 * slow, and a second copy would put the protocol one reply out of step. */
static int spec_read_hdr(int fd, struct odji_rsp *rsp, u32 tmo)
{
    int rc = bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), SPEC_HDR_TMO_MS);
    spec_reap_out(fd);
    if (rc == 0) return 0;
    if (g_spec_sent_ok) return bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo);
    g_spec_disabled = 1;
    err_str("s2_sdr_daemon: queued epoch request never reached the M7 -> pipelining off\n");
    if (bulk_xfer(fd, EP_OUT, &g_spec_req, sizeof(g_spec_req), 2000) != (s64)sizeof(g_spec_req)) return -1;
    return bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo);
}

/* `next` (may be NULL): request to pipeline behind this epoch. */
/* Why the last stream read failed (logged with "stream USB error"): site and rc/status. */
static u32 g_stream_err_site;
static s64 g_stream_err_rc;
static u32 g_stream_err_got, g_stream_err_total;
#define STREAM_FAIL(site, rc) (g_stream_err_site = (site), g_stream_err_rc = (s64)(rc))

static int bulk_read_stream_to_ring(int fd, u32 total, u32 timeout_ms, const struct odji_req *next)
{
    g_stream_err_total = total;
    u32 got = 0u;
    if (total >= 32768u && (total & 2047u) == 0u) {
        if (!g_usb_2k_framing) {
            s64 n0 = bulk_xfer(fd, EP_IN, g_async_buf[0], 65536u, timeout_ms);
            if (n0 < 0) { STREAM_FAIL(10u, n0); return -1; }
            if (n0 > 0) {
                u32 take = ((u32)n0 > total) ? total : (u32)n0;
                bb_ring_push(g_async_buf[0], take);
                got = take;
            }
            if (got >= total) return 0;
            if (n0 == 2048) g_usb_2k_framing = 1;
        }
        if (g_usb_2k_framing) {
            u32 rem_pkts = (total - got) >> 11;
            u32 pkts_sub = 0u, queued = 0u;
            int ok = 1;
            for (u32 i = 0u; i < ASYNC_URB_N && pkts_sub < rem_pkts; i++) {
                mset(&g_async_urbs[i], 0, sizeof(g_async_urbs[i]));
                g_async_urbs[i].type          = USBDEVFS_URB_TYPE_BULK;
                g_async_urbs[i].endpoint      = EP_IN;
                g_async_urbs[i].buffer        = g_async_buf[i];
                g_async_urbs[i].buffer_length = (s32)ASYNC_URB_LEN;
                s64 sr = sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_async_urbs[i]);
                if (sr < 0) { STREAM_FAIL(11u, sr); ok = 0; break; }
                pkts_sub++;
                queued++;
            }
            if (ok && pkts_sub >= rem_pkts) spec_submit(fd, next);
            int stop_sub = !ok;
            while (queued > 0u) {
                struct usbdevfs_urb *reaped = NULL;
                s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped);
                if (rr == -11) {
                    struct pollfd pfd = { fd, POLLOUT, 0 };
                    struct timespec ts = { (s64)(timeout_ms / 1000u), (s64)((timeout_ms % 1000u) * 1000000u) };
                    s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
                    if (pr == -4) continue;
                    if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) {
                        STREAM_FAIL(pr <= 0 ? 12u : 13u, pr <= 0 ? pr : (s64)pfd.revents);
                        ok = 0;
                        break;
                    }
                    continue;
                }
                if (rr < 0 || !reaped) { STREAM_FAIL(14u, rr); ok = 0; break; }
                if (spec_urb_reaped(reaped)) continue;
                queued--;
                if (reaped->status < 0) { STREAM_FAIL(15u, reaped->status); ok = 0; break; }
                u32 alen = (u32)reaped->actual_length;
                if (alen > total - got) alen = total - got;
                if (alen > 0u) {
                    bb_ring_push((const u8 *)reaped->buffer, alen);
                    got += alen;
                }
                if (alen != 2048u) {
                    stop_sub = 1;
                    if (alen > 2048u) g_usb_2k_framing = 0;
                }
                if (!stop_sub && pkts_sub < rem_pkts) {
                    reaped->status        = 0;
                    reaped->actual_length = 0;
                    reaped->buffer_length = (s32)ASYNC_URB_LEN;
                    if (sys_ioctl(fd, USBDEVFS_SUBMITURB, reaped) < 0) stop_sub = 1;
                    else { pkts_sub++; queued++; }
                    if (pkts_sub >= rem_pkts) spec_submit(fd, next);
                }
            }
            if (queued > 0u) {
                for (u32 i = 0u; i < ASYNC_URB_N; i++) sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_async_urbs[i]);
                while (queued > 0u) {
                    struct usbdevfs_urb *reaped = NULL;
                    if (sys_ioctl(fd, USBDEVFS_REAPURB, &reaped) < 0) break;
                    if (spec_urb_reaped(reaped)) continue;
                    queued--;
                }
            }
            g_stream_err_got = got;
            if (!ok) return -1;
            if (got == total) return 0;
        }
    }
    /* Fallback for non-2048 B USB framing (e.g. N3): 16 KiB (1.07 ms) live streaming reads */
    static u8 s_fb_chunk[16384u] __attribute__((aligned(64)));
    while (got < total) {
        u32 rem = total - got;
        u32 chunk = rem > sizeof(s_fb_chunk) ? (u32)sizeof(s_fb_chunk) : rem;
        s64 n = bulk_xfer(fd, EP_IN, s_fb_chunk, chunk, timeout_ms);
        if (n < 0) { STREAM_FAIL(16u, n); g_stream_err_got = got; return -1; }
        if (n == 0) continue;
        bb_ring_push(s_fb_chunk, (u32)n);
        got += (u32)n;
    }
    return 0;
}

static int s2_cmd_stream_to_ring(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                                 struct odji_rsp *rsp, u32 tmo)
{
    struct odji_req req = { ODJI_MAGIC, cmd, a0, a1, a2, a3 };
    g_stream_err_site = 0u;
    if (g_spec_pending && !req_eq(&g_spec_req, &req) && spec_consume(fd, tmo) != 0) {
        if (!g_stream_err_site) STREAM_FAIL(1u, 0);
        return -1;
    }
    if (g_spec_pending) {
        g_spec_pending = 0; /* this exact request is already queued at the M7 */
        if (spec_read_hdr(fd, rsp, tmo) != 0) { STREAM_FAIL(2u, 0); return -1; }
    } else {
        s64 wr = bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000);
        if (wr != (s64)sizeof(req)) { STREAM_FAIL(3u, wr); return -1; }
        if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0) { STREAM_FAIL(4u, 0); return -1; }
    }
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != cmd || rsp->len == 0u) {
        STREAM_FAIL(5u, (s64)rsp->status);
        return -1;
    }
    __atomic_store_n(&g_bb_pk_iq,    (rsp->status >> 16) & 0xffffu, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_tx_diag,  (rsp->status >> 6)  & 0x3ffu,  __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_overruns, rsp->status & 0x3fu,           __ATOMIC_RELAXED);
    dump_note(__atomic_load_n(&g_bb_wr, __ATOMIC_RELAXED), rsp->status);
    if (bulk_read_stream_to_ring(fd, rsp->len, tmo, &req) != 0) return -1;
    return 0;
}

/* Read the queued epoch into the ring without queueing another (the next request differs). */
static int spec_consume(int fd, u32 tmo)
{
    struct odji_rsp rsp;
    g_spec_pending = 0;
    if (spec_read_hdr(fd, &rsp, tmo) != 0) return -1;
    if (rsp.magic != ODJI_MAGIC || rsp.cmd != g_spec_req.cmd || rsp.len == 0u) return -1;
    __atomic_store_n(&g_bb_pk_iq,    (rsp.status >> 16) & 0xffffu, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_tx_diag,  (rsp.status >> 6)  & 0x3ffu,  __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_overruns, rsp.status & 0x3fu,           __ATOMIC_RELAXED);
    dump_note(__atomic_load_n(&g_bb_wr, __ATOMIC_RELAXED), rsp.status);
    return bulk_read_stream_to_ring(fd, rsp.len, tmo, NULL);
}

/* Read and drop the queued epoch (handle closing after a failure: its samples predate the reset). */
static void spec_discard(int fd)
{
    struct odji_rsp rsp;
    g_spec_pending = 0;
    if (spec_read_hdr(fd, &rsp, 300) != 0 || rsp.magic != ODJI_MAGIC || rsp.len == 0u) return;
    for (u32 left = rsp.len; left > 0u;) { /* stops at 300 ms idle */
        s64 n = bulk_xfer(fd, EP_IN, g_async_buf[0], 65536u, 300u);
        if (n <= 0) break;
        left = ((u64)n >= left) ? 0u : left - (u32)n;
    }
}

static void par_helper_loop(int id)
{
    sc6(SYS_setpriority, 0, 0, (u64)(s64)-10, 0, 0, 0);
    set_rt_fifo(2);
    u32 seen = 0u;
    for (;;) {
        u32 g = __atomic_load_n(&g_par_kick[id], __ATOMIC_ACQUIRE);
        if (g == seen) {
            /* stay hot ~100 us: the next parfor of the strip follows within that, so no futex sleep/wake per dispatch */
            u64 f, t0, t;
            __asm__ volatile("mrs %0, cntfrq_el0\n\tmrs %1, cntvct_el0" : "=r"(f), "=r"(t0));
            do {
                __asm__ volatile("yield\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory");
                g = __atomic_load_n(&g_par_kick[id], __ATOMIC_ACQUIRE);
            } while (g == seen && __atomic_load_n(&g_par_hot, __ATOMIC_RELAXED) && t - t0 < f / 10000u);
            if (g == seen) {
                futex_wait(&g_par_kick[id], seen);
                continue;
            }
        }
        seen = g;
        int total = g_par_rows;
        u32 nhelp = g_par_active;
        cvbs_slice_fn fn = g_par_fn;
        void *ctx = g_par_ctx;
        int y0, y1;
        if (nhelp <= 1u) {
            y0 = total / 2;
            y1 = total;
        } else {
            y0 = (id == 0) ? (total / 3) : ((total * 2) / 3);
            y1 = (id == 0) ? ((total * 2) / 3) : total;
        }
        if (fn && y1 > y0) fn(y0, y1, id + 1, ctx);
        __atomic_store_n(&g_par_done[id], seen, __ATOMIC_RELEASE);
        __asm__ volatile("dmb ish" ::: "memory");
        if (__atomic_load_n(&g_par_waiter, __ATOMIC_ACQUIRE) != 0u) {
            futex_wake(&g_par_done[id], 1u);
        }
    }
}

static void par_helper_0(void) { par_helper_loop(0); }
static void par_helper_1(void) { par_helper_loop(1); }

static u32 g_par_calls, g_par_disp;                 /* telemetry: parfor calls, of them run on helpers */

static void parfor_dispatch(int total_rows, cvbs_slice_fn fn, void *ctx)
{
    g_par_calls++;
    if (!g_par_ok || total_rows < 24) {
        fn(0, total_rows, 0, ctx);
        return;
    }
    u32 nhelp = (total_rows >= 45) ? 2u : 1u;
    g_par_disp++;
    g_par_rows   = total_rows;
    g_par_active = nhelp;
    g_par_fn     = fn;
    g_par_ctx    = ctx;
    __atomic_store_n(&g_par_waiter, 0u, __ATOMIC_RELAXED);
    u32 want[2] = { 0u, 0u };
    for (u32 i = 0u; i < nhelp; i++) {
        want[i] = __atomic_load_n(&g_par_kick[i], __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_par_kick[i], want[i], __ATOMIC_RELEASE);
        futex_wake(&g_par_kick[i], 1u);
    }
    fn(0, (nhelp <= 1u) ? (total_rows / 2) : (total_rows / 3), 0, ctx);
    for (u32 i = 0u; i < nhelp; i++) {
        u32 spin = 0u;
        while (__atomic_load_n(&g_par_done[i], __ATOMIC_ACQUIRE) != want[i]) {
            if (++spin < 200u) {
                __asm__ volatile("yield" ::: "memory");
            } else {
                __atomic_store_n(&g_par_waiter, 1u, __ATOMIC_RELEASE);
                __asm__ volatile("dmb ish" ::: "memory");
                u32 cur = __atomic_load_n(&g_par_done[i], __ATOMIC_ACQUIRE);
                if (cur != want[i]) futex_wait(&g_par_done[i], cur);
                __atomic_store_n(&g_par_waiter, 0u, __ATOMIC_RELAXED);
                spin = 0u;
            }
        }
    }
}

/* Wait with < 133 us precision until g_bb_wr >= target: 1; pause / new epoch: 0; deadline_us passed
 * (0 = none): 2 */
static int bb_wait_for_wr(u64 target, u32 expected_epoch, u64 deadline_us)
{
    for (;;) {
        if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&g_bb_epoch, __ATOMIC_ACQUIRE) != expected_epoch) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 0;
        }
        u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
        if (wr >= target) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 1;
        }
        u32 seq = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_bb_wake_target, target, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        /* Re-check after arming wake_target to eliminate lost-wakeup race */
        if (__atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE) >= target) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&g_bb_epoch, __ATOMIC_ACQUIRE) != expected_epoch) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 0;
        }
        if (deadline_us) {
            u64 t = now_us();
            if (t >= deadline_us) {
                __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
                return 2;
            }
            futex_wait_us(&g_bb_wake_seq, seq, deadline_us - t);
        } else {
            futex_wait(&g_bb_wake_seq, seq);
        }
    }
}

/* Half-precision vector arithmetic (HWCAP_ASIMDHP in AT_HWCAP): the G3's Cortex-A55 has it, an A53 does not.
 * Read once from /proc/self/auxv (no libc). */
static int cpu_has_fp16(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    cached = 0;
    s64 fd = sys_open("/proc/self/auxv", 0, 0);
    if (fd < 0) return 0;
    u64 av[64];
    s64 n = sys_read((int)fd, av, sizeof av);
    sys_close((int)fd);
    for (s64 i = 0; i + 1 < n / 8; i += 2)
        if (av[i] == 16u) { cached = (av[i + 1] & (1u << 10)) ? 1 : 0; break; }   /* AT_HWCAP, HWCAP_ASIMDHP */
    return cached;
}

static void demod_ensure_config(u32 vmode, int reset_demod, u32 ant_sel)
{
    u32 cp_on   = __atomic_load_n(&g_cp_ready, __ATOMIC_ACQUIRE);
    u32 want_fs = (vmode == 1u) ? 7680000u : ((cp_on || g_tg_on) ? 15360000u : 10240000u);
    int deint   = __atomic_load_n(&g_deinterlace, __ATOMIC_RELAXED);
    cvbs_cfg_t c;
    c.fs         = want_fs;
    c.std        = (g_std_override == 1) ? CVBS_NTSC : (g_std_override == 2) ? CVBS_PAL : CVBS_AUTO;
    c.mode       = (vmode == 1u) ? CVBS_MODE_MONO : CVBS_MODE_COLOR;
    c.deint      = deint < 0 ? 0 : deint > 3 ? 3 : deint;
    c.invert     = g_invert_fm;
    c.ntsc_vsign = g_ntsc_vflip ? 1 : -1;
    c.parfor     = g_par_ok ? parfor_dispatch : NULL;
    c.no_tnr     = !g_tnr_on;
    c.preset     = g_preset ? CVBS_PRESET_HYBRID : CVBS_PRESET_QUALITY;
    c.sat_pct    = g_sat_pct;
    c.fp16       = g_fp16_on && cpu_has_fp16();
    if (reset_demod || !g_cv_inited || g_cv_fs != want_fs) {
        cvbs_init(g_cv, &c);
        g_cv_inited = 1;
        g_cv_fs = want_fs;
        g_nolock_streak = 0u;
        g_poor_streak = 0u;
        if (reset_demod) {
            g_locked_ntsc = 0;
            g_pol_locked = 0;
            g_last_good_us = 0ULL;
            for (u32 i = 0u; i < 4u; i++) g_ant_scores[i] = -1000;
            g_ant_probe_idx = 0u;
            g_ant_probe_rem = (ant_sel == 0u) ? 1u : 0u; /* single 4 ms 4-antenna fast diversity probe! */
        }
    } else {
        cvbs_config(g_cv, &c);
    }
    /* Apply forced standard immediately so epochs/static match before the first clean lock. */
    if (g_std_override == 1)      g_locked_ntsc = 1;
    else if (g_std_override == 2) g_locked_ntsc = 0;
}

static s32 compute_rssi_dbm(u32 pk_iq)
{
    if (__atomic_load_n(&g_tg_on, __ATOMIC_RELAXED)) return g_tg_dbm;   /* FAST: s2_tg_radio's estimate */
    s32 gain_atten_db = (g_rf_gain_idx >= 13) ? -5 : ((12 - g_rf_gain_idx) * 2);
    s32 dbm = -112 + approx_20log10(pk_iq * 6u + 1u) - 10 + gain_atten_db;
    if (dbm < -115) dbm = -115;
    if (dbm > -20)  dbm = -20;
    return dbm;
}

/* The decoder's view of the ring: closed holes still in reach, plus one still open at the head. wr is read
 * first: the stream thread records a hole before it publishes the bytes after it, so every hole below wr is
 * seen (a close between the hole loads only shows it twice). */
static cvbs_span_t g_cv_holes[BB_HOLES + 1u];
static void bb_view(cvbs_view_t *v)
{
    const u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
    const u64 op = __atomic_load_n(&g_bb_hole_open, __ATOMIC_ACQUIRE);
    const u32 hn = __atomic_load_n(&g_bb_hole_n, __ATOMIC_ACQUIRE);
    u64 fl = __atomic_load_n(&g_bb_epoch_start_wr, __ATOMIC_ACQUIRE);
    const u64 keep = (u64)(BB_RING_SZ - 65536u);       /* margin against the writer lapping a read */
    if (wr > keep && wr - keep > fl) fl = wr - keep;
    int n = 0;
    for (u32 k = 0u; k < BB_HOLES && k < hn; k++) {
        const u32 h = (hn - 1u - k) % BB_HOLES;
        if (g_bb_holes[h].e <= fl) break;               /* older holes lie further back */
        g_cv_holes[n].s = g_bb_holes[h].s;
        g_cv_holes[n].e = g_bb_holes[h].e;
        n++;
    }
    if (op) { g_cv_holes[n].s = op - 1ULL; g_cv_holes[n].e = wr; n++; }
    v->buf = g_bb_ring;
    v->mask = BB_RING_SZ - 1u;
    v->wr = wr;
    v->floor = fl;
    v->holes = g_cv_holes;
    v->n_holes = n;
}

/* A field still open when its next strip is this late (past the time its last sample was due) closes now, its
 * missing rows concealed: a radio seize stalls the stream for 6 ms, and waiting would show it a field later. */
#define FIELD_LATE_US 2500ULL

/* Decode worker: strips as the stream arrives (cvbs_need / cvbs_step), staged rows to SHM3 as they finish,
 * each field presented when it closes. No lock: static after 120 ms (the last field holds until then). */
static void demod_worker_main(void)
{
    u32 seen_epoch = 0xffffffffu, seen_reset_epoch = 0u, last_vmode = 0xffffffffu;
    int field_rows = 0;           /* rows of the open field already finished */
    int field_poor = 0;           /* its strips that coasted on the grid or slipped */
    u32 conc_seen = 0u;
    u64 epoch_us = 0ULL, snow_us = 0ULL;
    u32 snow_n = 0u;
    /* [perf], over 128 fields */
    u32 p_fields = 0u, p_steps = 0u, p_late = 0u, p_conc = 0u, p_err[8] = { 0u };
    u64 p_dec_us = 0ULL, p_ren_us = 0ULL, p_arr_us = 0ULL;
    u32 p_arr_n = 0u;
    u64 p_q_us = 0ULL;   /* stream ahead of the decoder when it starts the closing step */
    u64 step_need = 0ULL;

    sc6(SYS_setpriority, 0, 0, (u64)(s64)-10, 0, 0, 0); /* high demod priority below USB3 reaper (-16) */
    set_rt_fifo(2);

    for (;;) {
        if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_bb_paused, 1u, __ATOMIC_RELEASE);
            g_stage_open = 0;
            field_rows = 0;
            u32 wseq = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_ACQUIRE);
            if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
                !__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE)) {
                futex_wait(&g_bb_wake_seq, wseq);
            }
            continue;
        }
        __atomic_store_n(&g_bb_paused, 0u, __ATOMIC_RELEASE);

        u32 cur_epoch = __atomic_load_n(&g_bb_epoch, __ATOMIC_ACQUIRE);
        u32 cur_vmode = __atomic_load_n(&g_bb_vmode, __ATOMIC_ACQUIRE);
        u32 cur_ant   = __atomic_load_n(&g_bb_ant,   __ATOMIC_RELAXED);
        u32 cur_chain = __atomic_load_n(&g_bb_chain, __ATOMIC_RELAXED);
        u32 cur_freq  = __atomic_load_n(&g_bb_freq,  __ATOMIC_RELAXED);
        u32 cur_band  = __atomic_load_n(&g_bb_band,  __ATOMIC_RELAXED);
        u32 cur_ch    = __atomic_load_n(&g_bb_ch,    __ATOMIC_RELAXED);
        u32 cur_pk    = __atomic_load_n(&g_bb_pk_iq, __ATOMIC_RELAXED);
        u32 cur_reset_ep = __atomic_load_n(&g_bb_reset_epoch, __ATOMIC_ACQUIRE);
        int do_reset     = (cur_reset_ep != seen_reset_epoch) ? 1 : 0;
        if (do_reset) seen_reset_epoch = cur_reset_ep;
        (void)cur_chain;

        if (cur_epoch != seen_epoch || cur_vmode != last_vmode || do_reset) {
            /* new stream epoch (retune, antenna, mode): positions before it are another signal */
            seen_epoch = cur_epoch;
            last_vmode = cur_vmode;
            g_stage_open = 0;
            field_rows = 0;
            field_poor = 0;
            epoch_us = now_us();
            demod_ensure_config(cur_vmode, do_reset, cur_ant);
            cvbs_reset(g_cv);
        } else {
            demod_ensure_config(cur_vmode, 0, cur_ant);
        }

        int late = 0;
        const u64 need = cvbs_need(g_cv);
        step_need = need;
        if (need) {
            const u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
            if (wr < need) {
                u64 dl = 0ULL;
                if (field_rows > 0) dl = now_us() + (need - wr) * 1000000ULL / g_cv_fs + FIELD_LATE_US;
                int w = bb_wait_for_wr(need, seen_epoch, dl);
                if (w == 0) continue;
                late = (w == 2);
            }
        }

        cvbs_out_t o;
        const u64 t0 = now_us();
        const u64 wr_at_step = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
        if (late) {
            cvbs_close_field(g_cv, &o);
            p_late++;
        } else {
            cvbs_view_t v;
            bb_view(&v);
            __atomic_store_n(&g_par_hot, 1u, __ATOMIC_RELAXED);
            cvbs_step(g_cv, &v, &o);
            __atomic_store_n(&g_par_hot, 0u, __ATOMIC_RELAXED);
        }
        const u64 t1 = now_us();
        p_dec_us += t1 - t0;
        p_steps++;
        p_err[o.err & 7]++;
        if (o.err == CVBS_E_WEAK || o.err == CVBS_E_SLIP) field_poor++;
        const cvbs_stats_t *st = cvbs_stats(g_cv);

        if (o.locked) {
            g_fill_byte = (u32)cvbs_fill_byte(g_cv);
            g_locked_ntsc = (st->std == CVBS_NTSC && g_std_override != 2) ? 1 : 0;
            g_last_good_us = t1;
            g_nolock_streak = 0u;
            g_pol_locked = 1;
        }

        if (o.field_done) {
            int rows = 0;
            cvbs_field(g_cv, &rows, NULL);
            const u32 conc = st->rows_concealed - conc_seen;
            conc_seen = st->rows_concealed;
            p_conc += conc;
            const u32 hs = (rows > 0 && conc < (u32)rows) ? 100u - 100u * conc / (u32)rows : 0u;
            const s32 dbm = compute_rssi_dbm(cur_pk);
            const u32 clk = (u32)(st->click_rate * 1000.0f);
            g_pipe_dbm = dbm;
            g_pipe_hsync = hs;
            g_last_pk_iq = cur_pk;
            __atomic_store_n(&g_pipe_click_x1000, clk, __ATOMIC_RELAXED);
            g_on_time_ref = !late;
            const u32 fnum = ++g_pipe_frames;
            const u64 r0 = now_us();
            render_live_video_canvas(cur_freq, BAND_NAMES[cur_band], cur_ch, dbm, cur_ant, hs,
                                     ++g_shm_seq_counter, 1, NULL, 0u);
            const u64 r1 = now_us();
            p_ren_us += r1 - r0;
            const u64 arr = (!late && step_need) ? bb_arrival_us(step_need) : 0ULL;   /* field's last samples in */
            if (arr && r1 >= arr && r1 - arr < 200000ULL) {
                p_arr_us += r1 - arr; p_arr_n++;
                if (wr_at_step > step_need) p_q_us += (wr_at_step - step_need) * 1000000ULL / g_cv_fs;
            }
            g_field_seq++;
            g_stage_open = 0;
            if (fnum == 1u || (fnum & 15u) == 0u)
                write_analog_status(1, dbm, fnum, (u32)((r1 - g_pipe_t_start) / 1000000ULL));

            /* AUTO diversity: a run of poor fields (coasted / slipped strips, or clicks) asks the stream thread
             * for a 4 ms probe of all chains */
            const int bad = field_poor > 0 || clk >= 35u;
            if (cur_ant == 0u && g_ant_probe_rem == 0u && bad && cur_pk >= 15u && cur_pk < 850u) {
                if (++g_poor_streak >= 10u) {
                    u64 last_p = __atomic_load_n(&g_last_div_probe_us, __ATOMIC_RELAXED);
                    if (last_p == 0ULL || r1 - last_p >= __atomic_load_n(&g_probe_gap_us, __ATOMIC_RELAXED)) {
                        g_poor_streak = 0u;
                        __atomic_store_n(&g_last_div_probe_us, r1, __ATOMIC_RELAXED);
                        g_ant_probe_rem = 1u;
                    } else {
                        g_poor_streak = 5u;
                    }
                }
            } else if (!bad) {
                g_poor_streak = 0u;
            }
            field_rows = 0;
            field_poor = 0;

            if (++p_fields >= 128u) {
                char pb[512], *pp = pb;
                __atomic_store_n(&g_st_dec_us, (u32)(p_dec_us / p_fields), __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_conc_pct, (u32)((u64)p_conc * 100u / ((u64)p_fields * (u64)(rows > 0 ? rows : 1))), __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_fp16, (u32)(g_fp16_on && cpu_has_fp16()), __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_chain, cur_chain, __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_dual_fb, (u32)(g_dual_fallback ? 1 : 0), __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_valid, 1u, __ATOMIC_RELAXED);
                pp = buf_str(pp, "[perf] mode=V10 vm="); pp = buf_u64(pp, (u64)cur_vmode); pp = buf_str(pp, " fp16="); pp = buf_u64(pp, (u64)(g_fp16_on && cpu_has_fp16())); pp = buf_str(pp, " preset="); pp = buf_u64(pp, (u64)g_preset);
                pp = buf_str(pp, " std="); pp = buf_str(pp, st->std == CVBS_PAL ? "PAL" : "NTSC");
                pp = buf_str(pp, " il="); pp = buf_u64(pp, (u64)st->interlaced);
                pp = buf_str(pp, " clr="); pp = buf_u64(pp, (u64)st->color);
                pp = buf_str(pp, " di="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_deinterlace, __ATOMIC_RELAXED));
                pp = buf_str(pp, " ant="); pp = buf_str(pp, ant_chain_name(cur_chain));
                pp = buf_str(pp, " fps="); pp = buf_u64(pp, (u64)g_live_fps);
                pp = buf_str(pp, " dec_us="); pp = buf_u64(pp, p_dec_us / p_fields);
                pp = buf_str(pp, " steps="); pp = buf_u64(pp, (u64)p_steps);
                pp = buf_str(pp, " par="); pp = buf_u64(pp, (u64)g_par_calls); pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)g_par_disp);
                pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)g_par_ok);
                pp = buf_str(pp, " ren_us="); pp = buf_u64(pp, p_ren_us / p_fields);
                pp = buf_str(pp, " arr2buf_us="); pp = buf_u64(pp, p_arr_n ? p_arr_us / p_arr_n : 0ULL);
                pp = buf_str(pp, " q_us="); pp = buf_u64(pp, p_arr_n ? p_q_us / p_arr_n : 0ULL);
                pp = buf_str(pp, " late="); pp = buf_u64(pp, (u64)p_late);
                pp = buf_str(pp, " conc%="); pp = buf_u64(pp, (u64)p_conc * 100u / ((u64)p_fields * (u64)(rows > 0 ? rows : 1)));
                pp = buf_str(pp, " err=");
                for (int i = 0; i < 8; i++) { if (i) *pp++ = ','; pp = buf_u64(pp, (u64)p_err[i]); }
                pp = buf_str(pp, " clk="); pp = buf_u64(pp, (u64)clk);
                pp = buf_str(pp, " burst%="); pp = buf_u64(pp, (u64)(st->burst * 100.0f));
                pp = buf_str(pp, " L="); pp = buf_u64(pp, (u64)(st->line_len * 1000.0));
                pp = buf_str(pp, " reacq="); pp = buf_u64(pp, (u64)st->reacq);
                pp = buf_str(pp, " slips="); pp = buf_u64(pp, (u64)st->slips);
                pp = buf_str(pp, " holes="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_hole_n, __ATOMIC_RELAXED));
                pp = buf_str(pp, " ovr="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_overruns, __ATOMIC_RELAXED));
                u32 txd = __atomic_load_n(&g_bb_tx_diag, __ATOMIC_RELAXED);
                pp = buf_str(pp, " dup="); pp = buf_u64(pp, (u64)((txd >> 9) & 1u));
                pp = buf_str(pp, " txw="); pp = buf_u64(pp, (u64)((txd >> 6) & 7u));
                pp = buf_str(pp, " m7lag_us="); pp = buf_u64(pp, (u64)(txd & 63u) * 250u);
                pp = buf_str(pp, " pf="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_iq_pref, __ATOMIC_RELAXED));
                pp = buf_str(pp, " cp="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_cp_ready, __ATOMIC_RELAXED));
                pp = buf_str(pp, " usb_ms="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_usb_ms, __ATOMIC_RELAXED));
                *pp++ = '\n';
                sys_write(1, pb, (size_t)(pp - pb));
                p_fields = p_steps = p_late = p_conc = 0u;
                for (int i = 0; i < 8; i++) p_err[i] = 0u;
                p_dec_us = p_ren_us = p_arr_us = 0ULL;
                p_arr_n = 0u;
                p_q_us = 0ULL;
            }
        } else if (o.rows_to > o.rows_from) {
            field_rows = o.rows_to;
            video_stage_rows(o.rows_to);
        }

        if (!o.locked) {
            /* no lock for a while: static, AUTO diversity probe, I/Q pre-filter (g_nolock_streak ~ fields) */
            const u64 since = g_last_good_us > epoch_us ? g_last_good_us : epoch_us;
            const u64 lost_us = t1 > since ? t1 - since : 0ULL;
            const u32 nl = lost_us >= 20000000ULL ? 1000u : (u32)(lost_us / 20000ULL);
            const s32 dbm = compute_rssi_dbm(cur_pk);
            g_pipe_dbm = dbm;
            g_pipe_hsync = 0u;
            if (cur_pk >= 15u && cur_pk < 850u) {
                if (nl >= 8u && g_nolock_streak < 8u)   /* lock just lost: re-probe in 2.5 s, not up to 10 s */
                    __atomic_store_n(&g_probe_gap_us, 2500000ULL, __ATOMIC_RELAXED);
                g_nolock_streak = nl;
                if (cur_ant == 0u && g_ant_probe_rem == 0u && nl >= 8u) {
                    u64 last_p = __atomic_load_n(&g_last_div_probe_us, __ATOMIC_RELAXED);
                    if (last_p == 0ULL || t1 - last_p >= __atomic_load_n(&g_probe_gap_us, __ATOMIC_RELAXED)) {
                        __atomic_store_n(&g_last_div_probe_us, t1, __ATOMIC_RELAXED);
                        g_ant_probe_rem = 1u;
                    }
                }
            }
            if (lost_us > 120000ULL && t1 - snow_us >= 33000ULL) {   /* ~30 FPS static keeps the E3T cool */
                snow_us = t1;
                u32 fnum = ++g_pipe_frames;
                render_live_video_band(cur_freq, BAND_NAMES[cur_band], cur_ch, dbm, cur_ant, 0u,
                                       ++g_shm_seq_counter, 0, (const s8 *)g_bb_ring, BB_RING_SZ);
                if ((++snow_n & 15u) == 1u)
                    write_analog_status(dbm > -80 ? 1 : 0, dbm, fnum, (u32)((t1 - g_pipe_t_start) / 1000000ULL));
            }
        }
    }
}

static void pipe_drain(void)
{
    bb_pause_worker();
}

static void dvr_write_all(int fd, const void *buf, size_t len)
{
    const u8 *p = (const u8 *)buf;
    size_t rem = len;
    while (rem > 0u) {
        s64 n = sys_write(fd, p, rem);
        if (n <= 0) break;
        p += (size_t)n;
        rem -= (size_t)n;
    }
}

static int dir_exists(const char *path)
{
    s64 fd = sys_open(path, O_RDONLY, 0);
    if (fd >= 0) { sys_close((int)fd); return 1; }
    return 0;
}

static int dvr_open_clip(char path_out[128])
{
    const char *roots[4];
    int n_roots = 0;
    if (dir_exists("/mnt/media_rw/sdcard0/DCIM")) {
        sys_mkdir("/mnt/media_rw/sdcard0/DCIM/AnalG3N", 0775);
        roots[n_roots++] = "/mnt/media_rw/sdcard0/DCIM/AnalG3N";
    }
    if (dir_exists("/sdcard/DCIM")) {
        sys_mkdir("/sdcard/DCIM/AnalG3N", 0775);
        roots[n_roots++] = "/sdcard/DCIM/AnalG3N";
    }
    if (dir_exists("/mnt/media_rw/emulated/DCIM")) {
        sys_mkdir("/mnt/media_rw/emulated/DCIM/AnalG3N", 0775);
        roots[n_roots++] = "/mnt/media_rw/emulated/DCIM/AnalG3N";
    }
    sys_mkdir(ODJI_DIR "/dvr", 0775);
    roots[n_roots++] = ODJI_DIR "/dvr";

    for (int ri = 0; ri < n_roots; ri++) {
        for (u32 num = 1u; num <= 9999u; num++) {
            char *p = path_out;
            p = buf_str(p, roots[ri]);
            p = buf_str(p, "/AnalG3N_");
            *p++ = (char)('0' + ((num / 1000u) % 10u));
            *p++ = (char)('0' + ((num / 100u)  % 10u));
            *p++ = (char)('0' + ((num / 10u)   % 10u));
            *p++ = (char)('0' + (num % 10u));
            p = buf_str(p, ".avi");
            s64 fd = sys_open(path_out, O_WRONLY | O_CREAT | O_EXCL, 0664);
            if (fd >= 0) {
                dvr_u8 hdr[DVR_AVI_HDR_SIZE];
                dvr_build_avi_header(hdr, CANVAS_W, CANVAS_H, 38u, 0u, 0u, 0u);
                dvr_write_all((int)fd, hdr, sizeof(hdr));
                return (int)fd;
            }
            /* If root itself is missing/unwritable (ENOENT=-2, EROFS=-30, EACCES=-13), try fallback */
            if (fd == -2 || fd == -13 || fd == -30) break;
        }
    }
    return -1;
}

static void dvr_flush_clip(int fd, u32 nframes, u32 movi_bytes, u64 start_us, int write_idx1)
{
    if (fd < 0) return;
    u64 dt_us = (now_us() > start_us) ? (now_us() - start_us) : 1000000ULL;
    u32 fps = (nframes > 4u && dt_us > 250000ULL)
                  ? (u32)(((u64)nframes * 1000000ULL + (dt_us >> 1)) / dt_us)
                  : 38u;
    if (fps < 10u) fps = 10u;
    if (fps > 60u) fps = 60u;

    u32 idx1_total = 0u;
    if (write_idx1 && nframes > 0u) {
        u32 idx_payload = nframes * 16u;
        dvr_u8 ih[8];
        dvr_fourcc(ih, 'i','d','x','1');
        dvr_le32(ih + 4, idx_payload);
        sys_lseek(fd, 0, SEEK_END);
        dvr_write_all(fd, ih, 8u);
        for (u32 i = 0u; i < nframes; i++) {
            dvr_u8 e[16];
            dvr_fourcc(e, '0','0','d','c');
            dvr_le32(e + 4, 0x10u); /* AVIIF_KEYFRAME */
            dvr_le32(e + 8, g_dvr_idx[i].offset);
            dvr_le32(e + 12, g_dvr_idx[i].size);
            dvr_write_all(fd, e, 16u);
        }
        idx1_total = 8u + idx_payload;
    }

    dvr_u8 hdr[DVR_AVI_HDR_SIZE];
    dvr_build_avi_header(hdr, CANVAS_W, CANVAS_H, fps, nframes, movi_bytes, idx1_total);
    sys_lseek(fd, 0, SEEK_SET);
    dvr_write_all(fd, hdr, sizeof(hdr));
    sys_lseek(fd, 0, SEEK_END);
}

static void dvr_worker_main(void)
{
    sc6(SYS_setpriority, 0, 0, (u64)(s64)4, 0, 0, 0); /* strict background priority: never stall USB3/demod */
    int dfd = -1;
    u32 nframes = 0u;
    u32 movi_bytes = 0u;
    u64 clip_start = 0ULL;
    char clip_path[128];
    clip_path[0] = 0;

    for (;;) {
        int want = __atomic_load_n(&g_dvr_want, __ATOMIC_ACQUIRE);
        if (want && dfd < 0) {
            dfd = dvr_open_clip(clip_path);
            if (dfd >= 0) {
                nframes = 0u;
                movi_bytes = 0u;
                clip_start = now_us();
                g_dvr_start_us = clip_start;
                g_dvr_frames = 0u;
                __atomic_store_n(&g_dvr_rd, __atomic_load_n(&g_dvr_wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
                __atomic_store_n(&g_dvr_recording, 1, __ATOMIC_RELEASE);
                char m[180], *mp = m;
                mp = buf_str(mp, "[dvr] recording started: ");
                mp = buf_str(mp, clip_path); *mp++ = '\n';
                sys_write(1, m, (size_t)(mp - m));
            } else {
                __atomic_store_n(&g_dvr_want, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_dvr_recording, 0, __ATOMIC_RELEASE);
                err_str("[dvr] failed to open recording clip\n");
            }
        } else if (!want && dfd >= 0) {
            __atomic_store_n(&g_dvr_recording, 0, __ATOMIC_RELEASE);
            dvr_flush_clip(dfd, nframes, movi_bytes, clip_start, 1);
            sys_close(dfd);
            dfd = -1;
            char m[180], *mp = m;
            mp = buf_str(mp, "[dvr] recording saved: ");
            mp = buf_str(mp, clip_path);
            mp = buf_str(mp, " frames="); mp = buf_u64(mp, nframes); *mp++ = '\n';
            sys_write(1, m, (size_t)(mp - m));
        }

        if (dfd < 0) {
            sleep_ms(50);
            continue;
        }

        u32 rd = __atomic_load_n(&g_dvr_rd, __ATOMIC_RELAXED);
        u32 wr = __atomic_load_n(&g_dvr_wr, __ATOMIC_ACQUIRE);
        if (rd == wr) {
            sleep_ms(5);
            continue;
        }

        dvr_u32 jsz = dvr_encode_jpeg_argb(g_dvr_ring[rd & 1u], CANVAS_W, CANVAS_H,
                                           g_dvr_jpg, DVR_JPEG_CAP);
        __atomic_store_n(&g_dvr_rd, rd + 1u, __ATOMIC_RELEASE);
        if (jsz > 0u) {
            dvr_u8 chdr[8];
            dvr_fourcc(chdr, '0','0','d','c');
            dvr_le32(chdr + 4, jsz);
            if (nframes < DVR_MAX_FRAMES) {
                g_dvr_idx[nframes].offset = 4u + movi_bytes;
                g_dvr_idx[nframes].size   = jsz;
            }
            dvr_write_all(dfd, chdr, 8u);
            dvr_write_all(dfd, g_dvr_jpg, jsz);
            if (jsz & 1u) {
                dvr_u8 z = 0u;
                dvr_write_all(dfd, &z, 1u);
            }
            movi_bytes += 8u + ((jsz + 1u) & ~1u);
            nframes++;
            g_dvr_frames = nframes;

            if ((nframes % 60u) == 0u) {
                dvr_flush_clip(dfd, nframes, movi_bytes, clip_start, 0);
            }
            if (nframes >= DVR_MAX_FRAMES || movi_bytes >= (1u << 30)) {
                /* Auto-rotate to the next clip at ~15 min or 1 GB (u32 AVI offsets, FAT32) */
                dvr_flush_clip(dfd, nframes, movi_bytes, clip_start, 1);
                sys_close(dfd);
                dfd = -1;
            }
        }
    }
}

/* ---- Main entry point ---- */
int c_main(int argc, char **argv)
{
    sys_mkdir(ODJI_DIR, 0777);
    load_saved_scan_results();

    int mode_scan_once = 0;
    int scan_all = 0;
    const char *ppm_out = NULL;

    for (int i = 1; i < argc; i++) {
        if (streq(argv[i], "--scan-once")) {
            mode_scan_once = 1;
            if (i + 1 < argc && streq(argv[i + 1], "all")) { scan_all = 1; i++; }
            else if (i + 1 < argc && streq(argv[i + 1], "common")) { scan_all = 0; i++; }
        } else if (streq(argv[i], "--invert") && i + 1 < argc) {
            g_invert_fm = parse_dec(argv[++i]) ? 1 : 0;
        } else if (streq(argv[i], "--aspect") && i + 1 < argc) {
            const char *a = argv[++i];
            g_aspect_16_9 = (starts_with(a, "16")) ? 1 : 0;
        } else if (streq(argv[i], "--ppm") && i + 1 < argc) {
            ppm_out = argv[++i];
        } else if (streq(argv[i], "--version")) {
            out_str("AnalG3N v" ANALG3N_VERSION "\n");
            return 0;
        } else if (streq(argv[i], "--help") || streq(argv[i], "-h")) {
            out_str("Usage: s2_sdr_daemon [--daemon | --scan-once [common|all]] [--aspect 4:3|16:9] [--invert 0|1] [--ppm file] [--version]\n");
            return 0;
        }
    }
    out_str("[sdr] AnalG3N v" ANALG3N_VERSION " s2_sdr_daemon\n");

    /* Snapshot current analog.cmd EOF BEFORE any USB probe so commands arriving during startup are never lost */
    sdr_cmd_cursor cmd_cur = { 0, 0 };
    {
        s64 cfd = sys_open(PATH_ANALOG_CMD, O_RDONLY, 0);
        if (cfd >= 0) {
            sdr_cmd_tail((int)cfd, &cmd_cur);
            sys_close((int)cfd);
        }
    }

    int fd = -1;
    struct odji_rsp rsp;
    if (mode_scan_once) {
        if (ensure_analog_rf(&fd) != 0) {
            err_str("ERROR: Sparrow2 volatile Analog RF not available\n");
            return 1;
        }
    } else {
        /* Daemon mode starts cleanly in DIGITAL standby even on stock unhooked Sparrow2! */
        probe_hook_live(&fd);
    }

    u64 t_start = now_us();

    /* Mode 1: One-shot live 5 GHz hardware channel scan + canvas snapshot */
    if (mode_scan_once) {
        u32 bb = 4, bc = 4; s32 bdb = -100;
        run_live_scan(fd, scan_all, &bb, &bc, &bdb);
        /* Tune to best channel and capture 1 live spectrum frame */
        u32 nf = mhz_to_nf(BAND_FREQ[bb][bc]);
        u32 tres[2] = {0};
        s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
        u32 hsync = 0;
        int cvbs_ok = 0;
        if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x0003c000u, 0x0cu, 0xffffu,
                   &rsp, g_iq_buf, sizeof(g_iq_buf), 4000) == 0) {
            bdb = process_iq_frame(g_iq_buf, rsp.len, 0u, 0, &hsync, &cvbs_ok);
        }
        render_canvas(1u, BAND_FREQ[bb][bc], BAND_NAMES[bb], bc + 1u, bdb, 0u, hsync, 1u);
        if (ppm_out) save_canvas_ppm(ppm_out);
        write_analog_status(bdb > -80 ? 1 : 0, bdb, 1u, (u32)((now_us() - t_start) / 1000000ULL));
        close_sparrow2_bulk10(fd);
        return 0;
    }

    /* Mode 3: Full continuous background daemon bridging menu.cmd + analog.cmd <-> Sparrow2 */
    sc6(SYS_setpriority, 0, 0, (u64)(s64)-16, 0, 0, 0); /* top USB3 URB reaper priority -> zero Sparrow2 SHARERAM overruns! */
    set_rt_fifo(3); /* above the demod: short bursts that keep URBs and the M7 TX ring flowing */
    out_str("s2_sdr_daemon online (standalone Analog Source <-> stock DJI O4 Digital)\n");
    int cur_mode = 0;      /* 0=digital, 1=analog */
    u32 cur_freq = 5806u;
    u32 cur_band = 4u;
    u32 cur_ch   = 5u;
    u32 cur_ant  = 0u;
    u32 last_tuned_nf = 0u;
    s32 cur_dbm  = -105;
    u32 frames   = 0u;
    u32 hsync    = 0u;
    load_analog_conf(&cur_band, &cur_ch, &cur_freq, &cur_ant);
    PUBLISH_TUNED_CH();
    write_analog_status(0, cur_dbm, 0u, 0u);
    g_pipe_t_start = t_start;
    int pipe_pending_reset = 0;
    u64 last_recov_us = 0ULL;
    u32 recov_fast_tries = 0u;
    u32 dead_streak = 0u; /* stream failures since the last good epoch (radio alive but not streaming) */
    u32 dup_streak = 0u;
    u32 dup_fix_tries = 0u;
    u64 last_dup_fix_us = 0ULL;
    int p0_ok = (spawn_worker_thread(par_helper_0, g_par_stack[0] + sizeof(g_par_stack[0]), CLONE_THREAD_FLAGS) > 0);
    int p1_ok = (spawn_worker_thread(par_helper_1, g_par_stack[1] + sizeof(g_par_stack[1]), CLONE_THREAD_FLAGS) > 0);
    g_par_ok = (p0_ok && p1_ok) ? 1 : 0;
    int worker_ok = (spawn_worker_thread(demod_worker_main, g_worker_stack + sizeof(g_worker_stack), CLONE_THREAD_FLAGS) > 0);
    if (!worker_ok) err_str("s2_sdr_daemon: decode worker thread failed to start, analog shows static only\n");
    g_dvr_thread_ok = (spawn_worker_thread(dvr_worker_main, g_dvr_stack + sizeof(g_dvr_stack), CLONE_THREAD_FLAGS) > 0);
    __atomic_store_n(&g_aux_ok,
                     spawn_worker_thread(aux_worker_main, g_aux_stack + sizeof(g_aux_stack), CLONE_THREAD_FLAGS) > 0,
                     __ATOMIC_RELEASE);

    for (;;) {
        /* 1. Check /data/local/tmp/odji/menu.cmd (from native "ODJI" sidebar entry via mod_menu_inject) */
        {
            char mbuf[64];
            s64 mfd = sys_open(PATH_MENU_CMD, O_RDONLY, 0);
            if (mfd >= 0) {
                s64 mn = sys_read((int)mfd, mbuf, sizeof(mbuf) - 1);
                sys_close((int)mfd);
                sys_unlink(PATH_MENU_CMD);
                if (mn > 0) {
                    mbuf[mn] = 0;
                    if (starts_with(mbuf, "analog") || starts_with(mbuf, "open")) {
                        s64 tfd = sys_open(PATH_ANALOG_ON, O_WRONLY | O_CREAT | O_TRUNC, 0666);
                        if (tfd >= 0) sys_close((int)tfd);
                    } else if (starts_with(mbuf, "close")) {
                        sys_unlink(PATH_ANALOG_ON);
                    } else if (starts_with(mbuf, "status")) {
                        write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                            (u32)((now_us() - t_start) / 1000000ULL));
                    }
                }
            }
        }

        if (g_dump_buf && g_dump_len >= g_dump_cap) {
            /* Full: header {"BBD1", ver, data_len, ring pos of byte 0, n_events, vmode, ntsc, 0},
             * then n_events x {ring pos, M7 status (0xffffffff = worker epoch reset), t_us}, then data. */
            u32 hdr[10] = { 0x31444242u, 1u, (u32)g_dump_len, (u32)(g_dump_len >> 32),
                            (u32)g_dump_wr0, (u32)(g_dump_wr0 >> 32), g_dump_nev,
                            (u32)g_video_mode, (u32)g_locked_ntsc, 0u };
            s64 dfd = sys_open(PATH_BBDUMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (dfd >= 0) {
                dvr_write_all((int)dfd, hdr, sizeof(hdr));
                dvr_write_all((int)dfd, g_dump_ev, (size_t)g_dump_nev * 24u);
                dvr_write_all((int)dfd, g_dump_buf, (size_t)g_dump_len);
                sys_close((int)dfd);
            }
            sys_munmap(g_dump_buf, (size_t)g_dump_cap);
            g_dump_buf = NULL;
            out_str(dfd >= 0 ? "[bbdump] saved " PATH_BBDUMP "\n" : "[bbdump] open failed\n");
        }

        /* 2. Check /data/local/tmp/odji/analog.cmd for new complete lines (sdr_command_reader.h) */
        {
            static char cbuf[16384];
            s64 cfd = sys_open(PATH_ANALOG_CMD, O_RDONLY, 0);
            if (cfd >= 0) {
                s64 cn = sdr_cmd_read((int)cfd, &cmd_cur, cbuf, sizeof(cbuf));
                sys_close((int)cfd);
                if (cn > 0) {
                    char *line = cbuf;
                    while (*line) {
                        char *nl = line;
                        while (*nl && *nl != '\n' && *nl != '\r') nl++;
                        char saved = *nl;
                        *nl = 0;
                        if (starts_with(line, "set-mode analog")) {
                            /* Parse "set-mode analog [band X ch N freq FFFF] [nf 0xXXXX]" */
                            int had_freq = 0;
                            const u32 old_band = cur_band, old_ch = cur_ch, old_freq = cur_freq;
                            const char *fp = line;
                            while (*fp && !starts_with(fp, "freq ")) fp++;
                            if (starts_with(fp, "freq ")) { cur_freq = (u32)parse_dec(fp + 5); had_freq = 1; }
                            const char *bp = line;
                            while (*bp && !starts_with(bp, "band ")) bp++;
                            if (starts_with(bp, "band ")) {
                                for (u32 bi = 0; bi < 11u; bi++)
                                    if (BAND_NAMES[bi][0] == bp[5]) cur_band = bi;
                            }
                            const char *cp = line;
                            while (*cp && !starts_with(cp, "ch ")) cp++;
                            if (starts_with(cp, "ch ")) cur_ch = (u32)parse_dec(cp + 3);
                            const char *np = line;
                            while (*np && !starts_with(np, "nf ")) np++;
                            g_nf_override = starts_with(np, "nf ") ? parse_hex(np + 3) : 0u;
                            if (!had_freq && !g_nf_override) {
                                /* Reload saved band/channel/aspect/antenna from analog.conf (e.g. Switch Aircraft) */
                                load_analog_conf(&cur_band, &cur_ch, &cur_freq, &cur_ant);
                            }

                            /* Untunable channel (mhz_to_nf == 0): keep the previous one */
                            if (!g_nf_override && !mhz_to_nf(cur_freq)) { cur_band = old_band; cur_ch = old_ch; cur_freq = old_freq; }
                            PUBLISH_TUNED_CH();  /* status/menu reflect the requested channel even during recovery */
                            int was_analog = (cur_mode == 1);
                            int fresh = !was_analog || fd < 0; /* radio not yet set up for this mode */
                            /* Already analog with a live fd (menu Apply): skip the probe, its 100 ms drain
                             * laps the warm ring. The stream loop detects a dead link. */
                            if (0 && g_preset == 2) {
                                /* Legacy external s2_tg_radio disabled: FAST now uses AnalG3N's
                                 * Sparrow2 CP offload directly (half the E3T CPU, instant switch). */
                                if (fd >= 0) { close_sparrow2_bulk10(fd); fd = -1; g_usb_2k_framing = 0; }
                                if (!g_tg_on || __atomic_load_n(&g_bb_freq, __ATOMIC_RELAXED) != cur_freq) {
                                    if (!was_analog) sys_unlink(PATH_ANALOG_ON);   /* the load takes seconds */
                                    g_tg_retry_us = (tg_start(cur_freq, cur_band, cur_ch, cur_ant) == 0) ? 0ULL : now_us();
                                }
                                cur_mode = 1;
                                write_analog_status(0, cur_dbm, frames, (u32)((now_us() - t_start) / 1000000ULL));
                            } else if (!fresh || ensure_analog_rf(&fd) == 0) {
                                u32 rb = 0, tres[2] = {0};
                                /* Already analog (menu apply re-sends this line): SET_BW stops the
                                 * warm DMA on the M7, a sample gap the worker is never told about. */
                                if (fresh) s2_cmd(fd, CMD_SET_BW, 4u, 0, 0, 0, &rsp, &rb, 4u, 3000);
                                /* On fresh Switch-Aircraft / Analog entry without explicit freq,
                                 * check if current channel has carrier; if empty, auto-lock R1-R8 (~0.35s)! */
                                if (!was_analog && !had_freq && !g_nf_override) {
                                    u32 cur_nf = mhz_to_nf(cur_freq);
                                    u32 sres[8] = {0};
                                    u32 cur_rms = 0;
                                    if (cur_nf && s2_cmd(fd, CMD_SCAN_CH, cur_nf, 0x0003c000u, 0, 0,
                                                         &rsp, sres, sizeof(sres), 2500) == 0) {
                                        cur_rms = sres[4] > sres[6] ? sres[4] : sres[6];
                                    }
                                    if (cur_rms < 1000u) {
                                        quick_scan_raceband(fd, &cur_band, &cur_ch, &cur_freq);
                                        PUBLISH_TUNED_CH();
                                    }
                                }
                                u32 nf = g_nf_override ? g_nf_override : mhz_to_nf(cur_freq);
                                if (nf && !g_nf_override && g_finetune_nf != 0) {
                                    u32 fnf = (u32)((s32)nf + g_finetune_nf);
                                    if (fnf >= 0x08ecu && fnf <= 0x0adfu) nf = fnf;
                                }
                                if (nf) {
                                    if (fresh || nf != last_tuned_nf) {
                                        int trc = s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                        if (fresh) {
                                            /* Force clean bw=5->4 RXDFE DMA clock transition -> locks 0x0c in dup=0! */
                                            set_bw4_clean(fd);
                                            trc = s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                            dup_streak = 0u;
                                            dup_fix_tries = 0u;
                                            dead_streak = 0u;
                                            g_dual_fallback = g_dual_crashed;
                                            if (g_rf_gain_mode != 0 && g_rf_gain_idx >= 0 && g_rf_gain_idx <= 13 && g_rf_gain_idx != 12) {
                                                apply_rf_gain_idx(fd, g_rf_gain_idx);
                                            }
                                        }
                                        last_tuned_nf = nf;
                                        if (trc != 0) {
                                            /* Not sent (s2_cmd first reads a queued epoch; that read
                                             * failed): the link state is unknown. Recovery re-opens
                                             * and tunes to last_tuned_nf. */
                                            close_sparrow2_bulk10(fd);
                                            fd = -1;
                                            g_usb_2k_framing = 0;
                                        }
                                        pipe_pending_reset = 1;
                                        g_ant_probe_idx = 0u;
                                        g_ant_probe_rem = (cur_ant == 0u) ? 1u : 0u;
                                        g_probe_gap_us = 2500000ULL;
                                        mset(g_psd_peak, 0, sizeof(g_psd_peak));
                                    }
                                    cur_mode = 1;
                                    /* Only auto-close menu on fresh Digital -> Analog transition; keep open when tuning! */
                                    if (!was_analog) {
                                        sys_unlink(PATH_ANALOG_ON);
                                    }
                                    write_analog_status(0, cur_dbm, frames, (u32)((now_us() - t_start) / 1000000ULL));
                                    char smsg[96], *sp = smsg;
                                    sp = buf_str(sp, "s2_sdr_daemon: analog RX streaming active on ");
                                    sp = buf_str(sp, BAND_NAMES[cur_band]); sp = buf_u64(sp, cur_ch);
                                    sp = buf_str(sp, " "); sp = buf_u64(sp, cur_freq);
                                    sp = buf_str(sp, "MHz (nf=0x"); sp = buf_hex16(sp, nf);
                                    sp = buf_str(sp, ")\n");
                                    out_str(smsg);
                                }
                            } else {
                                cur_mode = 0;
                                write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                            }
                        } else if (starts_with(line, "set-mode digital")) {
                            __atomic_store_n(&g_dvr_want, 0, __ATOMIC_RELEASE);
                            for (int dw = 0; dw < 30 && __atomic_load_n(&g_dvr_recording, __ATOMIC_ACQUIRE); dw++)
                                sleep_ms(20);
                            int was_active = (cur_mode != 0 || g_rf_hooked != 0);
                            cur_mode = 0;
                            last_tuned_nf = 0u;
                            dup_streak = 0u;
                            dup_fix_tries = 0u;
                            dead_streak = 0u;
                            g_dual_fallback = g_dual_crashed;
                            pipe_drain();
                            g_cv_inited = 0;
                            g_nf_override = 0u;
                            g_rf_gain_idx = 12;
                            g_agc_hi_streak = 0u;
                            g_agc_low_streak = 0u;
                            if (g_tg_loaded || g_tg_pid > 0) {
                                tg_stop(1);
                                sys_unlink(PATH_ANALOG_ON);
                                shm_close_digital();
                            } else if (was_active) {
                                revert_to_stock_digital(&fd);
                            } else {
                                shm_close_digital();
                            }
                            write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "search ")) {
                            if (g_preset == 2) {
                                out_str("s2_sdr_daemon: FAST: band scan needs HYBRID or QUALITY\n");   /* ponytail: TG hook has no scan */
                            } else if (ensure_analog_rf(&fd) == 0) {
                                pipe_drain();
                                if (g_rf_gain_mode == 0 && g_rf_gain_idx != 12) {
                                    apply_rf_gain_idx(fd, 12); /* full sensitivity during band scan */
                                }
                                sys_unlink(PATH_ANALOG_ON);
                                int do_all = starts_with(line + 7, "all");
                                u32 bb = cur_band, bc = cur_ch > 0 ? cur_ch - 1u : 0u;
                                run_live_scan(fd, do_all, &bb, &bc, &cur_dbm);
                                /* Flush stale stick presses queued during scan, while honoring any
                                 * set-mode digital request that arrived before or during the scan. */
                                int want_digital = (saved && sdr_cmd_has_digital(nl + 1)) ? 1 : 0;
                                s64 ffd = sys_open(PATH_ANALOG_CMD, O_RDONLY, 0);
                                if (ffd >= 0) {
                                    char fbuf[4096];
                                    for (int fk = 0; fk < 8; fk++) {
                                        s64 fn = sdr_cmd_read((int)ffd, &cmd_cur, fbuf, sizeof(fbuf));
                                        if (fn <= 0) break;
                                        if (sdr_cmd_has_digital(fbuf)) want_digital = 1;
                                    }
                                    sdr_cmd_tail((int)ffd, &cmd_cur);
                                    sys_close((int)ffd);
                                }
                                if (want_digital) {
                                    __atomic_store_n(&g_dvr_want, 0, __ATOMIC_RELEASE);
                                    cur_mode = 0;
                                    last_tuned_nf = 0u;
                                    dup_streak = 0u;
                                    dup_fix_tries = 0u;
                                    dead_streak = 0u;
                                    g_dual_fallback = g_dual_crashed;
                                    pipe_drain();
                                    g_cv_inited = 0;
                                    g_nf_override = 0u;
                                    g_rf_gain_idx = 12;
                                    g_agc_hi_streak = 0u;
                                    g_agc_low_streak = 0u;
                                    revert_to_stock_digital(&fd);
                                    write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                                    break;
                                }
                                cur_band = bb; cur_ch = bc + 1u; cur_freq = BAND_FREQ[bb][bc];
                                PUBLISH_TUNED_CH();
                                g_nf_override = 0u;
                                g_finetune_nf = 0;
                                u32 nf = mhz_to_nf(cur_freq);
                                if (nf) {
                                    u32 tres[2] = {0};
                                    s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                    set_bw4_clean(fd);
                                    s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                    last_tuned_nf = nf;
                                    dup_streak = 0u;
                                    dup_fix_tries = 0u;
                                    g_dual_fallback = g_dual_crashed;
                                    pipe_pending_reset = 1;
                                    g_ant_probe_idx = 0u;
                                    g_ant_probe_rem = (cur_ant == 0u) ? 1u : 0u;
                                    g_probe_gap_us = 2500000ULL;
                                }
                                cur_mode = 1;
                                break;
                            }
                        } else if (starts_with(line, "set-antenna ")) {
                            const char *av = line + 12;
                            const u32 prev_ant = cur_ant;
                            if (starts_with(av, "auto"))        cur_ant = 0u;
                            else if (starts_with(av, "ant2"))   cur_ant = 1u;
                            else if (starts_with(av, "ant3"))   cur_ant = 2u;
                            else if (starts_with(av, "rx0"))    cur_ant = 3u;
                            else if (starts_with(av, "rx1"))    cur_ant = 4u;
                            else if (starts_with(av, "dual"))   cur_ant = 5u; /* clean 0x0c ANT2+ANT3 MRC */
                            else {
                                s32 v = parse_dec(av);
                                if (v >= 0 && v <= 8) cur_ant = (v >= 5) ? 5u : (u32)v;
                            }
                            /* The menu re-sends this on every apply: only an actual change may
                             * clear the DUAL fallback or re-arm the AUTO probe (a cold DMA restart). */
                            if (cur_ant != prev_ant) {
                                g_dual_fallback = 0;
                                g_dual_crashed = 0;
                                if (cur_ant == 0u) {
                                    g_ant_probe_idx = 0u;
                                    g_ant_probe_rem = 1u;
                                }
                            }
                            if (g_preset == 2 && g_tg_on && tg_antennas(cur_ant) != g_tg_ants)   /* FAST: new stream */
                                g_tg_retry_us = (tg_start(cur_freq, cur_band, cur_ch, cur_ant) == 0) ? 0ULL : now_us();
                        } else if (starts_with(line, "set-gain ")) {
                            int gidx = -1;
                            if (sdr_gain_parse(line + 9, &gidx)) {
                                if (gidx < 0) {
                                    g_rf_gain_mode = 0;
                                    g_agc_hi_streak = 0u;
                                    g_agc_low_streak = 0u;
                                } else {
                                    g_rf_gain_mode = 100 + gidx;
                                    /* Menu Apply re-sends this: an unchanged gain must not reseed DC/envelope. */
                                    if (g_rf_gain_idx != gidx) apply_rf_gain_idx(fd, gidx);
                                }
                            }
                        } else if (starts_with(line, "set-finetune ")) {
                            s32 ft = parse_dec(line + 13);
                            if (ft < -3) ft = -3; /* the menu's range, 1 nf = 1 MHz */
                            if (ft >  3) ft =  3;
                            g_finetune_nf = ft;
                            if (cur_mode == 1 && fd >= 0 && !g_nf_override) {
                                u32 nf = mhz_to_nf(cur_freq);
                                u32 fnf = (u32)((s32)nf + g_finetune_nf);
                                if (fnf >= 0x08ecu && fnf <= 0x0adfu && fnf != last_tuned_nf) {
                                    u32 tres[2] = {0};
                                    int trc = s2_cmd(fd, CMD_TUNE_5G, fnf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                    last_tuned_nf = fnf;
                                    pipe_pending_reset = 1;
                                    if (trc != 0) { /* link state unknown: recovery re-tunes to last_tuned_nf */
                                        close_sparrow2_bulk10(fd);
                                        fd = -1;
                                        g_usb_2k_framing = 0;
                                    }
                                }
                            }
                        } else if (starts_with(line, "set-aspect ")) {
                            const char *av = line + 11;
                            if (starts_with(av, "16")) g_aspect_16_9 = 1;
                            else if (starts_with(av, "4")) g_aspect_16_9 = 0;
                            else {
                                int v = parse_dec(av);
                                g_aspect_16_9 = (v == 1 || v == 2) ? 1 : 0;
                            }
                        } else if (starts_with(line, "set-banner ")) {
                            const char *bv = line + 11;
                            int on;
                            if (starts_with(bv, "off") || starts_with(bv, "hide")) on = 0;
                            else if (starts_with(bv, "on") || starts_with(bv, "show")) on = 1;
                            else on = parse_dec(bv) ? 1 : 0;
                            __atomic_store_n(&g_show_banner, on, __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-hud-cfg ")) {
                            const char *p = line + 12;
                            int vals[5] = { 1, 0, 0, 1, 0 };
                            for (int k = 0; k < 5; k++) {
                                while (*p == ' ') p++;
                                if (!*p) break;
                                vals[k] = parse_dec(p);
                                while (*p && *p != ' ') p++;
                            }
                            if (vals[0] < 0 || vals[0] > 2) vals[0] = 1;
                            vals[1] = vals[1] ? 1 : 0;
                            if (vals[2] < 0 || vals[2] > 3) vals[2] = 0;
                            if (vals[3] < 0 || vals[3] > 3) vals[3] = 1;
                            if (vals[4] < 0 || vals[4] > 7) vals[4] = 0;
                            __atomic_store_n(&g_hud_side,   vals[0], __ATOMIC_RELAXED);
                            __atomic_store_n(&g_hud_layout, vals[1], __ATOMIC_RELAXED);
                            __atomic_store_n(&g_hud_font,   vals[2], __ATOMIC_RELAXED);
                            __atomic_store_n(&g_hud_size,   vals[3], __ATOMIC_RELAXED);
                            __atomic_store_n(&g_hud_color,  vals[4], __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-ant-hud ")) {
                            const char *hv = line + 12;
                            if (starts_with(hv, "off")) {
                                __atomic_store_n(&g_hud_side, 0, __ATOMIC_RELAXED);
                            } else if (starts_with(hv, "bottom") || starts_with(hv, "g3")) {
                                __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED);
                                __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED);
                            } else if (starts_with(hv, "left")) {
                                __atomic_store_n(&g_hud_side, 2, __ATOMIC_RELAXED);
                                __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED);
                            } else if (starts_with(hv, "right")) {
                                __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED);
                                __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED);
                            } else {
                                int h = parse_dec(hv);
                                if (h == 0)      { __atomic_store_n(&g_hud_side, 0, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED); }
                                else if (h == 1) { __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED); }
                                else if (h == 2) { __atomic_store_n(&g_hud_side, 2, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED); }
                                else if (h == 3) { __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED); }
                            }
                        } else if (starts_with(line, "set-standard ")) {
                            g_std_override = parse_dec(line + 13);
                        } else if (starts_with(line, "set-vmode ")) {
                            const char *vv = line + 10;
                            if (starts_with(vv, "fast") || starts_with(vv, "bw")) g_video_mode = 1;
                            else if (starts_with(vv, "raw")) g_video_mode = 0;   /* v9 RAW CLR = QUALITY in v10 */
                            else if (starts_with(vv, "quality")) g_video_mode = 0;
                            else {
                                s32 vm = parse_dec(vv);
                                if (vm >= 0 && vm <= 2) g_video_mode = (vm == 1) ? 1 : 0;   /* 2 = v9 RAW CLR */
                            }
                        } else if (starts_with(line, "set-deinterlace ")) {
                            const char *dv = line + 16;
                            if (starts_with(dv, "bob")) __atomic_store_n(&g_deinterlace, 0, __ATOMIC_RELAXED);
                            else if (starts_with(dv, "ela")) __atomic_store_n(&g_deinterlace, 1, __ATOMIC_RELAXED);
                            else if (starts_with(dv, "weave")) __atomic_store_n(&g_deinterlace, 2, __ATOMIC_RELAXED);
                            else if (starts_with(dv, "adaptive") || starts_with(dv, "auto") || starts_with(dv, "yadif")) __atomic_store_n(&g_deinterlace, 3, __ATOMIC_RELAXED);
                            else {
                                s32 dm = parse_dec(dv);
                                if (dm >= 0 && dm <= 3) __atomic_store_n(&g_deinterlace, dm, __ATOMIC_RELAXED);
                            }
                        } else if (starts_with(line, "set-nf ")) {
                            g_nf_override = parse_hex(line + 7);
                            if (cur_mode == 1 && fd >= 0 && g_nf_override) {
                                u32 tres[2] = {0};
                                s2_cmd(fd, CMD_TUNE_5G, g_nf_override, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                g_cv_inited = 0;
                            }
                        } else if (starts_with(line, "set-invert ")) {
                            g_invert_fm = parse_dec(line + 11) ? 1 : 0;
                        } else if (starts_with(line, "set-scale ")) {
                            const char *sv = line + 10;
                            s32 sn = starts_with(sv, "full") ? 0 : (starts_with(sv, "native") ? 1 : (parse_dec(sv) ? 1 : 0));
                            __atomic_store_n(&g_scale_native, sn, __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-gapfill ")) {
                            g_gapfill = (parse_dec(line + 12) != 0) ? 1u : 0u;   /* next stream request */
                        } else if (starts_with(line, "set-dcfit ")) {
                            g_dcfit = (parse_dec(line + 10) != 0) ? 1u : 0u;   /* next stream request */
                        } else if (starts_with(line, "set-bigreq ")) {
                            g_bigreq = (parse_dec(line + 11) != 0) ? 1u : 0u;   /* next stream request */
                        } else if (starts_with(line, "set-ntsc-vflip ")) {
                            g_ntsc_vflip = parse_dec(line + 15) ? 1 : 0;
                        } else if (starts_with(line, "set-preset ")) {
                            g_preset = preset_parse(line + 11);
                            /* QUALITY / HYBRID / FAST all share AnalG3N's Sparrow2 CP hook now:
                             * zero RX reboot/reflash on preset switch, instant SHM3 present_mode change. */
                        } else if (starts_with(line, "set-tnr ")) {
                            g_tnr_on = parse_dec(line + 8) ? 1 : 0;
                        } else if (starts_with(line, "set-fp16 ")) {
                            g_fp16_on = parse_dec(line + 9) ? 1 : 0;
                        } else if (starts_with(line, "set-sat ")) {
                            s32 sp = parse_dec(line + 8);
                            g_sat_pct = sp < 0 ? 0 : sp > 200 ? 200 : sp;
                        } else if (starts_with(line, "record-toggle")) {
                            int nw = __atomic_load_n(&g_dvr_want, __ATOMIC_ACQUIRE) ? 0 : 1;
                            if (nw && cur_mode != 1) nw = 0; /* only record active analog feed */
                            __atomic_store_n(&g_dvr_want, nw, __ATOMIC_RELEASE);
                            write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "record-start")) {
                            if (cur_mode == 1) __atomic_store_n(&g_dvr_want, 1, __ATOMIC_RELEASE);
                        } else if (starts_with(line, "record-stop")) {
                            __atomic_store_n(&g_dvr_want, 0, __ATOMIC_RELEASE);
                        } else if (starts_with(line, "bbdump ")) {
                            u64 mib = (u64)parse_dec(line + 7);
                            if (!g_dump_buf && mib >= 1u && mib <= 64u) {
                                void *m = sys_mmap(NULL, (size_t)(mib << 20), PROT_READ | PROT_WRITE,
                                                   0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
                                if (m != (void *)-1) {
                                    g_dump_nev = 0u;
                                    g_dump_len = 0ULL;
                                    g_dump_cap = mib << 20;
                                    g_dump_buf = (u8 *)m;
                                    out_str("[bbdump] capturing\n");
                                }
                            }
                        } else if (starts_with(line, "failstream ")) {
                            s32 nf2 = parse_dec(line + 11);
                            g_fail_stream = (nf2 > 0 && nf2 < 100) ? (u32)nf2 : 0u;
                        } else if (starts_with(line, "w32 ")) {
                            /* Debug: "w32 <hexaddr> <hexval>" (live radio patch experiments) */
                            const char *ap = line + 4;
                            u32 waddr = parse_hex(ap), wrb = 0u;
                            while (*ap && *ap != ' ') ap++;
                            while (*ap == ' ') ap++;
                            u32 wval = parse_hex(ap);
                            int wrc = (fd >= 0) ? s2_cmd(fd, CMD_W32, waddr, wval, 0, 0, &rsp, &wrb, 4u, 2000) : -1;
                            char wb[96], *wp = wb;
                            wp = buf_str(wp, "[w32] 0x"); wp = buf_hex16(wp, waddr >> 16); wp = buf_hex16(wp, waddr);
                            wp = buf_str(wp, " <- 0x");   wp = buf_hex16(wp, wval >> 16);  wp = buf_hex16(wp, wval);
                            wp = buf_str(wp, wrc == 0 ? " rb=0x" : " FAILED rb=0x");
                            wp = buf_hex16(wp, wrb >> 16); wp = buf_hex16(wp, wrb);
                            wp = buf_str(wp, "\n"); *wp = 0;
                            out_str(wb);
                        } else if (starts_with(line, "readmem ")) {
                            /* Debug: "readmem <hexaddr> <hexlen>" -> ODJI_DIR/mem_<hexaddr>.bin (radio address space).
                             * M7 CPU loads (CMD_R32, 2 KiB per command), so peripheral registers work too.
                             * Never the L1C ITCM (0x71000000): neither the CPU nor the USB DMA can reach it
                             * while L1C runs, and the radio dies (use sdr/sparrow2_lk_dump.py instead). */
                            const char *ap = line + 8;
                            u32 maddr = parse_hex(ap);
                            while (*ap && *ap != ' ') ap++;
                            while (*ap == ' ') ap++;
                            u32 mlen = (parse_hex(ap) + 3u) & ~3u, mdone = 0u;
                            if (maddr < 0x71200000u && maddr + mlen > 0x71000000u) mlen = 0u; /* L1C ITCM: kills the radio */
                            char mpath[96], *mp = mpath;
                            mp = buf_str(mp, ODJI_DIR "/mem_");
                            mp = buf_hex16(mp, maddr >> 16); mp = buf_hex16(mp, maddr);
                            mp = buf_str(mp, ".bin");
                            s64 mfd = (fd >= 0 && mlen > 0u && mlen <= 0x01000000u)
                                          ? sys_open(mpath, O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
                            while (mfd >= 0 && mdone < mlen) {
                                u32 mc = mlen - mdone;
                                if (mc > 2048u) mc = 2048u;
                                if (s2_cmd(fd, CMD_R32, maddr + mdone, mc / 4u, 0, 0, &rsp, g_iq_buf, 2048u, 2000) != 0 ||
                                    rsp.len != mc) break;
                                dvr_write_all((int)mfd, g_iq_buf, mc);
                                mdone += mc;
                            }
                            if (mfd >= 0) sys_close((int)mfd);
                            char rb2[128], *rp = rb2;
                            rp = buf_str(rp, "[readmem] "); rp = buf_str(rp, mpath);
                            rp = buf_str(rp, " bytes="); rp = buf_u64(rp, mdone);
                            *rp++ = '\n';
                            sys_write(1, rb2, (size_t)(rp - rb2));
                        } else if (starts_with(line, "stalllog")) {
                            /* The hook's DMA stall log (g_diag, pinned at 0x61180000 by s2_ap_hook.ld) */
                            static u32 sl[8 + 16 * 16];
                            if (fd >= 0 && s2_cmd(fd, CMD_READ_MEM, 0x61180000u, sizeof(sl), 0, 0,
                                                  &rsp, sl, sizeof(sl), 3000) == 0 && rsp.len >= sizeof(sl)) {
                                char lb[256], *lp = lb;
                                lp = buf_str(lp, "[stall] events=");  lp = buf_u64(lp, sl[0]);
                                lp = buf_str(lp, " ctl_undone=");     lp = buf_u64(lp, sl[1]);
                                lp = buf_str(lp, " last_ctl=0x");     lp = buf_hex16(lp, sl[2] >> 16); lp = buf_hex16(lp, sl[2]);
                                lp = buf_str(lp, " progress_tick=");  lp = buf_u64(lp, sl[3]);
                                lp = buf_str(lp, " fills=");          lp = buf_u64(lp, sl[5]);
                                lp = buf_str(lp, " fill_out=");       lp = buf_u64(lp, sl[6]);
                                lp = buf_str(lp, " rate_q20=");       lp = buf_u64(lp, sl[7]);
                                *lp++ = '\n';
                                sys_write(1, lb, (size_t)(lp - lb));
                                for (u32 i = (sl[0] > 16u) ? sl[0] - 16u : 0u; i < sl[0]; i++) {
                                    const u32 *e = &sl[8u + (i & 15u) * 16u];
                                    static const char *const nm[3] = { " rxst=0x", " nf=0x", " ctl=0x" };
                                    lp = lb;
                                    lp = buf_str(lp, "[stall] tick=");  lp = buf_u64(lp, e[0]);
                                    lp = buf_str(lp, " ms=");           lp = buf_u64(lp, e[1]);
                                    for (u32 k = 0u; k < 3u; k++) {
                                        lp = buf_str(lp, nm[k]);
                                        lp = buf_hex16(lp, e[2u + k] >> 16); lp = buf_hex16(lp, e[2u + k]);
                                    }
                                    *lp++ = '\n';
                                    sys_write(1, lb, (size_t)(lp - lb));
                                }
                            }
                        } else if (starts_with(line, "capture")) {
                            u32 cmask = (line[7] == ' ') ? (parse_hex(line + 8) & 0x0fu) : 0x0cu;
                            if (cmask == 0u) cmask = 0x0cu;
                            if (fd >= 0 && s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x000f0000u, cmask, 0xffffu,
                                       &rsp, g_iq_buf, sizeof(g_iq_buf), 5000) == 0) {
                                char cpath[96], *cp = cpath;
                                cp = buf_str(cp, ODJI_DIR "/capture_");
                                cp = buf_u64(cp, cur_freq);
                                cp = buf_str(cp, "MHz.iq");
                                write_file_atomic(ODJI_DIR "/capture.tmp", cpath, g_iq_buf, rsp.len);
                            }
                        }
                        if (!saved) break;
                        line = nl + 1;
                        while (*line == '\n' || *line == '\r') line++;
                    }
                }
            }
        }

        /* 3. If in ANALOG mode, stream continuous 8 KiB (0.53 ms!) FM-S8 chunks via CMD_IQ_FIELD_FM
         * directly into our 1 MiB lock-free circular ring (g_bb_ring) with ZERO blocking FIFO!
         * Demod worker beam-races half-fields live (~10 ms PAL / ~8.3 ms NTSC) with <133 us wake! */
        if (0 && cur_mode == 1 && g_preset == 2) {
            if (g_tg_on) {
                if (tg_pump() != 0) {
                    err_str("s2_sdr_daemon: FAST: radio stream ended, restarting it\n");
                    tg_stop(0);
                    g_tg_loaded = 0;                /* load again: the hook may be gone */
                    g_tg_retry_us = now_us();
                }
            } else if (now_us() - g_tg_retry_us >= 2000000ULL) {
                if (tg_start(cur_freq, cur_band, cur_ch, cur_ant) != 0) {
                    g_tg_retry_us = now_us();
                    write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                }
            } else {
                sleep_ms(50);
            }
        } else if (cur_mode == 1 && fd >= 0) {
            int is_probe = 0;
            u32 asel;
            const u32 sel_ant = (cur_ant >= 5u && g_dual_fallback) ? 0u : cur_ant;
            if (sel_ant >= 1u && sel_ant <= 4u) {
                asel = sel_ant - 1u; /* 1=ANT2(0), 2=ANT3(1), 3=RX0(2), 4=RX1(3) */
            } else if (sel_ant >= 5u) {
                asel = 4u;           /* DUAL MRC ANT2+ANT3 (0x0c, 100% clean continuous 8 B/samp MRC!) */
            } else if (sel_ant == 0u && g_ant_probe_rem > 0u &&
                       !(g_rf_gain_mode == 0 && g_last_pk_iq >= 750u && g_rf_gain_idx > 0)) {
                asel = g_ant_probe_idx & 3u;
                g_ant_probe_idx = (g_ant_probe_idx + 1u) & 3u;
                is_probe = 1;
            } else {
                asel = g_auto_ant_idx & 3u;
            }
            int cur_vmode = g_video_mode;
            u32 cp_on = __atomic_load_n(&g_cp_ready, __ATOMIC_ACQUIRE);
            u32 probe_bytes = cp_on ? (g_locked_ntsc ? FM_FIELD_NTSC_B : FM_FIELD_PAL_B)
                                    : (g_locked_ntsc ? FM_FIELD_NTSC_10M_B : FM_FIELD_PAL_10M_B);
            u32 epoch_bytes = cp_on ? (g_locked_ntsc ? FM_EPOCH_NTSC_B : FM_EPOCH_PAL_B)
                                    : (g_locked_ntsc ? FM_EPOCH_NTSC_10M_B : FM_EPOCH_PAL_10M_B);
            u32 fm_flags = is_probe ? 0u : (4u | 8u); /* v9.0 async TX ring + warm DMA! */
            if (cur_vmode == 1) {
                probe_bytes = (g_locked_ntsc ? FM_FIELD_NTSC_B : FM_FIELD_PAL_B) >> 1;
                epoch_bytes = g_locked_ntsc ? 524288u : 622592u; /* 4 fields, exact 8192 B multiple @ 7.68M */
                fm_flags |= 2u;   /* 2:1 decimator (1-ant AA / 2-ant 360-MRC @ 7.68 MSPS) */
                if (cp_on) fm_flags |= 64u;
            } else {
                /* CP offload: full 15.36 MSPS + [1,1]/2 IF + 360-MRC; AP fallback: 10.24M 3:2 */
                fm_flags |= cp_on ? 64u : 32u;
            }
            if (!is_probe && g_gapfill) fm_flags |= FM_FLAG_GAP_FILL;
            if (!is_probe && g_dcfit)   fm_flags |= FM_FLAG_DC_FIT;
            if (g_bigreq)               fm_flags |= FM_FLAG_BIGREQ;
            if (worker_ok && is_probe) {
                /* Ultra-fast 4 ms 4-antenna simultaneous RF+FM-SNR diversity blitz probe!
                 * Uses CMD_SCAN_CH(a0=0) to capture 0x0c (ANT2+ANT3) & 0x03 (RX0+RX1) for ~1.5 ms each
                 * WITHOUT retuning or 100 ms video freeze! Selects best single chain AND best MRC pair! */
                if (g_spec_pending) spec_consume(fd, 3000); /* decode the queued epoch before pausing */
                bb_pause_worker();
                u32 p_res[8];
                mset(p_res, 0, sizeof(p_res));
                if (s2_cmd(fd, CMD_SCAN_CH, 0u, 0x00028000u, 0u, 0u,
                           &rsp, p_res, sizeof(p_res), 2000) == 0 && rsp.len >= 16u) {
                    u32 best_i = g_auto_ant_idx & 3u;
                    s32 best_s = -20000;
                    s32 raw_sc[4];
                    for (u32 i = 0u; i < 4u; i++) {
                        u32 rms = p_res[i * 2u + 0u];
                        u32 cm  = p_res[i * 2u + 1u];
                        s32 sc  = -10000;
                        if (rms > 0u) {
                            u32 rms_c = (rms > 80000u) ? 80000u : rms;
                            s32 snr_b = (cm > 1130u) ? (s32)(cm - 1130u) * 6 : 0;
                            sc = (s32)(rms_c / 25u) + snr_b;
                        }
                        raw_sc[i] = sc;
                        s32 hsc = (rms > 0u && i == (g_auto_ant_idx & 3u)) ? (sc + 80) : sc;
                        g_ant_scores[i] = sc;
                        if (hsc > best_s) { best_s = hsc; best_i = i; }
                    }
                    u64 gap = __atomic_load_n(&g_probe_gap_us, __ATOMIC_RELAXED);
                    __atomic_store_n(&g_probe_gap_us, best_i != (g_auto_ant_idx & 3u) ? 2500000ULL : (gap < 10000000ULL ? gap * 2u : 10000000ULL), __ATOMIC_RELAXED);
                    g_auto_ant_idx = best_i;
                    g_ant_probe_rem = 0u;
                    g_poor_streak = 0u;
                    __atomic_store_n(&g_last_div_probe_us, now_us(), __ATOMIC_RELAXED);
                    {
                        char lb[160], *lp = lb;
                        lp = buf_str(lp, "[div] 4ms blitz -> "); lp = buf_str(lp, ant_chain_name(best_i));
                        lp = buf_str(lp, " scores=");
                        for (u32 i = 0u; i < 4u; i++) {
                            if (i > 0u) *lp++ = ',';
                            lp = buf_s64(lp, g_ant_scores[i]);
                        }
                        *lp++ = '\n';
                        sys_write(1, lb, (size_t)(lp - lb));
                    }
                    bb_signal_epoch(pipe_pending_reset);
                    pipe_pending_reset = 0;
                } else {
                    g_ant_probe_rem = 0u;
                    err_str("s2_sdr_daemon: fast diversity probe USB error — reconnecting Sparrow2...\n");
                    close_sparrow2_bulk10(fd);
                    fd = -1;
                    g_usb_2k_framing = 0;
                    recov_fast_tries = 0u;
                    last_recov_us = 0ULL;
                }
            } else if (worker_ok) {
                /* Hysteresis Auto-Range-Assist: enable M7 [1,1]/2 complex I/Q pre-filter (-3.01 dB
                 * pre-detection noise -> +3 dB FM threshold extension!) automatically on weak/noisy signals,
                 * while staying OFF on strong close-up video for full 36.3 dB color crispness! */
                static int s_iq_pref_on = 0;
                static u32 s_iq_pref_good_ep = 0u;
                if (cur_vmode == 1) {
                    s_iq_pref_on = 1;
                    s_iq_pref_good_ep = 0u;
                } else {
                    u32 cr_m = __atomic_load_n(&g_pipe_click_x1000, __ATOMIC_RELAXED);
                    u32 pk_l = g_last_pk_iq;
                    if (cr_m >= 15u || (g_rf_gain_idx >= 12 && pk_l > 0u && pk_l < 160u) || g_nolock_streak >= 2u) {
                        s_iq_pref_on = 1;
                        s_iq_pref_good_ep = 0u;
                    } else if (s_iq_pref_on) {
                        if (cr_m <= 4u && (g_rf_gain_idx < 10 || pk_l > 200u) && g_nolock_streak == 0u) {
                            if (++s_iq_pref_good_ep >= 12u) {
                                s_iq_pref_on = 0;
                                s_iq_pref_good_ep = 0u;
                            }
                        } else {
                            s_iq_pref_good_ep = 0u;
                        }
                    }
                }
                /* bit 16 (I/Q pre-filter) is not read by the M7 hook: sending it only broke
                 * pipelining (a changed request on every toggle). */
                __atomic_store_n(&g_bb_iq_pref, (u32)s_iq_pref_on, __ATOMIC_RELAXED);

                /* A queued epoch with different parameters must be read with the OLD
                 * route/antenna state, i.e. before the stores and epoch signal below. */
                int spec_fail = 0;
                {
                    struct odji_req want = { ODJI_MAGIC, CMD_IQ_FIELD_FM, epoch_bytes, asel, 0u, fm_flags };
                    if (g_spec_pending && !req_eq(&g_spec_req, &want)) {
                        g_stream_err_site = 0u;
                        spec_fail = (spec_consume(fd, 3000) != 0);
                        if (spec_fail && !g_stream_err_site) STREAM_FAIL(6u, 0);
                    }
                }

                /* Continuous streaming epoch into g_bb_ring (4 fields, ~82 ms PAL / ~69 ms NTSC);
                 * the next one is pipelined behind it (see g_spec_req). */
                static u32 s_last_stream_asel  = 0xffffffffu;
                static int s_last_stream_vmode = -1;
                /* Publish the parameters first: the epoch signal wakes the worker, which would
                 * otherwise decode one window with the old vmode / sample rate. */
                __atomic_store_n(&g_bb_freq,  cur_freq,        __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_band,  cur_band,        __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_ch,    cur_ch,          __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_ant,   sel_ant,         __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_chain, asel,            __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_vmode, (u32)cur_vmode,  __ATOMIC_RELEASE);
                if (pipe_pending_reset || asel != s_last_stream_asel || cur_vmode != s_last_stream_vmode) {
                    s_last_stream_asel  = asel;
                    s_last_stream_vmode = cur_vmode;
                    bb_signal_epoch(pipe_pending_reset);
                    pipe_pending_reset = 0;
                }
                bb_resume_worker();

                u64 t_u0 = now_us();
                if (g_fail_stream) { g_fail_stream--; spec_fail = 1; STREAM_FAIL(9u, 0); }
                if (!spec_fail &&
                    s2_cmd_stream_to_ring(fd, CMD_IQ_FIELD_FM, epoch_bytes, asel, 0u, fm_flags,
                                          &rsp, 3000) == 0) {
                    dead_streak = 0u;
                    u64 usb_dt_ms = (now_us() - t_u0) / 1000ULL;
                    __atomic_store_n(&g_bb_usb_ms, (u32)usb_dt_ms, __ATOMIC_RELAXED);
                    u32 cur_pk_iq = (rsp.status >> 16) & 0xffffu;

                    /* Live dup=1 self-heal: if DUAL 2+3 (0x0c) ever lands in 16 B/sample duplicated
                     * beats (dup=1), execute one clean bw=5->4 re-clock to restore 8 B/sample (dup=0, ovr=0)! */
                    u32 cur_dup = (__atomic_load_n(&g_bb_tx_diag, __ATOMIC_RELAXED) >> 9) & 1u;
                    if (asel == 4u && cur_dup != 0u) {
                        u64 t_now = now_us();
                        if (++dup_streak >= 2u && dup_fix_tries < 1u &&
                            (last_dup_fix_us == 0ULL || (t_now - last_dup_fix_us) >= 3000000ULL)) {
                            dup_streak = 0u;
                            dup_fix_tries++;
                            last_dup_fix_us = t_now;
                            if (g_spec_pending) spec_consume(fd, 3000); /* decode it before pausing */
                            bb_pause_worker();
                            set_bw4_clean(fd);
                            if (last_tuned_nf) {
                                u32 tres[2] = {0};
                                s2_cmd(fd, CMD_TUNE_5G, last_tuned_nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                            }
                            if (g_rf_gain_idx >= 0 && g_rf_gain_idx <= 13 && g_rf_gain_idx != 12) {
                                apply_rf_gain_idx(fd, g_rf_gain_idx);
                            }
                            pipe_pending_reset = 1;
                            out_str("[sdr] dup=1 detected -> re-clocking bw=5->4\n");
                        } else if (dup_streak >= 2u && dup_fix_tries >= 1u && !g_dual_fallback) {
                            g_dual_fallback = 1;
                            g_ant_probe_idx = 0u;
                            g_ant_probe_rem = 1u; /* pick the best single chain right away */
                            pipe_pending_reset = 1;
                            out_str("[sdr] DUAL still dup=1 after re-clock (M7 overruns) -> best single antenna\n");
                        }
                    } else {
                        dup_streak = 0u;
                    }

                    /* LNA-aware Closed-loop Hardware RFIC AGC (now unlocks idx=13 +4.9 dB boost for long range!):
                     * epoch is 4 fields (~82 ms PAL / ~68 ms NTSC), so streaks are 2-5 epochs */
                    if (g_rf_gain_mode == 0) {
                        u32 up_thr = (g_rf_gain_idx == 12) ? 95u :
                                     ((g_rf_gain_idx == 4) ? 85u : ((g_rf_gain_idx < 4) ? 115u : 175u));
                        u32 up_cnt = (g_rf_gain_idx == 12) ? 4u : ((g_rf_gain_idx == 4) ? 5u : 3u);
                        u32 dn_thr = (g_rf_gain_idx >= 13) ? 620u : 680u;
                        if (cur_pk_iq >= 950u && g_rf_gain_idx >= 7) {
                            g_agc_hi_streak = 0u;
                            g_agc_low_streak = 0u;
                            apply_rf_gain_idx(fd, g_rf_gain_idx - 2);
                        } else if (cur_pk_iq >= dn_thr && g_rf_gain_idx > 0) {
                            g_agc_low_streak = 0u;
                            if (++g_agc_hi_streak >= 2u) {
                                g_agc_hi_streak = 0u;
                                apply_rf_gain_idx(fd, g_rf_gain_idx - 1);
                            }
                        } else if (cur_pk_iq < up_thr && g_rf_gain_idx < 13) {
                            g_agc_hi_streak = 0u;
                            if (++g_agc_low_streak >= up_cnt) {
                                g_agc_low_streak = 0u;
                                apply_rf_gain_idx(fd, g_rf_gain_idx + 1);
                            }
                        } else {
                            g_agc_hi_streak = 0u;
                            g_agc_low_streak = 0u;
                        }
                    }
                    frames  = g_pipe_frames;
                    cur_dbm = g_pipe_dbm;
                    hsync   = g_pipe_hsync;
                } else {
                    {
                        char eb[192], *ep = eb;
                        ep = buf_str(ep, "s2_sdr_daemon: stream USB error (site=");
                        ep = buf_u64(ep, g_stream_err_site);
                        ep = buf_str(ep, " rc=");
                        ep = buf_s64(ep, g_stream_err_rc);
                        ep = buf_str(ep, " got=");
                        ep = buf_u64(ep, g_stream_err_got);
                        ep = buf_str(ep, "/");
                        ep = buf_u64(ep, g_stream_err_total);
                        ep = buf_str(ep, ") — closing handle for auto-recovery...\n");
                        err_str(eb);
                    }
                    /* DUAL (both chains, 8-16 B/sample) runs the M7 at its throughput limit and
                     * was measured to drop the radio off USB (POLLHUP) every ~20 s, while a single
                     * chain ran clean. Come back on the best single antenna instead of looping. */
                    if (cur_ant >= 5u && !g_dual_fallback) {
                        g_dual_fallback = 1;
                        g_dual_crashed = 1;
                        g_ant_probe_idx = 0u;
                        g_ant_probe_rem = 1u;
                        out_str("[sdr] DUAL lost the radio -> best single antenna until antenna/mode change\n");
                    }
                    bb_pause_worker();
                    bb_signal_epoch(0);
                    close_sparrow2_bulk10(fd);
                    fd = -1;
                    g_usb_2k_framing = 0;
                    /* The fast path re-opens a radio that still answers, so a radio whose RX DMA
                     * no longer arms (site 5, 0xe0000005) looped here for 25 min (2026-12-10).
                     * The third failure without a good epoch in between forces the full setup. */
                    recov_fast_tries = (++dead_streak >= 3u || g_stream_err_site == 13u) ? 2u : 0u; /* 13 = POLLHUP: die gone, fast probes can't succeed */
                    last_recov_us = 0ULL;
                }
            } else if (s2_cmd(fd, CMD_IQ_FIELD_FM, probe_bytes, asel, 0u,
                              (cur_vmode == 1) ? (2u | (cp_on ? 64u : 0u)) : (cp_on ? 64u : 32u),
                              &rsp, g_iq_buf, FM_FIELD_PAL_B, 3000) == 0 && rsp.len > 0u) {
                /* no decode worker (its thread failed to start): live static from the capture only */
                u32 pk_iq = (rsp.status >> 16) & 0xffffu;
                cur_dbm = compute_rssi_dbm(pk_iq);
                hsync = 0u;
                frames++;
                render_live_video_canvas(cur_freq, BAND_NAMES[cur_band], cur_ch, cur_dbm, cur_ant,
                                         hsync, frames, 0, (const s8 *)g_iq_buf, rsp.len);
                if (frames == 1u || (frames & 15u) == 0u) {
                    write_analog_status(cur_dbm > -80 ? 1 : 0, cur_dbm, frames,
                                        (u32)((now_us() - t_start) / 1000000ULL));
                }
            } else {
                err_str("s2_sdr_daemon: fallback USB error — closing handle for auto-recovery...\n");
                close_sparrow2_bulk10(fd);
                fd = -1;
                g_usb_2k_framing = 0;
                recov_fast_tries = 0u;
                last_recov_us = 0ULL;
            }
        } else if (cur_mode == 1 && fd < 0) {
            /* Analog mode USB lost (transient glitch or Sparrow2 reset): NEVER freeze silently!
             * First try fast re-probe twice; if hook is gone, automatically re-run volatile RF setup. */
            if (__atomic_load_n(&g_bb_active, __ATOMIC_RELAXED)) bb_pause_worker();
            u64 tnow = now_us();
            if (last_recov_us == 0ULL || (tnow - last_recov_us) >= 1500000ULL) {
                last_recov_us = tnow;
                int ok_rec = 0;
                if (recov_fast_tries < 2u) {
                    recov_fast_tries++;
                    ok_rec = probe_hook_live(&fd);
                } else if (dead_streak >= 3u) {
                    out_str("s2_sdr_daemon: radio answers but won't stream -> radio reset + full Analog RF setup...\n");
                    dead_streak = 0u;
                    sys_unlink(PATH_ANALOG_ON);
                    /* "setup" alone returns early while the hook still answers ping: reset the radio
                     * first (what a manual digital -> analog switch does, which cleared it). */
                    run_rf_switch("revert");
                    ok_rec = (run_rf_switch("setup") == 0) && probe_hook_live(&fd);
                    if (ok_rec) recov_fast_tries = 0u;
                } else {
                    out_str("s2_sdr_daemon: Sparrow2 hook lost — auto-recovering volatile Analog RF...\n");
                    ok_rec = (ensure_analog_rf(&fd) == 0);
                    if (ok_rec) recov_fast_tries = 0u;
                }
                if (ok_rec && fd >= 0) {
                    u32 rb = 0, tres[2] = {0};
                    s2_cmd(fd, CMD_SET_BW, 4u, 0, 0, 0, &rsp, &rb, 4u, 3000);
                    u32 nf = last_tuned_nf ? last_tuned_nf
                                           : (g_nf_override ? g_nf_override : mhz_to_nf(cur_freq));
                    if (nf) {
                        s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                        set_bw4_clean(fd);
                        s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                        last_tuned_nf = nf;
                    }
                    dup_streak = 0u;
                    dup_fix_tries = 0u; /* g_dual_fallback stays: recovery must not re-enter DUAL */
                    if (g_rf_gain_idx >= 0 && g_rf_gain_idx <= 13 && g_rf_gain_idx != 12) {
                        apply_rf_gain_idx(fd, g_rf_gain_idx);
                    }
                    pipe_pending_reset = 1;
                    g_usb_2k_framing = 0;
                    g_spec_disabled = 0; /* fresh link: pipelining may work again */
                    out_str("s2_sdr_daemon: Analog RF auto-recovered!\n");
                } else {
                    write_analog_status(0, -110, frames, (u32)((tnow - t_start) / 1000000ULL));
                }
            }
            sleep_ms(50);
        } else {
            /* Digital mode: keep demod worker paused + lightweight idle poll */
            if (__atomic_load_n(&g_bb_active, __ATOMIC_RELAXED)) bb_pause_worker();
            if (g_spec_pending && fd >= 0 && spec_consume(fd, 3000) != 0) {
                close_sparrow2_bulk10(fd);
                fd = -1;
                g_usb_2k_framing = 0;
            }
            static u32 idle_ticks;
            if ((++idle_ticks % 20u) == 0u) {
                write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
            }
            sleep_ms(50);
        }
    }
}

__attribute__((naked)) void _start(void)
{
    __asm__ volatile(
        "ldr x0, [sp]\n"
        "add x1, sp, #8\n"
        "bl c_main\n"
        "mov x8, #94\n"
        "svc #0\n"
    );
}
