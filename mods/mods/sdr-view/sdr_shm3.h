/* SHM v3: native-resolution analog video shared between s2_sdr_daemon (writer) and
 * mod_sdr_view (reader) at /tmp/odji-sdr-shm.bin.
 *
 * Types only, plain C base types: included by the freestanding daemon
 * (sdr/s2_sdr_daemon.c), by the Android mod and by the host tests.
 *
 * The daemon publishes the deinterlaced frame at its native size (640x480 NTSC,
 * 640x576 PAL) or a single field tagged FIELD|parity (BOB/RAW), and the presenter
 * scales it ONCE, filtered, straight into the 1920x1080 OLED surface. Non-video
 * screens (scan card, legacy UI) stay 640x360 tagged UI and use the exact 3x path.
 *
 * Slots: 3, rotating. The build slot is always the one committed two commits ago,
 * so a presenter still reading the previous commit is never overwritten.
 *
 * Seqlock per slot: the writer stores slot.gen (new field id) BEFORE touching its
 * pixels, then raises rows_ready as rows become final. A reader samples gen, reads
 * rows below rows_ready, issues an acquire fence and re-checks gen: a change means
 * the slot was recycled under it (drop that read). */
#ifndef SDR_SHM3_H
#define SDR_SHM3_H

#define SDR_SHM3_MAGIC    0x53484d33u /* "3MHS" */
#define SDR_SHM3_VERSION  1u
#define SHM3_MAX_W        640u
#define SHM3_MAX_H        576u
#define SHM3_NSLOTS       3u
#define SHM3_OVL_W        640u
#define SHM3_OVL_H        16u   /* top info bar / legacy REC pill, ARGB, alpha 0 = transparent */
#define SHM3_UI_W         640u
#define SHM3_UI_H         360u

/* slot.fmt */
#define SHM3_FMT_FIELD    1u    /* stored rows are ONE field; frame_h = 2*h */
#define SHM3_FMT_PARITY   2u    /* that field occupies the odd frame lines */
#define SHM3_FMT_NEAREST  4u    /* nearest-neighbour scaling (RAW CLR) */
#define SHM3_FMT_UI       8u    /* 640x360 UI canvas: legacy exact 3x integer path */
#define SHM3_FMT_YUV      16u   /* HYBRID preset: each stored row is 2*w bytes at a pitch of 2*stride bytes,
                                   Y[w] then Cb[w/2], Cr[w/2] (BT.709 video range), not ARGB */

/* present_mode / scaler_mode (menu ANALOG FPV rows) */
#define SHM3_PRESENT_FIELD 0u   /* tear-free: flip once per complete field (default) */
#define SHM3_PRESENT_STRIP 1u   /* lowest latency: flip after every strip, may tear */
#define SHM3_PRESENT_RACE  2u   /* FAST preset (G3): rows go straight into the buffer on the panel, panel paced to the camera */
#define SHM3_SCALER_SMOOTH 0u   /* bilinear */
#define SHM3_SCALER_SHARP  1u   /* Catmull-Rom horizontal + bilinear vertical */
#define SHM3_SCALER_NATIVE2X 2u /* 4:3 NTSC: exact 2x2 pixels, 1280x960 centred (PAL / other sizes: smooth) */

typedef struct {
    volatile unsigned gen;          /* field id (never 0 once written) */
    unsigned w, h, stride;          /* stored rows: w x h, stride in pixels */
    unsigned frame_h;               /* displayed frame height (2*h for FIELD) */
    unsigned fmt;                   /* SHM3_FMT_* */
    volatile unsigned rows_ready;   /* stored rows [0..rows_ready) are final for this gen */
    unsigned reserved0;
    unsigned long long ts_us;       /* CLOCK_MONOTONIC when the last rows were published */
    unsigned reserved[6];
} sdr_shm3_slot_t;

typedef struct {
    /* 0x000 */ unsigned magic, version, hdr_size, nslots;
    /* 0x010 */ unsigned max_w, max_h, ovl_w, ovl_h;
    /* 0x020 */ volatile unsigned pub_seq;      /* futex word: bumped on every stage AND commit */
                volatile unsigned commit_seq;   /* bumped once per complete frame */
                volatile unsigned active_slot;  /* last committed slot */
                volatile unsigned build_slot;   /* slot being staged (see slot[].gen) */
    /* 0x030 */ unsigned mode;                  /* 0=digital, 1=analog, 2=scanning */
                unsigned freq_mhz;
                int      signal_db;
                unsigned ant_sel;
    /* 0x040 */ unsigned hsync_score;
                unsigned flags;                 /* same bit meanings as SHM2 sdr_shm_buf.flags */
                unsigned hud_meta;              /* same packing as SHM2 reserved3 */
                unsigned present_mode;          /* SHM3_PRESENT_* */
    /* 0x050 */ unsigned scaler_mode;           /* SHM3_SCALER_* */
                volatile unsigned ovl_gen;      /* bumped whenever ovl[] changes */
                unsigned long long frame_ts_us; /* CLOCK_MONOTONIC of the last commit */
    /* 0x060 */ unsigned reserved[8];
    /* 0x080 */ sdr_shm3_slot_t slot[SHM3_NSLOTS];
    /* 0x140 */ unsigned reserved2[48];
    /* 0x200 */ unsigned ovl[SHM3_OVL_W * SHM3_OVL_H];
    /* 0xa200 */ unsigned pixels[SHM3_NSLOTS][SHM3_MAX_W * SHM3_MAX_H];
} sdr_shm3_t;

_Static_assert(sizeof(sdr_shm3_slot_t) == 64, "sdr_shm3_slot_t != 64 B");
_Static_assert(__builtin_offsetof(sdr_shm3_t, slot) == 0x80, "sdr_shm3_t.slot offset");
_Static_assert(__builtin_offsetof(sdr_shm3_t, ovl) == 0x200, "sdr_shm3_t.ovl offset");
_Static_assert(__builtin_offsetof(sdr_shm3_t, pixels) == 0xa200, "sdr_shm3_t.pixels offset");

/* Build slot for the next frame: the one committed two commits ago. */
static inline unsigned sdr_shm3_next_slot(unsigned active_slot)
{
    return (active_slot + 1u) % SHM3_NSLOTS;
}

/* Frame rows [0..n) that are renderable once `rows_ready` stored rows are final.
 * A progressive/deinterlaced frame row needs only itself; a FIELD frame row
 * fy maps to stored row (fy - parity)/2 and its successor (bilinear), so the
 * last renderable frame row is the one just before rows_ready's partner. */
static inline unsigned sdr_shm3_frame_rows_ready(unsigned fmt, unsigned h, unsigned rows_ready)
{
    if (rows_ready >= h) return (fmt & SHM3_FMT_FIELD) ? 2u * h : h;
    if (!(fmt & SHM3_FMT_FIELD)) return rows_ready;
    if (rows_ready < 2u) return 0u;
    unsigned par = (fmt & SHM3_FMT_PARITY) ? 1u : 0u;
    /* frame row fy uses stored rows floor((fy-par)/2) and +1: need +1 < rows_ready */
    return 2u * (rows_ready - 1u) + par;
}

#endif /* SDR_SHM3_H */
