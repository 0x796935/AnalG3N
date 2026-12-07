/*
 * die_probe — minimal usbfs client for the Sparrow2 radio die (2ca3:1020 "C5")
 * on the Goggles N3 internal bus (device 2-1). Freestanding static aarch64
 * binary: no libc, raw syscalls, built with clang --target=aarch64-linux-gnu.
 *
 * v1 commands (passive by default):
 *   map                          GETDRIVER + claim-test on interfaces 0..9
 *   getdriver <if>...            kernel driver name per interface
 *   claimtest <if>...            CLAIMINTERFACE + release (non-destructive)
 *   read <if> <ep_hex> <count> <timeout_ms> [outfile]
 *                                claim if needed, ONE bulk IN, hexdump
 *   send <if> <ep_hex> <hexbytes> <timeout_ms>
 *                                bulk OUT — REFUSED unless env
 *                                DIE_PROBE_ALLOW_SEND=1 is set
 *
 * v2 (2026-12-06, Sparrow2 bringup — still gated by DIE_PROBE_ALLOW_SEND=1):
 *   brload <bootarea.img>        2ca3:0040 BootROM loader (enuflag/'D'/hdr/'J'/img/'I')
 *   fbgetvar                     18d1:d00d LK fastboot getvar:all
 *   fboem <arg>                  "oem <arg>"
 *   fbraw <ascii-command>        exact fastboot command (e.g. getvar:product)
 *
 * Rules of engagement (project house rules):
 *   - read-only until a write is explicitly approved in session;
 *   - never force-claim interface 4 (/bulk/s2) while its owning service is
 *     unidentified — force-claim detaches the current driver;
 *   - interface 6 (sdr_dump) reads are expected to time out (channel off).
 *
 * aarch64 syscall numbers used (asm-generic/unistd64.h):
 *   ioctl=29, openat=56, close=57, read=63, write=64, exit_group=94
 */

typedef unsigned int  u32;
typedef unsigned short u16;
typedef unsigned long u64;
typedef long          i64;
typedef unsigned char u8;

/* ---- raw syscalls ------------------------------------------------------ */
/* Return value MUST be bound to x0 explicitly: an unconstrained "=r"
 * output lets the compiler pick another register and lose the result. */

static inline long svc1(long n, long a) {
    register long x0 asm("x0") = a;
    register long x8 asm("x8") = n;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory", "cc");
    return x0;
}
static inline long svc4(long n, long a, long b, long c, long d) {
    register long x0 asm("x0") = a;
    register long x1 asm("x1") = b;
    register long x2 asm("x2") = c;
    register long x3 asm("x3") = d;
    register long x8 asm("x8") = n;
    asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) :
        "memory", "cc");
    return x0;
}
static inline long svc6(long n, long a, long b, long c, long d, long e, long f) {
    register long x0 asm("x0") = a;
    register long x1 asm("x1") = b;
    register long x2 asm("x2") = c;
    register long x3 asm("x3") = d;
    register long x4 asm("x4") = e;
    register long x5 asm("x5") = f;
    register long x8 asm("x8") = n;
    asm volatile("svc #0" : "+r"(x0) :
        "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) :
        "memory", "cc");
    return x0;
}

#define SYS_IOCTL      29
#define SYS_OPENAT     56
#define SYS_CLOSE      57
#define SYS_READ       63
#define SYS_WRITE      64
#define SYS_EXIT_GROUP 94
#define AT_FDCWD       -100

static i64 x_open(const char *p, long flags, long mode) {
    return svc6(SYS_OPENAT, AT_FDCWD, (long)p, flags, mode, 0, 0);
}
static i64 x_read(int fd, void *b, u64 n)   { return svc4(SYS_READ, fd, (long)b, (long)n, 0); }
static i64 x_write(int fd, const void *b, u64 n) { return svc4(SYS_WRITE, fd, (long)b, (long)n, 0); }
static i64 x_close(int fd)                  { return svc1(SYS_CLOSE, fd); }
static i64 x_ioctl(int fd, u32 req, void *a){ return svc4(SYS_IOCTL, fd, (long)req, (long)a, 0); }

/* ---- tiny output / helpers -------------------------------------------- */

static char xdigit(u8 v) { return v < 10 ? '0' + v : 'a' + v - 10; }

static void out(const char *s) { u64 n = 0; while (s[n]) n++; x_write(1, s, n); }
static void outln(const char *s) { out(s); out("\n"); }
static void outhex(u64 v) {
    char b[17]; int i;
    for (i = 15; i >= 0; i--) { b[i] = xdigit(v & 0xf); v >>= 4; }
    b[16] = 0; out(b);
}
static void outdec(u64 v) {
    char b[21]; int i = 20;
    b[i] = 0;
    do { b[--i] = '0' + (v % 10); v /= 10; } while (v);
    out(&b[i]);
}
static void outhex2(u8 v) { char b[3]; b[0] = xdigit(v >> 4); b[1] = xdigit(v & 0xf); b[2] = 0; out(b); }
static u64 xstrlen(const char *s) { u64 n = 0; while (s[n]) n++; return n; }

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static int hexparse(const char *s, u8 *dst, u64 max) {
    u64 n = 0;
    if (xstrlen(s) % 2) return -1;
    while (s[2*n] && s[2*n+1]) {
        int hi = hexval(s[2*n]), lo = hexval(s[2*n+1]);
        if (hi < 0 || lo < 0) return -1;
        if (n >= max) return -1;
        dst[n] = (u8)((hi << 4) | lo);
        n++;
    }
    return (int)n;
}
static void outhex16(u16 v) {
    char b[5];
    int i;
    for (i = 3; i >= 0; i--) { b[i] = xdigit(v & 0xf); v >>= 4; }
    b[4] = 0;
    out(b);
}
static void hexdump(const u8 *p, u64 n) {
    u64 i;
    for (i = 0; i < n; i++) {
        if ((i % 16) == 0) {
            if (i) out("\n");
            outhex16((u16)i);
            out(": ");
        }
        outhex2(p[i]); out(" ");
    }
    out("\n");
}

/* minimal errno names for the ones usbfs actually returns */
static const char *errname(i64 e) {
    switch (-e) {
    case 1:   return "EPERM";
    case 2:   return "ENOENT";
    case 5:   return "EIO";
    case 6:   return "ENXIO";
    case 9:   return "EBADF";
    case 13:  return "EACCES";
    case 16:  return "EBUSY (held by kernel driver or another usbfs user)";
    case 19:  return "ENODEV (device gone / re-enumerated)";
    case 22:  return "EINVAL";
    case 61:  return "ENODATA (no kernel driver)";
    case 25:  return "ENOTTY (fd is not a usbfs device)";
    case 110: return "ETIMEDOUT (bulk timeout)";
    case 115: return "EINPROGRESS";
    default:  return "?";
    }
}

/* ---- usbfs definitions (linux/usbdevice_fs.h, arm64 encoding) ---------- */

#define _IOC_NRBITS   8
#define _IOC_TYPEBITS 8
#define _IOC_SIZEBITS 14
#define _IOC_DIRBITS  2
#define _IOC_NRSHIFT   0
#define _IOC_TYPESHIFT 8
#define _IOC_SIZESHIFT 16
#define _IOC_DIRSHIFT  30
#define _IOC_NONE 0u
#define _IOC_WRITE 1u
#define _IOC_READ  2u
#define _IOC_NRBITS_MASK ((1u << _IOC_NRBITS) - 1)
#define _IOC(dir,type,nr,size) (((u32)(dir)<<_IOC_DIRSHIFT)|((u32)(size)<<_IOC_SIZESHIFT)|((u32)(type)<<_IOC_TYPESHIFT)|(u32)(nr))
#define _IOWR(type,nr,size) _IOC(_IOC_READ|_IOC_WRITE,(type),(nr),sizeof(size))
#define _IOW(type,nr,size)  _IOC(_IOC_WRITE,(type),(nr),sizeof(size))
#define _IOR(type,nr,size)  _IOC(_IOC_READ,(type),(nr),sizeof(size))

struct usbdevfs_bulktransfer {
    u32 ep;
    u32 len;
    u32 timeout;      /* ms */
    void *data;
};                    /* 24 bytes on arm64 */

struct usbdevfs_getdriver {
    u32 interface;
    char driver[256];
};                    /* 260 bytes */

struct usbdevfs_disconnect_claim {
    u32 interface;
    u32 flags;         /* 0 = detach all kernel drivers on claim */
    char driver[256];
};                    /* 264 bytes */

#define USBDEVFS_BULK              _IOWR('U', 2,  struct usbdevfs_bulktransfer)
#define USBDEVFS_GETDRIVER         _IOW('U', 8,   struct usbdevfs_getdriver)
#define USBDEVFS_CLAIMINTERFACE    _IOR('U', 15,  u32)
#define USBDEVFS_RELEASEINTERFACE  _IOR('U', 16,  u32)
#define USBDEVFS_DISCONNECT_CLAIM  _IOR('U', 27,  struct usbdevfs_disconnect_claim)

struct usbdevfs_ctrltransfer {
    u8  bRequestType;
    u8  bRequest;
    u16 wValue;
    u16 wIndex;
    u16 wLength;
    u32 timeout;      /* ms */
    void *data;
};                    /* 24 bytes on arm64 */
#define USBDEVFS_CONTROL           _IOWR('U', 0, struct usbdevfs_ctrltransfer)
/* NB: kernel uapi defines DISCONNECT_CLAIM as _IOR (dir=READ) despite the
 * struct being written in — mirror it exactly or the kernel returns ENOTTY.
 * Reference values (x86/arm64 identical, asm-generic encoding):
 *   BULK 0xc0185502, GETDRIVER 0x41045508, CLAIM 0x8004550f,
 *   RELEASE 0x80045510, DISCONNECT_CLAIM 0x8108551b */

#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define O_CREAT  0100
#define O_TRUNC  01000
#define O_APPEND 02000

static u8 iobuf[65536];

static int parse_if(const char *s, int *out_if);

/* ---- commands ---------------------------------------------------------- */

static int cmd_getdriver(int fd, int nif, char **ifs) {
    int i;
    for (i = 0; i < nif; i++) {
        struct usbdevfs_getdriver g;
        int ifn;
        if (parse_if(ifs[i], &ifn)) { outln("bad interface number"); return 1; }
        g.interface = (u32)ifn;
        g.driver[0] = 0;
        if (x_ioctl(fd, USBDEVFS_GETDRIVER, &g) < 0) {
            outdec((u64)ifn); out(": none\n");
        } else {
            outdec((u64)ifn); out(": "); out(g.driver); out("\n");
        }
    }
    return 0;
}

static int claim_if(int fd, int ifn, i64 *rc) {
    u32 v = (u32)ifn;
    *rc = x_ioctl(fd, USBDEVFS_CLAIMINTERFACE, &v);
    return *rc < 0 ? -1 : 0;
}
static int release_if(int fd, int ifn) {
    u32 v = (u32)ifn;
    return x_ioctl(fd, USBDEVFS_RELEASEINTERFACE, &v) < 0 ? -1 : 0;
}

static int cmd_claimtest(int fd, int nif, char **ifs) {
    int i;
    for (i = 0; i < nif; i++) {
        int ifn;
        i64 rc;
        if (parse_if(ifs[i], &ifn)) { outln("bad interface number"); return 1; }
        if (claim_if(fd, ifn, &rc) == 0) {
            outdec((u64)ifn); outln(": claim OK (no one holds it)");
            release_if(fd, ifn);
        } else {
            outdec((u64)ifn); out(": claim FAILED errno=-");
            outdec((u64)(-rc)); out(" (");
            out(errname(rc));
            outln(")");
        }
    }
    return 0;
}

static int cmd_map(int fd) {
    /* the die exposes 11 bulk interfaces (0..10) — see config descriptor
     * 2026-11-30: iface 9 (0a/8a) and 10 (0b/8b) were previously undocumented */
    char b[11][3];
    char *all[11];
    int i;
    for (i = 0; i < 11; i++) {
        /* decimal, not single char — iface 10 ('0'+10 = ':' breaks parse) */
        int v = i, j = 0;
        char tmp[3];
        if (v >= 10) { tmp[j++] = (char)('0' + v / 10); }
        tmp[j++] = (char)('0' + v % 10);
        tmp[j] = 0;
        b[i][0] = tmp[0];
        b[i][1] = tmp[1];
        all[i] = b[i];
    }
    outln("== kernel drivers ==");
    cmd_getdriver(fd, 11, all);
    outln("== usbfs claim test ==");
    cmd_claimtest(fd, 11, all);
    return 0;
}

static int parse_if(const char *s, int *out_if) {
    int v = 0, ok = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; ok = 1; }
    if (!ok || *s) return -1;
    *out_if = v;
    return 0;
}

static int cmd_read(int fd, int ifn, const char *eps, int count, int tmo, const char *outfile) {
    int ep = hexval(eps[0]);
    int ep2 = hexval(eps[1]);
    struct usbdevfs_bulktransfer bt;
    i64 got;
    int ephi, eplo;

    if (ep < 0 || ep2 < 0) { outln("bad ep hex"); return 1; }
    ephi = ep; eplo = ep2;
    ep = (ephi << 4) | eplo;
    if (!(ep & 0x80)) { outln("read: ep must be IN (bit7 set)"); return 1; }
    if (count > (int)sizeof(iobuf)) count = (int)sizeof(iobuf);

    {
        i64 crc;
        if (claim_if(fd, ifn, &crc) != 0) {
            out("claim iface "); outdec((u64)ifn); out(" failed — ");
            outln(errname(crc));
            return 2;
        }
    }
    bt.ep = (u32)ep;
    bt.len = (u32)count;
    bt.timeout = (u32)tmo;
    bt.data = iobuf;
    got = x_ioctl(fd, USBDEVFS_BULK, &bt);
    release_if(fd, ifn);
    if (got < 0) {
        out("bulk in failed: "); outln(errname(got));
        return 2;
    }
    out("read "); outdec((u64)got); out(" bytes from ep 0x"); outhex2((u8)ep); out(" (iface "); outdec((u64)ifn); outln(")");
    {
        u64 show = (u64)got < 256 ? (u64)got : 256;
        hexdump(iobuf, show);
        if ((u64)got > 256) out("... (truncated display, full data in outfile if given)\n");
    }
    if (outfile) {
        /* O_APPEND: the capture shell-loop reuses the same filename every
         * second — truncate would destroy the previous chunk every iteration. */
        int of = (int)x_open(outfile, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (of < 0) { outln("outfile open failed"); return 2; }
        x_write(of, iobuf, (u64)got);
        x_close(of);
    }
    return 0;
}

/* Read USB string descriptors over ep0 (read-only, no interface claim).
 * iInterface in the config descriptor points at these: iface 3 -> string 8,
 * all others -> string 5.  The names identify the die's bulk channels
 * (the JSON config only names /bulk/s2, s2_da, s2_sdrdump, s2_remotefile,
 * e3t_sys-s2_hs, pc). */
static int ctrl_get_string(int fd, int index, int langid) {
    struct usbdevfs_ctrltransfer ct;
    u8 buf[256];
    int i;
    ct.bRequestType = 0x80;   /* device-to-host, standard, device */
    ct.bRequest = 0x06;       /* GET_DESCRIPTOR */
    ct.wValue = (u16)((0x03 << 8) | (index & 0xff));
    ct.wIndex = (u16)langid;
    ct.wLength = sizeof(buf);
    ct.timeout = 500;
    ct.data = buf;
    if (x_ioctl(fd, USBDEVFS_CONTROL, &ct) < 0) return -1;
    if (buf[1] != 0x03) return -1;
    out("str ");
    outdec((u64)index); out(" (len "); outdec((u64)buf[0]); out("): ");
    for (i = 2; i + 1 < (int)buf[0] && i < 128; i += 2) {
        u16 c = (u16)(buf[i] | (buf[i + 1] << 8));
        if (c >= 0x20 && c < 0x7f) { char ch = (char)c; x_write(1, &ch, 1); }
        else if (c == 0) { }
        else out("?");
    }
    out("\n");
    return 0;
}

static int cmd_strings(int fd) {
    int i, lang = 0x0409;
    struct usbdevfs_ctrltransfer ct;
    u8 dd[64];
    /* device descriptor: bString indices at offsets 14..17 */
    ct.bRequestType = 0x80; ct.bRequest = 0x06;
    ct.wValue = (u16)(0x01 << 8); ct.wIndex = 0; ct.wLength = sizeof(dd);
    ct.timeout = 500; ct.data = dd;
    if (x_ioctl(fd, USBDEVFS_CONTROL, &ct) < 0) { outln("device descriptor read failed"); return 2; }
    out("iManufacturer="); outdec((u64)dd[14]);
    out(" iProduct="); outdec((u64)dd[15]);
    out(" iSerial="); outdec((u64)dd[16]); outln("");
    /* langid table (string 0) */
    {
        u8 lb[16];
        ct.wValue = (u16)(0x03 << 8); ct.wIndex = 0; ct.wLength = sizeof(lb);
        ct.timeout = 500; ct.data = lb;
        if (x_ioctl(fd, USBDEVFS_CONTROL, &ct) >= 0 && lb[0] >= 4 && lb[1] == 0x03)
            lang = (int)(lb[2] | (lb[3] << 8));
    }
    out("langid=0x"); outhex16((u16)lang); outln("");
    for (i = 1; i < 16; i++) ctrl_get_string(fd, i, lang);
    return 0;
}

static int getenv_present(char **envp, const char *name) {
    int i;
    u64 nl = xstrlen(name);
    for (i = 0; envp && envp[i]; i++) {
        if (xstrlen(envp[i]) > nl) {
            u64 j;
            int eq = 1;
            for (j = 0; j < nl; j++) if (envp[i][j] != name[j]) { eq = 0; break; }
            if (eq && envp[i][nl] == '=') return 1;
        }
    }
    return 0;
}

static int cmd_send(int fd, int ifn, const char *eps, const char *hex, int tmo, char **envp) {
    int ep, ephi, eplo, n;
    struct usbdevfs_bulktransfer bt;
    static u8 sbuf[4096];

    if (!getenv_present(envp, "DIE_PROBE_ALLOW_SEND")) {
        outln("REFUSED: bulk OUT is gated. Set DIE_PROBE_ALLOW_SEND=1 after "
              "the write has been explicitly approved in the session log.");
        return 3;
    }
    ephi = hexval(eps[0]); eplo = hexval(eps[1]);
    if (ephi < 0 || eplo < 0) { outln("bad ep hex"); return 1; }
    ep = (ephi << 4) | eplo;
    if (ep & 0x80) { outln("send: ep must be OUT (bit7 clear)"); return 1; }
    n = hexparse(hex, sbuf, sizeof(sbuf));
    if (n <= 0) { outln("bad payload hex"); return 1; }

    {
        i64 crc;
        if (claim_if(fd, ifn, &crc) != 0) {
            out("claim iface "); outdec((u64)ifn); out(" failed — ");
            outln(errname(crc));
            return 2;
        }
    }
    bt.ep = (u32)ep;
    bt.len = (u32)n;
    bt.timeout = (u32)tmo;
    bt.data = sbuf;
    {
        i64 put = x_ioctl(fd, USBDEVFS_BULK, &bt);
        release_if(fd, ifn);
        if (put < 0) { out("bulk out failed: "); outln(errname(put)); return 2; }
        out("sent "); outdec((u64)put); out(" bytes to ep 0x"); outhex2((u8)ep);
        out(" (iface "); outdec((u64)ifn); outln(")");
    }
    return 0;
}

/* ---- Sparrow2 BootROM brload + minimal fastboot (usbfs, no libusb) ----
 * brload protocol (from /system/bin/brload, 2ca3:0040):
 *   OUT 4 B enuflag 0x7c2a5260 -> IN 'D' (0x44)
 *   OUT 16 B header [magic "BR*|", len, sum32, hdr_sum] -> IN 'J' (0x4a)
 *   OUT len B image -> IN 'I' (0x49)
 * fastboot (2ca3:d00d): ASCII command on EP 0x01, 64-byte response packets
 * on EP 0x81 ("OKAY"/"FAIL"/"INFO"/"DATA").
 */

#define BRLOAD_MAX    0x38000u
#define BRLOAD_MAGIC  0x7c2a5242u
#define BRLOAD_ENUFLAG 0x7c2a5260u
#define EP_BR_OUT     0x01u
#define EP_BR_IN      0x81u

static u8 filebuf[0x100000]; /* 1 MiB BSS — holds l1c.img (620 KiB) etc. */

static i64 bulk_xfer(int fd, u32 ep, void *buf, u32 len, u32 tmo) {
    struct usbdevfs_bulktransfer bt;
    bt.ep = ep; bt.len = len; bt.timeout = tmo; bt.data = buf;
    return x_ioctl(fd, USBDEVFS_BULK, &bt);
}

static int read_file(const char *path, u8 *buf, u64 max, u64 *out_len) {
    int f = (int)x_open(path, O_RDONLY, 0);
    u64 total = 0;
    if (f < 0) return -1;
    for (;;) {
        i64 n;
        if (total >= max) break;
        n = x_read(f, buf + total, max - total);
        if (n < 0) { x_close(f); return -1; }
        if (n == 0) break;
        total += (u64)n;
    }
    x_close(f);
    *out_len = total;
    return 0;
}

static u32 sum32le(const u8 *p, u64 len) {
    u32 s = 0; u64 i;
    for (i = 0; i + 3 < len; i += 4)
        s += (u32)p[i] | ((u32)p[i+1] << 8) | ((u32)p[i+2] << 16) | ((u32)p[i+3] << 24);
    return s;
}

static void put_le32(u8 *p, u32 v) {
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}

static void outc(char c) { x_write(1, &c, 1); }

static int wait_byte(int fd, u8 want, u32 tmo) {
    u8 b = 0;
    i64 n = bulk_xfer(fd, EP_BR_IN, &b, 1, tmo);
    if (n < 0) { out("  bulk in failed: "); outln(errname(n)); return -1; }
    if (n == 0) { outln("  bulk in: 0 bytes"); return -1; }
    if (b != want) {
        out("  expected '"); outc((char)want); out("' got 0x"); outhex2(b); outln("");
        return -1;
    }
    out("  got '"); outc((char)want); outln("'");
    return 0;
}

static int cmd_brload(int fd, const char *path, char **envp) {
    u8 hdr[16];
    u64 len = 0;
    u32 sum, hsum;
    i64 rc;

    if (!getenv_present(envp, "DIE_PROBE_ALLOW_SEND")) {
        outln("REFUSED: brload writes to the die. Set DIE_PROBE_ALLOW_SEND=1.");
        return 3;
    }
    if (read_file(path, filebuf, sizeof(filebuf), &len) != 0) {
        out("cannot read "); outln(path); return 2;
    }
    if (len == 0 || len > BRLOAD_MAX) {
        out("bad file size "); outdec(len); outln(""); return 2;
    }
    if (claim_if(fd, 0, &rc) != 0) {
        out("claim iface 0 failed — "); outln(errname(rc)); return 2;
    }
    out("brload: "); outdec(len); outln(" bytes");
    {
        u8 ef[4];
        put_le32(ef, BRLOAD_ENUFLAG);
        rc = bulk_xfer(fd, EP_BR_OUT, ef, 4, 2000);
        if (rc < 0) { out("  enuflag failed: "); outln(errname(rc)); release_if(fd, 0); return 2; }
        outln("  enuflag sent");
    }
    if (wait_byte(fd, 'D', 3000)) { release_if(fd, 0); return 2; }
    sum = sum32le(filebuf, len);
    hsum = BRLOAD_MAGIC + (u32)len + sum;
    put_le32(hdr, BRLOAD_MAGIC);
    put_le32(hdr + 4, (u32)len);
    put_le32(hdr + 8, sum);
    put_le32(hdr + 12, hsum);
    rc = bulk_xfer(fd, EP_BR_OUT, hdr, 16, 3000);
    if (rc < 0) { out("  header failed: "); outln(errname(rc)); release_if(fd, 0); return 2; }
    outln("  header sent");
    if (wait_byte(fd, 'J', 3000)) { release_if(fd, 0); return 2; }
    rc = bulk_xfer(fd, EP_BR_OUT, filebuf, (u32)len, 8000);
    if (rc < 0) { out("  image failed: "); outln(errname(rc)); release_if(fd, 0); return 2; }
    out("  image sent ("); outdec((u64)rc); outln(" bytes)");
    if (wait_byte(fd, 'I', 5000)) { release_if(fd, 0); return 2; }
    release_if(fd, 0);
    outln("brload OK");
    return 0;
}

static void print_pkt(const u8 *p, i64 n) {
    i64 i;
    for (i = 0; i < n; i++) {
        if (p[i] == 0) break;
        if (p[i] >= 0x20 && p[i] < 0x7f) outc((char)p[i]);
        else outc('.');
    }
    outln("");
}

static int fb_read_resp(int fd, char *tag4, u32 tmo) {
    u8 pkt[64];
    int rounds;
    tag4[0] = 0;
    for (rounds = 0; rounds < 64; rounds++) {
        i64 rc = bulk_xfer(fd, EP_BR_IN, pkt, sizeof(pkt), tmo);
        if (rc < 0) { out("  recv: "); outln(errname(rc)); return -1; }
        if (rc == 0) return -1;
        out("fb< "); print_pkt(pkt, rc);
        if (rc >= 4) {
            if (pkt[0]=='O' && pkt[1]=='K' && pkt[2]=='A' && pkt[3]=='Y') {
                tag4[0]='O'; tag4[1]='K'; tag4[2]='A'; tag4[3]='Y'; tag4[4]=0;
                return 0;
            }
            if (pkt[0]=='F' && pkt[1]=='A' && pkt[2]=='I' && pkt[3]=='L') {
                tag4[0]='F'; tag4[1]='A'; tag4[2]='I'; tag4[3]='L'; tag4[4]=0;
                return 1;
            }
            if (pkt[0]=='D' && pkt[1]=='A' && pkt[2]=='T' && pkt[3]=='A') {
                tag4[0]='D'; tag4[1]='A'; tag4[2]='T'; tag4[3]='A'; tag4[4]=0;
                return 2;
            }
        }
    }
    return -1;
}

static int cmd_fbcmd(int fd, const char *cmd, char **envp) {
    char tag[5];
    i64 rc;
    if (!getenv_present(envp, "DIE_PROBE_ALLOW_SEND")) {
        outln("REFUSED: fastboot writes to the die. Set DIE_PROBE_ALLOW_SEND=1.");
        return 3;
    }
    if (claim_if(fd, 0, &rc) != 0) {
        out("claim iface 0 failed — "); outln(errname(rc)); return 2;
    }
    out("fb> "); outln(cmd);
    rc = bulk_xfer(fd, EP_BR_OUT, (void *)cmd, (u32)xstrlen(cmd), 2000);
    if (rc < 0) { out("  send failed: "); outln(errname(rc)); release_if(fd, 0); return 2; }
    fb_read_resp(fd, tag, 3000);
    release_if(fd, 0);
    return 0;
}

static int cmd_fbdownload_flash(int fd, const char *part, const char *path, char **envp) {
    u64 len = 0, off = 0;
    char cmd[128], tag[5];
    i64 rc;
    int r, i;

    if (!getenv_present(envp, "DIE_PROBE_ALLOW_SEND")) {
        outln("REFUSED: fastboot writes to the die. Set DIE_PROBE_ALLOW_SEND=1.");
        return 3;
    }
    if (read_file(path, filebuf, sizeof(filebuf), &len) != 0) {
        out("cannot read "); outln(path); return 2;
    }
    if (len == 0 || len >= sizeof(filebuf)) {
        out("bad file size "); outdec(len); outln(""); return 2;
    }
    if (claim_if(fd, 0, &rc) != 0) {
        out("claim iface 0 failed — "); outln(errname(rc)); return 2;
    }

    /* build "download:%08x" */
    {
        const char *p = "download:";
        u64 o = 0;
        u32 v = (u32)len;
        while (*p) cmd[o++] = *p++;
        for (i = 7; i >= 0; i--) { cmd[o + (u64)i] = xdigit((u8)(v & 0xf)); v >>= 4; }
        cmd[o + 8] = 0;
    }
    out("fb> "); outln(cmd);
    rc = bulk_xfer(fd, EP_BR_OUT, cmd, (u32)xstrlen(cmd), 3000);
    if (rc < 0) { out("  send download cmd failed: "); outln(errname(rc)); release_if(fd, 0); return 2; }
    r = fb_read_resp(fd, tag, 5000);
    if (r != 2) { outln("  expected DATA response"); release_if(fd, 0); return 2; }

    /* send payload in 16 KiB chunks */
    while (off < len) {
        u32 chunk = (len - off) > 16384 ? 16384u : (u32)(len - off);
        rc = bulk_xfer(fd, EP_BR_OUT, filebuf + off, chunk, 10000);
        if (rc < 0) { out("  payload bulk out failed: "); outln(errname(rc)); release_if(fd, 0); return 2; }
        off += (u64)rc;
    }
    r = fb_read_resp(fd, tag, 10000);
    if (r != 0) { outln("  download did not return OKAY"); release_if(fd, 0); return 2; }

    if (part && part[0]) {
        const char *p = "flash:";
        u64 o = 0;
        while (*p) cmd[o++] = *p++;
        while (*part && o < 126) cmd[o++] = *part++;
        cmd[o] = 0;
        out("fb> "); outln(cmd);
        rc = bulk_xfer(fd, EP_BR_OUT, cmd, (u32)xstrlen(cmd), 3000);
        if (rc < 0) { out("  send flash cmd failed: "); outln(errname(rc)); release_if(fd, 0); return 2; }
        r = fb_read_resp(fd, tag, 15000);
        if (r != 0) { release_if(fd, 0); return 2; }
    }
    release_if(fd, 0);
    return 0;
}

static int cmd_fbupload(int fd, const char *cmd, const char *outfile, char **envp) {
    u8 pkt[64];
    i64 rc;
    u32 total = 0, got = 0;
    int of, i;

    if (!getenv_present(envp, "DIE_PROBE_ALLOW_SEND")) {
        outln("REFUSED: fastboot writes to the die. Set DIE_PROBE_ALLOW_SEND=1.");
        return 3;
    }
    if (claim_if(fd, 0, &rc) != 0) {
        out("claim iface 0 failed — "); outln(errname(rc)); return 2;
    }
    out("fb> "); outln(cmd);
    rc = bulk_xfer(fd, EP_BR_OUT, (void *)cmd, (u32)xstrlen(cmd), 3000);
    if (rc < 0) { out("  send failed: "); outln(errname(rc)); release_if(fd, 0); return 2; }

    /* Expect DATA<8-hex> */
    rc = bulk_xfer(fd, EP_BR_IN, pkt, sizeof(pkt), 5000);
    if (rc < 12 || pkt[0]!='D' || pkt[1]!='A' || pkt[2]!='T' || pkt[3]!='A') {
        out("fb< "); if (rc > 0) print_pkt(pkt, rc); else outln(errname(rc));
        release_if(fd, 0); return 2;
    }
    out("fb< "); print_pkt(pkt, rc);
    for (i = 4; i < 12; i++) {
        int hv = hexval((char)pkt[i]);
        if (hv < 0) { outln("bad DATA len"); release_if(fd, 0); return 2; }
        total = (total << 4) | (u32)hv;
    }

    of = (int)x_open(outfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (of < 0) { outln("outfile open failed"); release_if(fd, 0); return 2; }

    while (got < total) {
        u32 want = (total - got) > 16384u ? 16384u : (total - got);
        rc = bulk_xfer(fd, EP_BR_IN, iobuf, want, 10000);
        if (rc <= 0) {
            out("  data bulk in failed: "); outln(rc < 0 ? errname(rc) : "0 bytes");
            x_close(of); release_if(fd, 0); return 2;
        }
        x_write(of, iobuf, (u64)rc);
        got += (u32)rc;
    }
    x_close(of);

    /* Trailing OKAY/FAIL */
    {
        char tag[5];
        int r = fb_read_resp(fd, tag, 5000);
        release_if(fd, 0);
        out("uploaded "); outdec(got); out(" bytes -> "); outln(outfile);
        return r == 0 ? 0 : 2;
    }
}

static void usage(void) {
    outln("die_probe <devnode> <cmd> ...");
    outln("  map");
    outln("  consts            print usbfs ioctl constants (self-check)");
    outln("  strings           dump USB string descriptors (names the 11 bulk ifaces)");
    outln("  getdriver <if>...");
    outln("  claimtest <if>...");
    outln("  read <if> <ep_hex> <count> <timeout_ms> [outfile]");
    outln("  send <if> <ep_hex> <hexbytes> <timeout_ms>   (needs DIE_PROBE_ALLOW_SEND=1)");
    outln("  brload <bootarea.img>                        (2ca3:0040; needs DIE_PROBE_ALLOW_SEND=1)");
    outln("  fbgetvar                                     (18d1:d00d; getvar:all)");
    outln("  fboem <arg>                                  (18d1:d00d; oem <arg>)");
    outln("  fbraw <ascii-command>                        (18d1:d00d; exact command)");
    outln("  fbdownload <file>                            (18d1:d00d; download:<len> + payload)");
    outln("  fbflash <partition> <file>                   (18d1:d00d; download + flash:<part>)");
    outln("  fbupload <ascii-command> <outfile>           (18d1:d00d; DATA<len> bulk IN -> file)");
}

static void outhex32(u32 v) {
    char b[9];
    int i;
    for (i = 7; i >= 0; i--) { b[i] = xdigit(v & 0xf); v >>= 4; }
    b[8] = 0;
    out(b);
}
static void cmd_consts(void) {
    out("BULK             0x"); outhex32((u32)USBDEVFS_BULK); outln("");
    out("GETDRIVER        0x"); outhex32((u32)USBDEVFS_GETDRIVER); outln("");
    out("CLAIMINTERFACE   0x"); outhex32((u32)USBDEVFS_CLAIMINTERFACE); outln("");
    out("RELEASEINTERFACE 0x"); outhex32((u32)USBDEVFS_RELEASEINTERFACE); outln("");
    out("DISCONNECT_CLAIM 0x"); outhex32((u32)USBDEVFS_DISCONNECT_CLAIM); outln("");
}

int cmain(long *sp) {
    long argc = sp[0];
    char **argv = (char **)(sp + 1);
    char **envp = argv + argc + 1;
    int fd, ifn, count, tmo;
    const char *dev, *cmd;

    if (argc < 3) { usage(); return 1; }
    dev = argv[1];
    cmd = argv[2];

    fd = (int)x_open(dev, O_RDWR, 0);
    /* NB: O_RDWR is REQUIRED — usbfs returns EPERM for state-changing
     * ioctls (CLAIMINTERFACE/BULK) on O_RDONLY-opened nodes. The "SELinux
     * wall" seen 2026-11-30 was this bug (A/B-proven on identical hardware:
     * O_RDONLY=EPERM vs O_RDWR=OK/EBUSY). GETDRIVER works either way. */
    if (fd < 0) {
        out("open "); out(dev); out(" failed: "); outln(errname(fd));
        return 2;
    }

    if (cmd[0] == 'm' && cmd[1] == 'a' && cmd[2] == 'p') {
        return cmd_map(fd);
    }
    if (cmd[0] == 'c' && cmd[1] == 'o') {
        (void)fd;
        cmd_consts();
        return 0;
    }
    if (cmd[0] == 's' && cmd[1] == 't') {
        return cmd_strings(fd);
    }
    if (cmd[0] == 'g') {
        if (argc < 4) { usage(); return 1; }
        return cmd_getdriver(fd, (int)(argc - 3), argv + 3);
    }
    if (cmd[0] == 'c') {
        if (argc < 4) { usage(); return 1; }
        return cmd_claimtest(fd, (int)(argc - 3), argv + 3);
    }
    if (cmd[0] == 'r') {
        if (argc < 7) { usage(); return 1; }
        if (parse_if(argv[3], &ifn)) { outln("bad iface"); return 1; }
        count = 0; { const char *s = argv[5]; while (*s >= '0' && *s <= '9') { count = count*10 + (*s-'0'); s++; } }
        tmo = 0;   { const char *s = argv[6]; while (*s >= '0' && *s <= '9') { tmo = tmo*10 + (*s-'0'); s++; } }
        return cmd_read(fd, ifn, argv[4], count, tmo, argc > 7 ? argv[7] : 0);
    }
    if (cmd[0] == 's') {
        if (argc < 7) { usage(); return 1; }
        if (parse_if(argv[3], &ifn)) { outln("bad iface"); return 1; }
        tmo = 0; { const char *s = argv[6]; while (*s >= '0' && *s <= '9') { tmo = tmo*10 + (*s-'0'); s++; } }
        return cmd_send(fd, ifn, argv[4], argv[5], tmo, envp);
    }
    if (cmd[0] == 'b' && cmd[1] == 'r') {
        if (argc < 4) { usage(); return 1; }
        return cmd_brload(fd, argv[3], envp);
    }
    if (cmd[0] == 'f' && cmd[1] == 'b') {
        static char cmdbuf[128];
        u64 o = 0;
        if (argc < 3) { usage(); return 1; }
        if (cmd[2] == 'g') return cmd_fbcmd(fd, "getvar:all", envp);
        if (argc < 4) { usage(); return 1; }
        if (cmd[2] == 'r') return cmd_fbcmd(fd, argv[3], envp);
        if (cmd[2] == 'd') return cmd_fbdownload_flash(fd, 0, argv[3], envp);
        if (cmd[2] == 'f') {
            if (argc < 5) { usage(); return 1; }
            return cmd_fbdownload_flash(fd, argv[3], argv[4], envp);
        }
        if (cmd[2] == 'u') {
            if (argc < 5) { usage(); return 1; }
            return cmd_fbupload(fd, argv[3], argv[4], envp);
        }
        if (cmd[2] == 'o') {
            const char *a = "oem ";
            const char *s;
            while (*a) cmdbuf[o++] = *a++;
            s = argv[3];
            while (*s && o < 127) cmdbuf[o++] = *s++;
            cmdbuf[o] = 0;
            return cmd_fbcmd(fd, cmdbuf, envp);
        }
    }
    usage();
    return 1;
}

__attribute__((naked)) void _start(void) {
    asm volatile(
        "mov x0, sp\n"
        "bl cmain\n"
        "mov x8, #94\n"       /* exit_group */
        "svc #0\n"
    );
}
