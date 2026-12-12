/*
 * s2_ap_hook.c — Volatile Sparrow2 AP Cortex-M7 SDR hook for DJI Goggles N3 (fw 01.00.0900).
 *
 * Installed strictly in volatile AP ITCM at 0x00051000 (MPU R0 RX) by patching 1 word
 * in AP's do_system_init table (0x00000890: omc_init 0x00028781 -> 0x00051001).
 * Writable .bss lives at 0x61180000 (former LK SRAM, already RW in stock AP MPU R4).
 *
 * Programs unused MPU region R12 to map 0x73000000..0x733fffff (4 MiB SHARERAM/HARQRAM)
 * full RW so AP can directly read the 0x731d8000 Hardware I/Q DMA buffer and 0x731b6850 shminfo.
 *
 * Incorporates adv25 static verification findings F1-F6:
 *  - F1: reads live dump engine base pointer from L1C DTCM *(0x71201ddc) (fallback 0x50020000)
 *  - F2/F3: uses verified stock clock/reset sequence (base+0x34=1, 0x4000504c..0xb4=0x40060)
 *           and stock Mode A default cfg=0x00130001 (bit8=0)
 *  - F4: bounds CMD_BENCH_TX reads strictly within 0x1e8000 (no OOB past I/Q buffer)
 *  - F5: opens usb0bulk10 cleanly with stock pool settings (zero unverified struct pokes)
 *  - F6: receive-only write guard blocks TXDFE (0x52080000..0x5209ffff) and CP/TX release regs
 */

#include <stdint.h>
#include <stddef.h>
#ifdef TARGET_G3_1400
#include "s2_cp_offload.h"
#endif

typedef int      (*omc_init_fn)(void);
typedef void     (*ap_log_fn)(int level, const char *fmt, ...);
typedef int      (*kal_task_create_fn)(void **handle, const void *attr);
typedef void     (*vtask_delay_fn)(uint32_t ticks);
typedef uint32_t (*xtask_tick_fn)(void);
typedef void    *(*dev_find_name_fn)(const char *name);
typedef void    *(*dev_open_id_fn)(uint32_t dev_id, uint16_t flags);
typedef int      (*dev_read_fn)(void *dev, uint32_t off, void *buf, uint32_t len);
typedef int      (*dev_write_fn)(void *dev, uint32_t off, const void *buf, uint32_t len);

#ifdef TARGET_G3_1400
/* ---- Verified G3 (e3t_zv902, fw 01.00.1400) AP Thumb-2 symbols (bit0 = 1) ---- */
#define STOCK_OMC_INIT   ((omc_init_fn)0x0000a625u)
#define AP_LOG           ((ap_log_fn)0x00006409u)
#define KAL_TASK_CREATE  ((kal_task_create_fn)0x0001e3d1u)
#define VTASK_DELAY      ((vtask_delay_fn)0x00031809u)
#define XTASK_GET_TICK   ((xtask_tick_fn)0x000350edu)
#define DEV_FIND_NAME    ((dev_find_name_fn)0x0000e311u)
#define DEV_OPEN_ID      ((dev_open_id_fn)0x0000e36du)
#define DEV_READ         ((dev_read_fn)0x0000e399u)
#define DEV_WRITE        ((dev_write_fn)0x0000e425u)
#else
/* ---- Verified N3 01.00.0900 AP Thumb-2 symbols (bit0 = 1) ---- */
#define STOCK_OMC_INIT   ((omc_init_fn)0x00028781u)
#define AP_LOG           ((ap_log_fn)0x0000587du)
#define KAL_TASK_CREATE  ((kal_task_create_fn)0x00023391u)
#define VTASK_DELAY      ((vtask_delay_fn)0x0003a7d9u)
#define XTASK_GET_TICK   ((xtask_tick_fn)0x0003f6e9u)
#define DEV_FIND_NAME    ((dev_find_name_fn)0x0000e4cdu)
#define DEV_OPEN_ID      ((dev_open_id_fn)0x0000e529u)
#define DEV_READ         ((dev_read_fn)0x0000e555u)
#define DEV_WRITE        ((dev_write_fn)0x0000e5e1u)
#endif

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

/* Cortex-M7 MPU registers */
#define MPU_RNR   0xe000ed98u
#define MPU_RBAR  0xe000ed9cu
#define MPU_RASR  0xe000eda0u

#ifdef TARGET_G3_1400
/* Live L1C dump base pointer (AP view of L1C DTCM 0x20002780), RXDFE_DUMP_CTRL & I/Q DMA buffer */
#define L1C_DUMP_BASE_PTR  0x71202780u
#define L1C_RXDFE_DUMP_CTL 0x71203634u
/* Hardware-verified uncontested G3 SHARERAM (0x731d8000..0x731effff is live L1C RAM,
 * 0x73200000..0x7327ffff is live stock RXDFE buffer, 0x73280000..0x733bdfff is 100%
 * inside CP MPU R10 SRD=0x83 L1 D-Cached window, 0x733be000..0x733bffff is CP .bss,
 * and 0x733c0000+ is live DMA Ch0). */
#define IQ_DUMP_DST        0x73280000u
#define IQ_DUMP_MAX        0x00135000u  /* 1,265,664 B (0x73280000..0x733b4fff: 44 KiB clear below Ch0 & in CP R10!) */
#else
/* Live L1C dump base pointer (AP view of L1C DTCM 0x20001ddc), RXDFE_DUMP_CTRL & I/Q DMA buffer */
#define L1C_DUMP_BASE_PTR  0x71201ddcu
#define L1C_RXDFE_DUMP_CTL 0x71202e64u
#define IQ_DUMP_DST        0x731d8000u
#define IQ_DUMP_MAX        0x001e8000u  /* ~1.95 MiB (verified via shminfo @ 0x731b6850) */
#endif
#define IQ_DUMP_FALLBACK   0x50020000u

/* Binary USB 3.0 protocol */
#define ODJI_MAGIC        0x494a444fu  /* "ODJI" little-endian */
#define CMD_PING          1u
#define CMD_R32           2u
#define CMD_W32           3u
#define CMD_READ_MEM      4u
#define CMD_IQ_CAPTURE    5u
#define CMD_BENCH_TX      6u
#define CMD_IQ_ARM_ONLY   7u
#define CMD_W32_BATCH     8u
#define CMD_TUNE_5G       9u
#define CMD_SET_BW        10u
#define CMD_SCAN_CH       11u
#define CMD_IQ_STREAM_I8     12u
#define CMD_IQ_STREAM_RAW    13u  /* a0=bytes, a1=ant_mask(4/8/0xc), a2=bw(0=keep,4=15.36M,5=30.72M), a3=tap */
#define CMD_RESTORE_DIGITAL  14u
#define CMD_IQ_FIELD_FM      15u  /* a0=fm_bytes, a1=ant(0..3=1ant,4=DUAL23 0x0c), a2=bw, a3=flags */
#define CMD_SET_RX_GAIN      16u  /* a0=idx(0..11, 10=stock, 0xff=restore) or 0x80000000|(r21<<8)|r25, a1=rfic_mask(0=both) */

#ifdef TARGET_G3_1400
#define G3_SCAN_SLOT0_A      0x71286ab0u  /* bw0 << 16 | nf0 (stock 0x00040a00) */
#define G3_SCAN_SLOT1_A      0x71286ab8u  /* nf1 << 16 | flag (stock 0x08560001) */
#define G3_SCAN_SLOT1_BW     0x71286abcu  /* bw1 (stock 0x00000005) */
#define G3_SCAN_SLOT0_B      0x71286ac4u  /* bw0 << 16 | nf0 mirror (stock 0x00040a00) */
#define G3_SCAN_SLOT1_B      0x71286ac8u  /* bw1 << 16 | nf1 mirror (stock 0x00050856) */
#define L1C_SCAN_BW          G3_SCAN_SLOT0_A
#define L1C_RF_CUR_NF        0x71248f7cu  /* cur_bw << 16 | cur_nf */
#define L1C_RF_DWELL_MS      0x71248f48u  /* low16 = elapsed ms in 160 ms dwell window */
#define L1C_RF_RX_STATE      0x71248f4cu  /* byte2 (bits 23:16): 0=deaf/muted (-30 dB), 1/2=live 5.8 GHz RX */
#else
#define L1C_SCAN_BW          0x7125331cu
#define L1C_SCAN_SLOT0       0x71253324u
#define L1C_SCAN_SLOT1       0x71253328u
#define L1C_RF_CUR_NF        0x71238dacu
#endif

struct __attribute__((packed)) odji_req {
    uint32_t magic;
    uint32_t cmd;
    uint32_t a0;
    uint32_t a1;
    uint32_t a2;
    uint32_t a3;
};

struct __attribute__((packed)) odji_rsp {
    uint32_t magic;
    uint32_t cmd;
    uint32_t status;
    uint32_t len;
};

/* kal_task_attr_t (40 bytes, verified at 0x00048790 & kal_task_create 0x23390) */
struct kal_task_attr {
    const char *name;
    void       *stack_buf;
    uint32_t    stack_size;
    uint32_t    priority;
    uint32_t    flags;
    void      (*entry)(void *);
    void       *arg;
    uint32_t    rsv[3];
};

static void    *g_task_handle;
static void    *g_tx_task_handle;
static uint32_t g_mmio_buf[512];   /* 2 KiB scratch for safe 32-bit MMIO reads */
static uint8_t  g_rx_buf[2048];
/* DMA stall log, pinned first in .bss (0x61180000, s2_ap_hook.ld) for CMD_READ_MEM ("stalllog"):
 * [0] events, [1] foreign RXDFE_DUMP_CTL writes undone, [2] last foreign CTL, [3] tick of last
 * DMA progress, [4] event open; then 16 x {start tick, ms without DMA progress, RX_STATE, CUR_NF,
 * DUMP_CTL, 0 x11}. 2026-12-10: during stalls the dump engine's ring/base/cfg and the RFIC SPI
 * command words were unchanged; the source is the stock receiver's frame detector false-triggering
 * on strong in-band signals (1/min quiet, ~17/s next to a VTX). Not fixed: parking the L1C2 1 ms
 * task or masking the detector both break cold DMA arms. Hidden instead by the gap filler (FM flag
 * 8192): [5] gaps filled, [6] output bytes of the last fill, [7] measured ring rate (B / 2^20 DWT). */
static uint32_t g_diag[8 + 16 * 16] __attribute__((section(".bss.odji_diag")));
static uint8_t  g_stream_buf[65536]; /* 64 KiB TX packing buffer in former LK SRAM */
#define FM_FIELD_MAX_BYTES 327680u   /* 320 KiB = 21.33 ms @ 15.36 MSPS = full 288-line PAL / 240-line NTSC field */
static uint8_t  g_fm_field[FM_FIELD_MAX_BYTES];

/* Async ping-pong USB 3.0 TX ring (32 x 8 KiB = 256 KiB aliased inside g_fm_field -> ZERO extra BSS!).
 * 8 KiB slots (0.533 ms @ 15.36 MSPS, exact 4 x 2048 B CherryUSB packets) align cleanly with the
 * 1.000 ms FreeRTOS tick so odji_usb_tx_task NEVER misses a tick waiting for 32 KiB, batches up to
 * 32 KiB contiguous ready slots in one DWC3 DMA call, and slashes tail drain from ~3 ms to ~0.3 ms! */
#define TX_RING_SLOTS 32u
#define TX_RING_MASK  (TX_RING_SLOTS - 1u)
#define TX_SLOT_BYTES 8192u
static uint32_t          g_tx_len[TX_RING_SLOTS];
static volatile uint32_t g_tx_wr = 0u;
static volatile uint32_t g_tx_rd = 0u;
static volatile int      g_tx_err = 0;
static volatile void    *g_tx_dev = NULL;
static volatile uint32_t g_last_stream_overruns = 0u;
static volatile uint32_t g_last_stream_tx_diag  = 0u; /* bits 0..5=drain_ms, bits 6..9=tx_full_waits */
static uint32_t g_warm_ctl;
static uint32_t g_warm_rd_off;
static uint32_t g_warm_wr;          /* DMA offset at the last poll of the last warm epoch */
static uint32_t g_warm_tk;          /* tick when that epoch's warm state was saved */
static uint32_t g_warm_fm_state[5]; /* 1-ant: [0]=ps,[1]=praw,[2]=pb; 2-ant: [0]=pA,[1]=pB,[2]=prawA,[3]=prawB,[4]=pb */
static int32_t  g_warm_dc_q10[4];   /* [0]=dcAi,[1]=dcAq,[2]=dcBi,[3]=dcBq */
static uint32_t g_warm_ma_ab[2];    /* [0]=maA,[1]=maB */
static uint32_t g_warm_mean_abs;
/* gap filler across epochs, reader-relative: [0]=fill_pending [1]=gap offset [2]=off_env [3]=off_env_ok [4]=last_adv_c [5]=cyc0 */
static uint32_t g_warm_gf[7];   /* [6] = rate_q20 the envelope was projected with (O07) */
static uint8_t  g_warm_dup2;        /* 1 if 2-ant RXDFE DMA writes 16 B/sample half-updated beats */
#ifdef TARGET_G3_1400
static uint8_t  g_cp_need_reseed;   /* 1 = force CP cold DC/envelope seed on next chunk */

/* Start a CP job; returns its sequence number (0 = CP not ready). The control block belongs to the CP
 * until cp_wait_job() returned for it. */
static __attribute__((noinline)) uint32_t cp_submit_job(
    uint32_t op, uint32_t flags, uint32_t src, uint32_t dst, uint32_t ns, uint32_t active_hint)
{
    cp_ctrl_t *cp = (cp_ctrl_t *)(uintptr_t)CP_CTRL_ADDR;
    if (cp->cp_ready != CP_READY_MAGIC) return 0u;
    uint32_t seq = cp->req_seq + 1u;   /* not done_seq: a timed-out job may still complete under its old seq */
    if (seq == 0u) seq = 1u;
    cp->op          = op;
    cp->flags       = flags;
    cp->src_addr    = src;
    cp->dst_addr    = dst;
    cp->n_samps     = ns;
    cp->active_hint = active_hint;
    cp->magic       = CP_CTRL_MAGIC;
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    cp->req_seq     = seq;
    return seq;
}

static __attribute__((noinline)) int cp_wait_job(uint32_t seq, uint32_t *out_ma)
{
    cp_ctrl_t *cp = (cp_ctrl_t *)(uintptr_t)CP_CTRL_ADDR;
    uint32_t t0 = XTASK_GET_TICK();
    while (cp->done_seq != seq) {
        uint32_t dt = XTASK_GET_TICK() - t0;
        if (dt > 60u) return 0;
        if (dt >= 2u) VTASK_DELAY(1);
    }
    __asm__ volatile("dmb sy\n\t" ::: "memory");
    if (out_ma) *out_ma = cp->out_mean_abs;
    return 1;
}

static __attribute__((noinline)) int cp_exec_job(
    uint32_t op, uint32_t flags, uint32_t src, uint32_t dst,
    uint32_t ns, uint32_t active_hint, uint32_t *out_ma)
{
    const uint32_t seq = cp_submit_job(op, flags, src, dst, ns, active_hint);
    return seq ? cp_wait_job(seq, out_ma) : 0;
}

static inline void cp_idle_hint(void)
{
    cp_ctrl_t *cp = (cp_ctrl_t *)(uintptr_t)CP_CTRL_ADDR;
    if (cp->cp_ready == CP_READY_MAGIC) cp->active_hint = 0u;
}
#endif

static uint32_t get_live_dump_base(void);

static __attribute__((noinline)) void rxdfe_stop_dma(uint32_t base)
{
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
}

static __attribute__((noinline)) uint32_t rxdfe_arm_dma_nowait(
    uint32_t base, uint32_t ring_base, uint32_t ring_len,
    uint32_t dma_cfg, uint32_t sf_count, uint32_t expected_ctl)
{
    uint32_t old_wr = REG32(base + 0x5cu);
    rxdfe_stop_dma(base);
    VTASK_DELAY(1);
    REG32(base + 0x38u) = 0u;
    REG32(base + 0x20u) = 0x55aau;
    REG32(base + 0x24u) = dma_cfg;
    REG32(base + 0x28u) = ring_len;
    REG32(base + 0x2cu) = ring_base;
    (void)REG32(base + 0x5cu);
    REG32(base + 0x5cu) = 0u;
    REG32(base + 0x30u) = 1u;
    __asm__ volatile("isb sy\n\tdsb sy\n\t" ::: "memory");
    REG32(base + 0x30u) = 0u;

    REG32(L1C_RXDFE_DUMP_CTL + 0x04u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x08u) = sf_count & 0xffffu;
    REG32(L1C_RXDFE_DUMP_CTL + 0x0cu) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x10u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x14u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x20u) = 0u;
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;
    return old_wr;
}

static __attribute__((noinline)) int rxdfe_arm_dma_wait(
    uint32_t base, uint32_t ring_base, uint32_t ring_len,
    uint32_t dma_cfg, uint32_t expected_ctl, uint32_t wait_span, uint32_t *out_start_wr)
{
    uint32_t old_wr = rxdfe_arm_dma_nowait(base, ring_base, ring_len, dma_cfg, 0xffffu, expected_ctl);
    for (uint32_t w = 0u; w < 200u; w++) {
        uint32_t cur = REG32(base + 0x5cu);
        uint32_t dsf = (REG32(L1C_RXDFE_DUMP_CTL + 0x10u) >> 16) & 0xffffu;
        int ok_lo = (wait_span < ring_len) ? (cur > ring_base) : (cur >= ring_base);
        if (ok_lo && cur < ring_base + wait_span && (cur != old_wr || dsf > 0u)) {
            *out_start_wr = cur;
            return 1;
        }
        VTASK_DELAY(1);
    }
    return 0;
}

static void stop_warm_dma_if_active(void)
{
    if (g_warm_ctl != 0u) {
        rxdfe_stop_dma(get_live_dump_base());
        g_warm_ctl = 0u;
    }
#ifdef TARGET_G3_1400
    cp_idle_hint();
#endif
}

static int usb_send_all(void *dev, const uint8_t *src, uint32_t len);
static int send_rsp(void *dev, uint32_t cmd, uint32_t status,
                    const void *payload, uint32_t len);

#ifdef TARGET_G3_1400
/* usb0bulk10 TX request pool upgrade (ported from djAI, MIT; same G3 AP firmware: DEV_READ / DEV_WRITE match).
 * The stock bulk write memcpys into pooled 2 KiB requests and queues each one separately (~20 M7 cycles/byte).
 * Re-pointing the pooled requests to 24 KiB buffers cuts the request count 12x.
 *   pool = *(dev + 0x98) + 4;  pool_get(pool, tmo_ms) @0x21bd8 -> req (NULL if empty)
 *   req[0] = buf, req[2] = capacity (stock 0x800), req[3] = len;  pool_put(req) @0x21ca8 */
typedef void *(*usb_pool_get_fn)(void *pool, uint32_t tmo_ms);
typedef void  (*usb_pool_put_fn)(void *req);
#define USB_POOL_GET     ((usb_pool_get_fn)0x00021bd9u)
#define USB_POOL_PUT     ((usb_pool_put_fn)0x00021ca9u)
#define USB_REQ_STOCK_SZ 0x800u
#define USB_REQ_BIG_N    4u            /* 96 KiB: what the hook's 512 KiB .bss has left */
#define USB_REQ_BIG_SZ   24576u        /* 3 x 8 KiB TX slots, a multiple of the 1024 B SS packet */
static uint8_t  g_usb_req_big[USB_REQ_BIG_N][USB_REQ_BIG_SZ] __attribute__((aligned(32)));
static uint32_t g_usb_req_big_used;    /* big buffers handed out (0..USB_REQ_BIG_N), once per radio boot */

static void usb_tx_pool_upgrade(void *dev)
{
    if (dev == NULL || g_usb_req_big_used >= USB_REQ_BIG_N) return;
    uint32_t pbase = REG32((uintptr_t)dev + 0x98u);
    if (pbase < 0x20000000u || pbase >= 0x62000000u || (pbase & 3u) != 0u) return;
    void *pool = (void *)(uintptr_t)(pbase + 4u);
    uint32_t *got[8];
    uint32_t n = 0u;
    while (n < 8u) {
        uint32_t *r = (uint32_t *)USB_POOL_GET(pool, 0u);
        if (r == NULL) break;
        got[n++] = r;
    }
    for (uint32_t i = 0u; i < n; i++) {
        uint32_t *r = got[i];
        if (g_usb_req_big_used < USB_REQ_BIG_N && r[2] == USB_REQ_STOCK_SZ) {
            r[0] = (uint32_t)(uintptr_t)g_usb_req_big[g_usb_req_big_used++];
            r[2] = USB_REQ_BIG_SZ;
        }
        USB_POOL_PUT(r);
    }
}
#endif

static void odji_usb_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t rd = g_tx_rd;
        uint32_t wr = g_tx_wr;
        uint32_t avail = wr - rd;
        /* Send as soon as one slot (data or the 16 B epoch header) is ready: waiting for a 2nd
         * slot cost a whole extra 1 ms tick for most slots (~0.9 ms mean added latency in a
         * tick model); coalescing below still merges whatever is already queued. */
        if (avail == 0u) {
            VTASK_DELAY(1);
            continue;
        }
        __asm__ volatile("dmb sy\n\t" ::: "memory");
        uint32_t slot = rd & TX_RING_MASK;
        uint32_t len = g_tx_len[slot];
        void *dev = (void *)g_tx_dev;
        /* Coalesce up to 8 contiguous full 8 KiB slots (<= 64 KiB) into one DWC3 burst
         * without crossing the ring wrap boundary or merging a short final slot. */
        uint32_t batch_slots = 1u;
        if (len == TX_SLOT_BYTES) {
            uint32_t max_b = TX_RING_SLOTS - slot;
            if (avail < max_b) max_b = avail;
            uint32_t cap = 8u;
#ifdef TARGET_G3_1400
            if (g_usb_req_big_used != 0u) cap = USB_REQ_BIG_SZ / TX_SLOT_BYTES;   /* one big request per DEV_WRITE */
#else
            cap = 1u;   /* N3: stock 2048 B TX pool not upgraded -> don't coalesce, bound pool pressure */
#endif
            if (max_b > cap) max_b = cap;
            while (batch_slots < max_b && g_tx_len[slot + batch_slots] == TX_SLOT_BYTES) {
                len += TX_SLOT_BYTES;
                batch_slots++;
            }
        }
        if (dev && len > 0u && !g_tx_err) {
            if (usb_send_all(dev, g_fm_field + (slot * TX_SLOT_BYTES), len) < 0) {
                g_tx_err = 1;
            }
        }
        __asm__ volatile("dmb sy\n\t" ::: "memory");
        g_tx_rd = rd + batch_slots;
    }
}

/* Map 0x73000000..0x733fffff (4 MiB SHARERAM/HARQRAM) RW Normal Non-Cacheable via MPU R12
 * (Normal memory enables AXI INCR8 bursts via LDMIA even with Cortex-M7 D-cache off). */
static void map_shareram_mpu_r12(void)
{
    REG32(MPU_RNR)  = 12u;
    REG32(MPU_RBAR) = 0x73000000u | 0x10u | 12u;
    /* XN=1, AP=3 full RW, TEX=1 C=0 B=0 S=0 (Normal Non-Cacheable), SIZE=21 (4 MiB), EN=1 */
    REG32(MPU_RASR) = 0x1308002bu;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
}

/* Receive-only address write guard (adv25 F6): forbid TXDFE and CP/TX reset/release regs */
static int is_write_forbidden(uint32_t addr)
{
    if (addr >= 0x52080000u && addr < 0x520a0000u) return 1; /* TXDFETOP/TXDFE/TXSRP/TXBRP */
    if (addr >= 0x50013150u && addr < 0x50013160u) return 1; /* CP/TX core release regs */
    return 0;
}

static uint32_t get_live_dump_base(void)
{
    uint32_t base = REG32(L1C_DUMP_BASE_PTR);
    if (base < 0x50000000u || base > 0x53000000u || (base & 0xfffu) != 0u) {
        base = IQ_DUMP_FALLBACK;
    }
    return base;
}

/* Receive-only 5 GHz NF band validator (5.13-5.249 GHz & expanded Band 4: 5.4705-5.9695 GHz) */
static int is_valid_n3_5g_nf(uint32_t nf)
{
    if (nf >= 0x0810u && nf <= 0x0887u) return 1; /* 5130.0 .. 5249.0 MHz */
    if (nf >= 0x08ecu && nf <= 0x0adfu) return 1; /* 5470.5 .. 5969.5 MHz (all 48 analog FPV ch) */
    return 0;
}

#ifdef TARGET_G3_1400
/* G3 (01.00.1400) Hardware RFIC RX Gain Control (strictly RX-only, Bank 0 regs 0x21/0x25/0x29/0x2d).
 * Dual RFIC chips: CH0 @ 0x52008800 (RX0/RX1), CH1 @ 0x52009000 (ANT2/ANT3).
 * Also updates the 54 pre-compiled L1C DTCM SPI sequencer templates (0x7125d000..0x7126c800)
 * so L1C's ~160 ms hardware SPI refresh maintains our exact gain with zero revert glitches. */
#define G3_RFIC_TPL_MAX 64u
#define G3_RFIC_LUT_LEN 17u
static uint32_t g_rfic_full_addr[G3_RFIC_TPL_MAX];
static uint32_t g_rfic_full_orig25[G3_RFIC_TPL_MAX];
static uint32_t g_rfic_full_orig2d[G3_RFIC_TPL_MAX];
static uint32_t g_rfic_full_cnt = 0u;
static uint32_t g_rfic_short_addr[G3_RFIC_TPL_MAX];
static uint32_t g_rfic_short_cnt = 0u;
static int      g_rfic_tpl_scanned = 0;
static uint32_t g_rfic_lut_addr = 0u;              /* L1C SHARERAM 5.8GHz RX gain LUT (0x73002e34) */
static uint32_t g_rfic_lut_orig[G3_RFIC_LUT_LEN];  /* Factory stock 0x16..0x06 saved for restore */
static int      g_rfic_lut_saved = 0;
static uint32_t g_rfic_cur_r21 = 0u; /* zero-init -> RW .bss (HOOK_RAM), never RO ITCM! */
static uint32_t g_rfic_cur_r25 = 0u;
static int      g_rfic_gain_custom = 0;

/* Hardware-calibrated 14-step monotonic 5.8 GHz RX gain table (~44 dB span: -39 dB .. +4.9 dB).
 * CRITICAL: r21 MUST stay 0x7c (bit 6 keeps 5.8 GHz I/Q quadrature mixer linear; clearing it
 * to 0x3c/0x2c/0x0c corrupts quadrature). r25 skips the non-monotonic 0x0a..0x0d band.
 * Index 12 = (0x7c, 0x16) is stock DJI 5.8 GHz search gain (0 dB ref). */
static const uint8_t g_g3_gain_r25[14] = {
    0x00u, 0x02u, 0x04u, 0x06u, 0x08u, 0x0eu, 0x0fu,
    0x10u, 0x11u, 0x12u, 0x13u, 0x14u, 0x16u, 0x17u
};

static void g3_rfic_spi_write(uint32_t ch, uint32_t reg, uint32_t val)
{
    uint32_t base = (ch == 0u) ? 0x52008800u : 0x52009000u;
    uint32_t trg  = (ch == 0u) ? 0x00a42001u : 0x00a42021u;
    REG32(base + 0x10u) = 0x00000780u;
    REG32(base + 0x14u) = ((reg & 0x7fffu) << 8) | (val & 0xffu);
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    REG32(base + 0x1cu) = trg;
    for (uint32_t t = 0u; t < 4000u; t++) {
        if (REG32(base + 0x44u) & 2u) break;
    }
    REG32(base + 0x50u) = 2u;
}

static __attribute__((noinline)) uint32_t g3_rfic_spi_read(uint32_t ch, uint32_t reg)
{
    uint32_t base = (ch == 0u) ? 0x52008800u : 0x52009000u;
    uint32_t trg  = (ch == 0u) ? 0x00a42001u : 0x00a42021u;
    REG32(base + 0x10u) = 0x00c00781u;
    REG32(base + 0x14u) = 0x8000u | ((reg & 0x7fu) << 8);
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    REG32(base + 0x1cu) = trg;
    for (uint32_t t = 0u; t < 4000u; t++) {
        if (REG32(base + 0x44u) & 4u) break;
    }
    uint32_t v = REG32(base + 0x18u) & 0xffffu;
    REG32(base + 0x50u) = 4u;
    REG32(base + 0x10u) = 0x00000780u;
    return v;
}

static void g3_rfic_scan_templates_once(void)
{
    if (g_rfic_tpl_scanned) return;
    g_rfic_tpl_scanned = 1;
    g_rfic_full_cnt = 0u;
    g_rfic_short_cnt = 0u;
    /* Scan L1C DTCM pre-compiled RFIC SPI sequencer command region (0x7125d000..0x7126c800) */
    for (uint32_t a = 0x7125d000u; a <= 0x7126c7c0u; a += 4u) {
        uint32_t w6 = REG32(a);
        if (w6 != 0x217cu) continue;
        if (a >= 0x7125d018u &&
            REG32(a - 16u) == 0x0780u &&
            REG32(a - 12u) == 0x7c00u &&
            REG32(a - 8u)  == 0x2001u &&
            REG32(a - 4u)  == 0x217du &&
            REG32(a + 4u)  == 0x2801u &&
            REG32(a + 8u)  == 0x297du &&
            REG32(a + 12u) == 0x297cu &&
            REG32(a + 16u) == 0x0780u) {
            if (g_rfic_full_cnt < G3_RFIC_TPL_MAX) {
                uint32_t idx = g_rfic_full_cnt++;
                g_rfic_full_addr[idx]   = a - 24u;
                g_rfic_full_orig25[idx] = REG32(a - 24u);
                g_rfic_full_orig2d[idx] = REG32(a - 20u);
            }
        } else if (REG32(a + 4u)  == 0x2801u &&
                   REG32(a + 8u)  == 0x297du &&
                   REG32(a + 12u) == 0x297cu &&
                   REG32(a + 16u) == 0x0780u) {
            if (g_rfic_short_cnt < G3_RFIC_TPL_MAX) {
                g_rfic_short_addr[g_rfic_short_cnt++] = a;
            }
        }
    }
}

static void g3_rfic_apply_live_spi(uint32_t r21, uint32_t r25, uint32_t rfic_mask)
{
    uint32_t r21_lo = r21 & 0xfeu;
    uint32_t r21_hi = r21_lo | 1u;
    uint32_t mask = (rfic_mask == 0u) ? 3u : (rfic_mask & 3u);
    for (uint32_t ch = 0u; ch < 2u; ch++) {
        if ((mask & (1u << ch)) == 0u) continue;
        g3_rfic_spi_write(ch, 0x7cu, 0x00u);
        g3_rfic_spi_write(ch, 0x25u, r25 & 0x7fu);
        g3_rfic_spi_write(ch, 0x2du, r25 & 0x7fu);
        g3_rfic_spi_write(ch, 0x21u, r21_hi);
        g3_rfic_spi_write(ch, 0x21u, r21_lo);
        g3_rfic_spi_write(ch, 0x29u, r21_hi);
        g3_rfic_spi_write(ch, 0x29u, r21_lo);
    }
}

static void g3_rfic_save_lut_once(void)
{
    if (g_rfic_lut_saved) return;
    /* L1C DTCM pointer at 0x7126c0e0 points to DJI's 17-word 5.8 GHz RX gain LUT in SHARERAM
     * (0x73002e34: 0x16, 0x15, 0x14, ..., 0x06). Patching this LUT makes L1C's own periodic
     * SPI sequencer drive our exact r25 gain across CH0 (RX0/RX1) & CH1 (ANT2/ANT3) with ZERO reverts! */
    uint32_t lut = REG32(0x7126c0e0u);
    if (lut < 0x73000000u || lut > 0x73017f00u || (lut & 3u) != 0u) {
        lut = 0x73002e34u;
    }
    if (REG32(lut + 0u) == 0x16u && REG32(lut + 4u) == 0x15u && REG32(lut + 8u) == 0x14u) {
        g_rfic_lut_addr = lut;
        for (uint32_t i = 0u; i < G3_RFIC_LUT_LEN; i++) {
            g_rfic_lut_orig[i] = REG32(lut + i * 4u);
        }
        g_rfic_lut_saved = 1;
    }
}

static uint32_t g3_set_rx_gain(uint32_t arg, uint32_t rfic_mask, uint32_t out_res[4])
{
    g3_rfic_save_lut_once();
    g3_rfic_scan_templates_once();
    int restore = (arg == 0xffu) ? 1 : 0;
    uint32_t r21, r25;
    if (restore) {
        r21 = 0x7cu;
        r25 = 0x16u;
        g_rfic_gain_custom = 0;
    } else if (arg & 0x80000000u) {
        r21 = (arg >> 8) & 0xfeu;
        r25 = arg & 0x7fu;
        g_rfic_gain_custom = 1;
    } else {
        uint32_t idx = (arg > 13u) ? 12u : arg;
        r21 = 0x7cu;
        r25 = g_g3_gain_r25[idx];
        g_rfic_gain_custom = (idx != 12u) ? 1 : 0;
    }
    g_rfic_cur_r21 = r21;
    g_rfic_cur_r25 = r25;

    /* 1. Update DJI's SHARERAM 5.8 GHz RX gain LUT so L1C never reverts r25/r2d! */
    if (g_rfic_lut_saved && g_rfic_lut_addr != 0u) {
        for (uint32_t i = 0u; i < G3_RFIC_LUT_LEN; i++) {
            REG32(g_rfic_lut_addr + i * 4u) = restore ? g_rfic_lut_orig[i] : r25;
        }
    }
    /* Also update L1C DTCM live current-gain shadow words if valid */
    if (!restore) {
        uint32_t cur0 = REG32(0x7126c17cu);
        uint32_t cur1 = REG32(0x7126c180u);
        if (cur0 <= 0x1fu && cur1 <= 0x1fu) {
            REG32(0x7126c17cu) = r25;
            REG32(0x7126c180u) = r25;
        }
    } else {
        REG32(0x7126c17cu) = 0x15u;
        REG32(0x7126c180u) = 0x16u;
    }

    uint32_t r21_lo = r21 & 0xfeu;
    uint32_t r21_hi = r21_lo | 1u;
    for (uint32_t i = 0u; i < g_rfic_full_cnt; i++) {
        uint32_t a = g_rfic_full_addr[i];
        if (restore) {
            REG32(a + 0u)  = g_rfic_full_orig25[i];
            REG32(a + 4u)  = g_rfic_full_orig2d[i];
        } else {
            /* Only overwrite the standard RX gain blocks (0x2515/0x2516), leave calibration 0x2548 intact */
            if ((g_rfic_full_orig25[i] & 0xfff0u) == 0x2510u) {
                REG32(a + 0u) = 0x2500u | r25;
                REG32(a + 4u) = 0x2d00u | r25;
            }
        }
        REG32(a + 20u) = 0x2100u | r21_hi;
        REG32(a + 24u) = 0x2100u | r21_lo;
        REG32(a + 32u) = 0x2900u | r21_hi;
        REG32(a + 36u) = 0x2900u | r21_lo;
    }
    for (uint32_t i = 0u; i < g_rfic_short_cnt; i++) {
        uint32_t a = g_rfic_short_addr[i];
        REG32(a + 0u)  = 0x2100u | r21_lo;
        REG32(a + 8u)  = 0x2900u | r21_hi;
        REG32(a + 12u) = 0x2900u | r21_lo;
    }
    __asm__ volatile("dsb sy\n\t" ::: "memory");

    g3_rfic_apply_live_spi(r21_lo, r25, rfic_mask);
    uint32_t rb0 = g3_rfic_spi_read(0u, 0x25u) & 0xffu;
    uint32_t rb1 = g3_rfic_spi_read(1u, 0x25u) & 0xffu;
    if (out_res) {
        out_res[0] = r21_lo;
        out_res[1] = r25;
        out_res[2] = g_rfic_full_cnt + g_rfic_short_cnt + (g_rfic_lut_saved ? 0x1000u : 0u);
        out_res[3] = (rb0 << 8) | rb1;
    }
    return 0u;
}

static void g3_set_rx_gain_restore(void)
{
    if (g_rfic_tpl_scanned || g_rfic_lut_saved) {
        (void)g3_set_rx_gain(0xffu, 0u, NULL);
    }
}
#else
static void __attribute__((unused)) g3_set_rx_gain_restore(void) {}
#endif

static uint32_t tune_5g_sync(uint32_t nf, uint32_t *out_ms);

/* G3 (01.00.1400) L1C2 continuous-RX SHARERAM patch (0x73018000, MPU R12 RW).
 * Forces rx_state=2 (live 5.8 GHz RX, eliminates the 320 ms / 480 ms idle mute).
 * hold_slot=1 holds the locked channel slot indefinitely (eliminates even the 5 ms
 * 480 ms re-sync glitch); hold_slot=0 briefly unlocks slot switching during CMD_TUNE_5G.
 * enable=0 restores all 6 stock L1C2 instructions cleanly for digital O4 mode. */
static void __attribute__((unused)) g3_set_continuous_rx(int enable, int hold_slot)
{
#ifdef TARGET_G3_1400
    if (enable) {
        REG32(0x7302a710u) = 0x0a02f04fu; /* mov.w sl, #2 (main unlinked path) */
        REG32(0x7302a798u) = 0xf04f1012u; /* mov.w sl, #2 part1 (mode==12 path) */
        REG32(0x7302a79cu) = 0x98260a02u; /* mov.w sl, #2 part2 */
        REG32(0x7302a860u) = 0x0a02f04fu; /* mov.w sl, #2 (udiv path) */
        REG32(0x7302a890u) = 0xd10fa00eu; /* strb.w sl(=2), [r4, #14] */
        REG32(0x7302a87cu) = hold_slot ? 0x9819e00fu : 0x9819d00fu; /* b.n vs beq.n */
    } else {
        REG32(0x7302a710u) = 0x1a12ea4fu;
        REG32(0x7302a798u) = 0xea4f1012u;
        REG32(0x7302a79cu) = 0x98261a10u;
        REG32(0x7302a860u) = 0xfaf1fbb2u;
        REG32(0x7302a890u) = 0xd10fb00eu;
        REG32(0x7302a87cu) = 0x9819d00fu;
    }
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
#else
    (void)enable;
    (void)hold_slot;
#endif
}

static int __attribute__((unused)) g3_continuous_rx_locked(void)
{
#ifdef TARGET_G3_1400
    return (REG32(0x7302a710u) == 0x0a02f04fu &&
            REG32(0x7302a87cu) == 0x9819e00fu);
#else
    return 0;
#endif
}

/* On G3 (01.00.1400), wait for live 5.8 GHz RX (rx_state == 2).
 * When g3_continuous_rx_locked() is active, rx_state stays 2 indefinitely regardless
 * of dwell_ms (instant 0 ms return). Otherwise require dwell <= 140 ms. */
static void wait_g3_rx_active(uint32_t max_ms)
{
#ifdef TARGET_G3_1400
    int locked = g3_continuous_rx_locked();
    for (uint32_t ms = 0u; ms < max_ms; ms += 2u) {
        uint32_t rxst  = (REG32(L1C_RF_RX_STATE) >> 16) & 0xffu;
        uint32_t dwell = REG32(L1C_RF_DWELL_MS) & 0xffffu;
        if (rxst == 2u && (locked || dwell <= 140u)) break;
        VTASK_DELAY(2);
    }
#else
    (void)max_ms;
#endif
}

static uint32_t set_bw_code(uint32_t bw)
{
    stop_warm_dma_if_active();
#ifdef TARGET_G3_1400
    /* G3 (01.00.1400) L1C only supports bw=4 (10 MHz / 15.36 MSPS) and bw=5 (20 MHz / 30.72 MSPS).
     * bw=3 halts L1C completely. Also L1C only applies a new bw on an actual NF transition. */
    if (bw != 4u && bw != 5u) return REG32(L1C_RF_CUR_NF);
    uint32_t w_ab0 = (REG32(G3_SCAN_SLOT0_A) & 0x0000ffffu) | (bw << 16);
    uint32_t w_ac4 = (REG32(G3_SCAN_SLOT0_B) & 0x0000ffffu) | (bw << 16);
    uint32_t w_ac8 = (REG32(G3_SCAN_SLOT1_B) & 0x0000ffffu) | (bw << 16);
    REG32(G3_SCAN_SLOT0_A)  = w_ab0;
    REG32(G3_SCAN_SLOT1_BW) = bw;
    REG32(G3_SCAN_SLOT0_B)  = w_ac4;
    REG32(G3_SCAN_SLOT1_B)  = w_ac8;
    __asm__ volatile("dsb sy\n\t" ::: "memory");

    uint32_t cur_word = REG32(L1C_RF_CUR_NF);
    uint32_t cur_bw   = (cur_word >> 16) & 0xffffu;
    uint32_t cur_nf   = cur_word & 0xffffu;
    if (cur_bw != bw && is_valid_n3_5g_nf(cur_nf)) {
        uint32_t tmp_nf = is_valid_n3_5g_nf(cur_nf + 1u) ? (cur_nf + 1u) : (cur_nf - 1u);
        (void)tune_5g_sync(tmp_nf, NULL);
        (void)tune_5g_sync(cur_nf, NULL);
    }
    return REG32(L1C_RF_CUR_NF);
#else
    uint32_t cur = REG32(L1C_SCAN_BW);
    REG32(L1C_SCAN_BW) = (cur & 0x0000ffffu) | (bw << 16);
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    return REG32(L1C_SCAN_BW);
#endif
}

static void restore_digital_stock(void)
{
    stop_warm_dma_if_active();
#ifdef TARGET_G3_1400
    g3_set_rx_gain_restore();
    g3_set_continuous_rx(0, 0);
    REG32(G3_SCAN_SLOT0_A)  = 0x00040a00u;
    REG32(G3_SCAN_SLOT1_A)  = 0x08560001u;
    REG32(G3_SCAN_SLOT1_BW) = 0x00000005u;
    REG32(G3_SCAN_SLOT0_B)  = 0x00040a00u;
    REG32(G3_SCAN_SLOT1_B)  = 0x00050856u;
#else
    set_bw_code(5u);
    REG32(L1C_SCAN_SLOT0) = 0x0a000200u;
    REG32(L1C_SCAN_SLOT1) = 0x00010856u;
#endif
    __asm__ volatile("dsb sy\n\t" ::: "memory");
}

static uint32_t tune_5g_sync(uint32_t nf, uint32_t *out_ms)
{
    stop_warm_dma_if_active();
#ifdef TARGET_G3_1400
    uint32_t cur_word = REG32(L1C_RF_CUR_NF);
    uint32_t cur_nf   = cur_word & 0xffffu;
    uint32_t cur_bw   = (cur_word >> 16) & 0xffffu;
    uint32_t want_bw  = (REG32(G3_SCAN_SLOT0_A) >> 16) & 0xffffu;
    uint32_t rxst     = (REG32(L1C_RF_RX_STATE) >> 16) & 0xffu;
    if (cur_nf == nf && cur_bw == want_bw && rxst == 2u) {
        g3_set_continuous_rx(1, 1);
        if (out_ms) *out_ms = 0u;
        return cur_nf;
    }
    /* Keep rx_state==2 continuous while briefly allowing L1C to switch to the new slot */
    g3_set_continuous_rx(1, 0);
    uint32_t bw0 = REG32(G3_SCAN_SLOT0_A) & 0xffff0000u;
    uint32_t bw1 = REG32(G3_SCAN_SLOT1_B) & 0xffff0000u;
    uint32_t flg = REG32(G3_SCAN_SLOT1_A) & 0x0000ffffu;
    REG32(G3_SCAN_SLOT0_A) = bw0 | nf;
    REG32(G3_SCAN_SLOT1_A) = flg | (nf << 16);
    REG32(G3_SCAN_SLOT0_B) = bw0 | nf;
    REG32(G3_SCAN_SLOT1_B) = bw1 | nf;
#else
    uint32_t w0 = (REG32(L1C_SCAN_SLOT0) & 0x0000ffffu) | (nf << 16);
    uint32_t w1 = (REG32(L1C_SCAN_SLOT1) & 0xffff0000u) | nf;
    REG32(L1C_SCAN_SLOT0) = w0;
    REG32(L1C_SCAN_SLOT1) = w1;
#endif
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    uint32_t cur = 0u;
    uint32_t ms = 0u;
    for (; ms < 800u; ms++) {
#ifdef TARGET_G3_1400
        cur = REG32(L1C_RF_CUR_NF) & 0xffffu;
#else
        cur = (REG32(L1C_RF_CUR_NF) >> 16) & 0xffffu;
#endif
        if (cur == nf) break;
        VTASK_DELAY(1);
    }
    if (cur == nf && ms > 0u) {
        VTASK_DELAY(35); /* RFIC PLL/AGC stays muted ~15-30 ms after CUR_NF updates */
    }
#ifdef TARGET_G3_1400
    if (cur == nf) {
        g3_set_continuous_rx(1, 1); /* Hold locked slot indefinitely (zero 480 ms re-sync glitch) */
        if (g_rfic_gain_custom) {
            g3_rfic_apply_live_spi(g_rfic_cur_r21, g_rfic_cur_r25, 0u);
        }
    }
#endif
    if (out_ms) *out_ms = ms;
    return cur;
}

/* Fast 32-bit integer sqrt (no libgcc 64-bit helpers needed in -nostdlib Cortex-M7) */
static uint32_t isqrt32(uint32_t x)
{
    uint32_t r = 0u;
    uint32_t bit = 1u << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= r + bit) {
            x -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

/* Cortex-M7 D-cache maintenance (ARMv7E-M SCB), for invalidating DMA-filled SHARERAM. */
#define SCB_CCR_ADDR   0xE000ED14u   /* bit16 = DC (D-cache enable) */
#define SCB_DCIMVAC    0xE000EF5Cu   /* D-cache invalidate by MVA to PoC */
#define DCACHE_LINE_SZ 32u

static uint32_t popcount4(uint32_t m)
{
    uint32_t c = 0u;
    for (uint32_t i = 0u; i < 4u; i++) if (m & (1u << i)) c++;
    return c;
}

/* Invalidate D-cache lines over a DMA-filled buffer before CPU/USB reads it.
 * On G3 1400, SCB_CCR.DC=0 (D-cache permanently disabled), so only dsb sy is needed. */
#ifdef TARGET_G3_1400
static inline void dcache_invalidate_range(uint32_t addr, uint32_t len)
{
    (void)addr; (void)len;
    __asm__ volatile("dsb sy\n\t" ::: "memory");
}
static inline void dcache_invalidate_ring(uint32_t ring_base, uint32_t ring_len,
                                          uint32_t off, uint32_t len)
{
    (void)ring_base; (void)ring_len; (void)off; (void)len;
    __asm__ volatile("dsb sy\n\t" ::: "memory");
}
#else
static void dcache_invalidate_range(uint32_t addr, uint32_t len)
{
    if (len == 0u) return;
    if ((REG32(SCB_CCR_ADDR) & (1u << 16)) == 0u) {
        __asm__ volatile("dsb sy\n\t" ::: "memory");
        return;
    }
    uint32_t start = addr & ~(DCACHE_LINE_SZ - 1u);
    uint32_t end   = (addr + len + DCACHE_LINE_SZ - 1u) & ~(DCACHE_LINE_SZ - 1u);
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    for (uint32_t p = start; p < end; p += DCACHE_LINE_SZ) REG32(SCB_DCIMVAC) = p;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
}

static void dcache_invalidate_ring(uint32_t ring_base, uint32_t ring_len,
                                   uint32_t off, uint32_t len)
{
    if (len >= ring_len) {
        dcache_invalidate_range(ring_base, ring_len);
        return;
    }
    uint32_t contig = ring_len - off;
    if (len <= contig) {
        dcache_invalidate_range(ring_base + off, len);
    } else {
        dcache_invalidate_range(ring_base + off, contig);
        dcache_invalidate_range(ring_base, len - contig);
    }
}
#endif

static inline int32_t ssat8(int32_t v)
{
    int32_t r;
    __asm__("ssat %0, #8, %1" : "=r"(r) : "r"(v));
    return r;
}

#include "atan2_6x6_itcm.h"

/* Zero-Spill, Zero-TBB, 32-Byte Aligned LDMIA 10.24 MSPS Complex-Interpolated 3:2 FM Discriminator!
 * Dispatches ONCE via 12-entry TBH before the loop (ZERO TBB/mode branches inside ANY inner loop!):
 *  - Modes 0..5 dup2=0 (8 B/s: ANT2/ANT3 & clean DUAL 2+3): 12 samples (96 B = 3x 32B-aligned LDMIA8)
 *    -> 8 out bytes via shared dual-issue atan2_2_strh -> ~82 ms/PAL epoch (ovr=0 on BOTH NTSC & PAL!).
 *  - Modes 0..5 dup2=1 (16 B/s fallback): 6 samples (96 B = 3x 32B-aligned LDMIA8) -> 4 out bytes
 *    (1x STR), 100% inline zero-BL, phase-invariant (r2,r5) & (r6,r9) clean pairs (works for eq_o & eq_e!).
 *  - packed_ctrl = [prev_ph:8 | dup2:1 | 0:4 | mode:3 | agc_q10:16].
 *  - n_groups6 MUST be an even number of 6-sample groups (multiple of 12 input / 8 output bytes). */
#define M7_ATAN2_PAIR \
        "shsub16 r2, r2, r12\n\t" \
        "shsub16 r4, r4, r12\n\t" \
        "smulbb  r3, r2, r14\n\t" \
        "smulbb  r5, r4, r14\n\t" \
        "smultb  r2, r2, r14\n\t" \
        "smultb  r4, r4, r14\n\t" \
        "ssat    r3, #6, r3, asr #10\n\t" \
        "ssat    r5, #6, r5, asr #10\n\t" \
        "ssat    r2, #6, r2, asr #10\n\t" \
        "ssat    r4, #6, r4, asr #10\n\t" \
        "and.w   r3, r3, #63\n\t" \
        "and.w   r5, r5, #63\n\t" \
        "bfi     r3, r2, #6, #6\n\t" \
        "bfi     r5, r4, #6, #6\n\t" \
        "ldrb.w  r6, [r11, r3]\n\t" \
        "ldrb.w  r7, [r11, r5]\n\t"

#define M7_ATAN2_ONE(zreg, outreg) \
        "shsub16 " zreg ", " zreg ", r12\n\t" \
        "smulbb  r3, " zreg ", r14\n\t" \
        "smultb  " zreg ", " zreg ", r14\n\t" \
        "ssat    r3, #6, r3, asr #10\n\t" \
        "ssat    " zreg ", #6, " zreg ", asr #10\n\t" \
        "and.w   r3, r3, #63\n\t" \
        "bfi     r3, " zreg ", #6, #6\n\t" \
        "ldrb.w  " outreg ", [r11, r3]\n\t"

#define M7_DUP0_12SAMP_LOOP(entry_lbl, loop_lbl, C0, C1, C2, C3_8, C3_10) \
        entry_lbl ":\n\t" \
        "mov     r9, r14\n\t" \
        loop_lbl ":\n\t" \
        "ldmia   r0!, {r2, r3, r4, r5, r6, r7, r8, r10}\n\t" \
        C0 C1 C2 C3_8 \
        "shadd16 r4, r4, r6\n\t" \
        "bl      8b\n\t" \
        "mov     r14, r8\n\t" \
        "ldmia   r0!, {r2, r3, r4, r5, r6, r7, r8, r10}\n\t" \
        C0 C1 C2 C3_10 \
        "shadd16 r4, r2, r4\n\t" \
        "mov     r8, r6\n\t" \
        "mov     r2, r14\n\t" \
        "bl      8b\n\t" \
        "mov     r14, r8\n\t" \
        "str     r10, [sp, #4]\n\t" \
        "ldmia   r0!, {r2, r3, r4, r5, r6, r7, r8, r10}\n\t" \
        C0 C1 C2 C3_10 \
        "shadd16 r10, r6, r10\n\t" \
        "mov     r8, r4\n\t" \
        "ldr     r3, [sp, #4]\n\t" \
        "shadd16 r4, r3, r2\n\t" \
        "mov     r2, r14\n\t" \
        "bl      8b\n\t" \
        "mov     r2, r8\n\t" \
        "mov     r4, r10\n\t" \
        "bl      8b\n\t" \
        "ldr     r2, [sp, #0]\n\t" \
        "cmp     r1, r2\n\t" \
        "bne     " loop_lbl "b\n\t" \
        "mov     r14, r9\n\t" \
        "b.w     9f\n\t"

#define M7_DUP2_6SAMP_LOOP(entry_lbl, loop_lbl, C0_B1, C1_B1, C0_B2, C1_B2, C0_B3, C1_B3) \
        entry_lbl ":\n\t" \
        "str     r14, [sp, #4]\n\t" \
        loop_lbl ":\n\t" \
        "ldmia   r0!, {r2, r3, r4, r5, r6, r7, r8, r9}\n\t" \
        C0_B1 C1_B1 \
        "str     r2, [sp, #8]\n\t" \
        "ldmia   r0!, {r2, r3, r4, r5, r6, r7, r8, r9}\n\t" \
        C0_B2 C1_B2 \
        "shadd16 r4, r10, r2\n\t" \
        "ldr     r2, [sp, #8]\n\t" \
        "ldr     r9, [sp, #4]\n\t" \
        "bl      8b\n\t" \
        "str     r9, [sp, #4]\n\t" \
        "mov     r10, r8\n\t" \
        "ldmia   r0!, {r2, r3, r4, r5, r6, r7, r8, r9}\n\t" \
        C0_B3 C1_B3 \
        "shadd16 r4, r2, r4\n\t" \
        "mov     r2, r10\n\t" \
        "ldr     r9, [sp, #4]\n\t" \
        "bl      8b\n\t" \
        "str     r9, [sp, #4]\n\t" \
        "ldr     r2, [sp, #0]\n\t" \
        "cmp     r1, r2\n\t" \
        "bne     " loop_lbl "b\n\t" \
        "ldr     r14, [sp, #4]\n\t" \
        "b.w     9f\n\t"

static __attribute__((naked, noinline)) uint32_t m7_fm_32_asm(
    const uint32_t *src, uint32_t *dst32, uint32_t n_groups6,
    uint32_t packed_ctrl, uint32_t dc_z, const int8_t *lut)
{
    (void)src; (void)dst32; (void)n_groups6; (void)packed_ctrl; (void)dc_z; (void)lut;
    __asm__ volatile(
        "push    {r4-r11, lr}\n\t"
        "sub     sp, sp, #12\n\t"           /* 36 + 12 = 48 B (8-byte AAPCS aligned) */
        "mov     r14, r3\n\t"               /* r14 = [prev_ph:8 | dup2:1 | 0:4 | mode:3 | agc_q10:16] */
        "cmp     r2, #0\n\t"
        "beq.w   9f\n\t"
        "ldr     r12, [sp, #48]\n\t"        /* r12 = dc_z */
        "ldr     r11, [sp, #52]\n\t"        /* r11 = lut (g_atan2_6x6 in ITCM) */
        "add     r2, r1, r2, lsl #2\n\t"    /* dst_end = dst32 + n_groups6 * 4 */
        "str     r2, [sp, #0]\n\t"          /* [sp,#0] = dst_end */
        "ubfx    r9, r14, #16, #3\n\t"      /* r9 = mode (0..5) */
        "tst     r14, #0x00800000\n\t"      /* bit 23 = dup2 (16 B/sample) */
        "it      ne\n\t"
        "addne   r9, r9, #6\n\t"            /* r9 = 0..5 (dup2=0) or 6..11 (dup2=1) */
        "tbh     [pc, r9, lsl #1]\n\t"
        "0:\n\t"
        ".hword  (10f - 0b) / 2\n\t"
        ".hword  (11f - 0b) / 2\n\t"
        ".hword  (12f - 0b) / 2\n\t"
        ".hword  (13f - 0b) / 2\n\t"
        ".hword  (14f - 0b) / 2\n\t"
        ".hword  (15f - 0b) / 2\n\t"
        ".hword  (20f - 0b) / 2\n\t"
        ".hword  (21f - 0b) / 2\n\t"
        ".hword  (22f - 0b) / 2\n\t"
        ".hword  (23f - 0b) / 2\n\t"
        ".hword  (24f - 0b) / 2\n\t"
        ".hword  (25f - 0b) / 2\n\t"
        ".align  1\n\t"

        /* Shared dual-issue 2-phase atan2 + STRH helper for all 6 dup2=0 12-sample loops!
         * Inputs: r2=z_a, r4=z_b, r9=[prev_ph:8|0:8|agc_q10:16], r11=lut, r12=dc_z, r1=dst.
         * Preserves: r0, r1 (+2), r8, r9 (prev_ph updated), r10, r11, r12! */
        "8:\n\t"
        "shsub16 r2, r2, r12\n\t"
        "shsub16 r4, r4, r12\n\t"
        "smulbb  r3, r2, r9\n\t"
        "smulbb  r5, r4, r9\n\t"
        "smultb  r2, r2, r9\n\t"
        "smultb  r4, r4, r9\n\t"
        "ssat    r3, #6, r3, asr #10\n\t"
        "ssat    r5, #6, r5, asr #10\n\t"
        "ssat    r2, #6, r2, asr #10\n\t"
        "ssat    r4, #6, r4, asr #10\n\t"
        "and.w   r3, r3, #63\n\t"
        "and.w   r5, r5, #63\n\t"
        "bfi     r3, r2, #6, #6\n\t"
        "bfi     r5, r4, #6, #6\n\t"
        "ldrb.w  r6, [r11, r3]\n\t"
        "ldrb.w  r7, [r11, r5]\n\t"
        /* 2 instrs fewer per call (8 per 12 samples, same bytes stored): the DUAL combine loops
         * were ~3% short of real time. r2's upper half is dead after the STRH at every call site. */
        "sub.w   r2, r6, r9, lsr #24\n\t"
        "subs    r3, r7, r6\n\t"
        "bfi     r2, r3, #8, #8\n\t"
        "strh    r2, [r1], #2\n\t"
        "bfi     r9, r7, #24, #8\n\t"
        "bx      lr\n\t"

        /* ---- Fast Path A: dup2=0 (8 B/s: ANT2/ANT3 + dup=0 DUAL 2+3), 6 zero-TBB 12-samp loops ---- */
        M7_DUP0_12SAMP_LOOP("10", "30",
            "", "", "", "", "mov r10, r8\n\t")
        M7_DUP0_12SAMP_LOOP("11", "31",
            "mov r2, r3\n\t", "mov r4, r5\n\t", "mov r6, r7\n\t", "mov r8, r10\n\t", "")
        M7_DUP0_12SAMP_LOOP("12", "32",
            "shadd16 r2, r2, r3\n\t", "shadd16 r4, r4, r5\n\t",
            "shadd16 r6, r6, r7\n\t", "shadd16 r8, r8, r10\n\t", "shadd16 r10, r8, r10\n\t")
        M7_DUP0_12SAMP_LOOP("13", "33",
            "shsub16 r2, r2, r3\n\t", "shsub16 r4, r4, r5\n\t",
            "shsub16 r6, r6, r7\n\t", "shsub16 r8, r8, r10\n\t", "shsub16 r10, r8, r10\n\t")
        M7_DUP0_12SAMP_LOOP("14", "34",
            "shasx   r2, r2, r3\n\t", "shasx   r4, r4, r5\n\t",
            "shasx   r6, r6, r7\n\t", "shasx   r8, r8, r10\n\t", "shasx   r10, r8, r10\n\t")
        M7_DUP0_12SAMP_LOOP("15", "35",
            "shsax   r2, r2, r3\n\t", "shsax   r4, r4, r5\n\t",
            "shsax   r6, r6, r7\n\t", "shsax   r8, r8, r10\n\t", "shsax   r10, r8, r10\n\t")

        /* ---- Fast Path B: dup2=1 (DUAL 2+3 16 B/s fallback), compact bl 8b 32B-aligned loops ---- */
        M7_DUP2_6SAMP_LOOP("20", "40",
            "", "mov r10, r6\n\t",
            "", "mov r8, r6\n\t",
            "", "mov r4, r6\n\t")
        M7_DUP2_6SAMP_LOOP("21", "41",
            "mov r2, r5\n\t", "mov r10, r9\n\t",
            "mov r2, r5\n\t", "mov r8, r9\n\t",
            "mov r2, r5\n\t", "mov r4, r9\n\t")
        M7_DUP2_6SAMP_LOOP("22", "42",
            "shadd16 r2, r2, r5\n\t", "shadd16 r10, r6, r9\n\t",
            "shadd16 r2, r2, r5\n\t", "shadd16 r8, r6, r9\n\t",
            "shadd16 r2, r2, r5\n\t", "shadd16 r4, r6, r9\n\t")
        M7_DUP2_6SAMP_LOOP("23", "43",
            "shsub16 r2, r2, r5\n\t", "shsub16 r10, r6, r9\n\t",
            "shsub16 r2, r2, r5\n\t", "shsub16 r8, r6, r9\n\t",
            "shsub16 r2, r2, r5\n\t", "shsub16 r4, r6, r9\n\t")
        M7_DUP2_6SAMP_LOOP("24", "44",
            "shasx   r2, r2, r5\n\t", "shasx   r10, r6, r9\n\t",
            "shasx   r2, r2, r5\n\t", "shasx   r8, r6, r9\n\t",
            "shasx   r2, r2, r5\n\t", "shasx   r4, r6, r9\n\t")
        M7_DUP2_6SAMP_LOOP("25", "45",
            "shsax   r2, r2, r5\n\t", "shsax   r10, r6, r9\n\t",
            "shsax   r2, r2, r5\n\t", "shsax   r8, r6, r9\n\t",
            "shsax   r2, r2, r5\n\t", "shsax   r4, r6, r9\n\t")

        "9:\n\t"
        "lsr.w   r0, r14, #24\n\t"
        "add     sp, sp, #12\n\t"
        "pop     {r4-r11, pc}\n\t"
    );
}
#undef M7_ATAN2_PAIR
#undef M7_ATAN2_ONE
#undef M7_DUP0_12SAMP_LOOP
#undef M7_DUP2_6SAMP_LOOP

static inline uint32_t mrc_combine_word(uint32_t wa, uint32_t wb, uint32_t mode)
{
    uint32_t r;
    if (mode == 0u) return wa;
    if (mode == 1u) return wb;
    if (mode == 2u) { __asm__("shadd16 %0, %1, %2" : "=r"(r) : "r"(wa), "r"(wb)); return r; }
    if (mode == 3u) { __asm__("shsub16 %0, %1, %2" : "=r"(r) : "r"(wa), "r"(wb)); return r; }
    if (mode == 4u) { __asm__("shasx   %0, %1, %2" : "=r"(r) : "r"(wa), "r"(wb)); return r; }
    __asm__("shsax   %0, %1, %2" : "=r"(r) : "r"(wa), "r"(wb));
    return r;
}

static inline uint32_t fm_agc_phase1(uint32_t raw_z, uint32_t dc_z, uint32_t agc_q10)
{
    uint32_t z;
    int32_t xi, xq;
    __asm__(
        "shsub16 %[z],  %[r],  %[dc]\n\t"
        "smulbb  %[xi], %[z],  %[ag]\n\t"
        "smultb  %[xq], %[z],  %[ag]\n\t"
        "ssat    %[xi], #6, %[xi], asr #10\n\t"
        "ssat    %[xq], #6, %[xq], asr #10\n\t"
        : [z] "=&r"(z), [xi] "=&r"(xi), [xq] "=&r"(xq)
        : [r] "r"(raw_z), [dc] "r"(dc_z), [ag] "r"(agc_q10)
    );
    return (uint32_t)(uint8_t)g_atan2_6x6[((uint32_t)xi & 63u) | (((uint32_t)xq & 63u) << 6)];
}

static inline uint32_t fm_calc_agc_q10(uint32_t ma)
{
    if (ma < 2u) ma = 2u;
    uint32_t q = 28672u / ma;
    if (q < 1u) q = 1u;
    if (q > 28672u) q = 28672u;
    return q;
}

/* Zero-spill ARMv7E-M 2-Transition Coherent Dual-Antenna MRC FM Discriminator @ 7.68 MSPS (FAST B/W).
 * Hardware 2-ant DMA beat @ bw=4 (0x0c ANT2+ANT3 or 0x03 RX0+RX1): 8 B/sample = [A[k], B[k]] (live-verified!).
 * Single 32-byte AXI INCR8 burst LDMIA loads 4 complete dual-ant sample pairs (a0,b0..a3,b3) and emits
 * 2 output bytes per iteration via STRH -> halves SHARERAM AXI read stalls & SRAM write traffic! */
static __attribute__((naked, noinline)) void m7_fm_dual_coh_decim2_asm(
    const uint32_t *src, uint16_t *dst16, uint32_t n_out_pairs,
    uint32_t *io_state, const uint32_t *dc_ab, const int8_t *lut, uint32_t env_sq_thr)
{
    (void)src; (void)dst16; (void)n_out_pairs; (void)io_state;
    (void)dc_ab; (void)lut; (void)env_sq_thr;
    __asm__ volatile(
        "push    {r4-r11, lr}\n\t"
        "sub     sp, sp, #28\n\t"           /* 36 + 28 = 64 B (8-byte AAPCS aligned) */
        "lsr.w   r6, r2, #31\n\t"           /* bit 31 = dup2 (16 B/sample stride) */
        "bic.w   r2, r2, #0x80000000\n\t"
        "cmp     r2, #0\n\t"
        "beq     2f\n\t"
        "str     r3, [sp, #20]\n\t"         /* [sp,#20] = io_state */
        "ldr     r4,  [sp, #64]\n\t"        /* dc_ab */
        "ldr     r11, [sp, #68]\n\t"        /* lut */
        "ldr     r5,  [sp, #72]\n\t"        /* env_sq_thr */
        "str     r5,  [sp, #8]\n\t"         /* [sp,#8]  = env_sq_thr */
        "ldr     r5,  [r4, #0]\n\t"         /* dcA */
        "str     r5,  [sp, #0]\n\t"         /* [sp,#0]  = dcA */
        "ldr     r5,  [r4, #4]\n\t"         /* dcB */
        "str     r5,  [sp, #4]\n\t"         /* [sp,#4]  = dcB */
        "ldr     r12, [r3, #0]\n\t"         /* r12 = pA = io_state[0] */
        "ldr     r14, [r3, #4]\n\t"         /* r14 = pB = io_state[1] */
        "ldr     r5,  [r3, #16]\n\t"        /* prev_byte = io_state[4] */
        "str     r5,  [sp, #12]\n\t"        /* [sp,#12] = prev_byte */
        "add     r2,  r1, r2, lsl #1\n\t"   /* end = dst16 + n_out_pairs * 2 */
        "str     r2,  [sp, #16]\n\t"        /* [sp,#16] = end */
        "cmp     r6, #0\n\t"
        "bne.w   10f\n\t"                   /* dispatch ONCE: dup2=0 (1b) vs dup2=1 (10f)! */
        /* ---- dup2=0 (8 B/sample): 1x 32B LDMIA -> 4 samples -> 2 out bytes (STRH) ---- */
        "1:\n\t"
        "ldmia   r0!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t" /* 32 B AXI burst: 4 samples @ 8 B/s */
        "ldr     r2,  [sp, #0]\n\t"         /* dcA */
        "shsub16 r3, r3, r2\n\t"            /* a0 */
        "shsub16 r5, r5, r2\n\t"            /* a1 */
        "shsub16 r7, r7, r2\n\t"            /* a2 */
        "shsub16 r9, r9, r2\n\t"            /* a3 */
        "ldr     r2,  [sp, #4]\n\t"         /* dcB */
        "shsub16 r4, r4, r2\n\t"            /* b0 */
        "shsub16 r6, r6, r2\n\t"            /* b1 */
        "shsub16 r8, r8, r2\n\t"            /* b2 */
        "shsub16 r10, r10, r2\n\t"          /* b3 */
        /* Output byte 0: (pA->a0->a1) + (pB->b0->b1) -> r3 = y0 */
        "smuad   r2, r3, r12\n\t"
        "smusdx  r12, r12, r3\n\t"
        "smlad   r2, r5, r3, r2\n\t"
        "smlsdx  r12, r3, r5, r12\n\t"
        "smlad   r2, r4, r14, r2\n\t"
        "smlsdx  r12, r14, r4, r12\n\t"
        "smlad   r2, r6, r4, r2\n\t"
        "smlsdx  r12, r4, r6, r12\n\t"
        "eor.w   r3, r2, r2, asr #31\n\t"
        "ldr.w   r14, [sp, #8]\n\t"
        "eor.w   r4, r12, r12, asr #31\n\t"
        "orr.w   r3, r3, r4\n\t"
        "cmp     r3, r14\n\t"
        "orr.w   r3, r3, #16\n\t"
        "clz     r3, r3\n\t"
        "rsb.w   r3, r3, #27\n\t"
        "asr.w   r2, r2, r3\n\t"
        "asr.w   r12, r12, r3\n\t"
        "and.w   r2, r2, #63\n\t"
        "bfi     r2, r12, #6, #6\n\t"
        "ldrb.w  r3, [r11, r2]\n\t"
        "it      lo\n\t"
        "ldrlo   r3, [sp, #12]\n\t"
        /* Output byte 1: (a1->a2->a3) + (b1->b2->b3) -> r5 = y1 */
        "smuad   r2, r7, r5\n\t"
        "smusdx  r12, r5, r7\n\t"
        "smlad   r2, r9, r7, r2\n\t"
        "smlsdx  r12, r7, r9, r12\n\t"
        "smlad   r2, r8, r6, r2\n\t"
        "smlsdx  r12, r6, r8, r12\n\t"
        "smlad   r2, r10, r8, r2\n\t"
        "smlsdx  r12, r8, r10, r12\n\t"
        "eor.w   r5, r2, r2, asr #31\n\t"
        "eor.w   r6, r12, r12, asr #31\n\t"
        "orr.w   r5, r5, r6\n\t"
        "cmp     r5, r14\n\t"
        "orr.w   r5, r5, #16\n\t"
        "clz     r5, r5\n\t"
        "rsb.w   r5, r5, #27\n\t"
        "asr.w   r2, r2, r5\n\t"
        "asr.w   r12, r12, r5\n\t"
        "and.w   r2, r2, #63\n\t"
        "bfi     r2, r12, #6, #6\n\t"
        "ldrb.w  r5, [r11, r2]\n\t"
        "it      lo\n\t"
        "movlo   r5, r3\n\t"
        "str     r5, [sp, #12]\n\t"
        "orr.w   r3, r3, r5, lsl #8\n\t"
        "strh    r3, [r1], #2\n\t"
        "mov     r12, r9\n\t"
        "mov     r14, r10\n\t"
        "ldr     r2, [sp, #16]\n\t"
        "cmp     r1, r2\n\t"
        "bne     1b\n\t"
        "b       19f\n\t"
        /* ---- dup2=1 (16 B/sample fallback): 2x 32B-aligned LDMIA8 -> 2 out bytes ---- */
        "10:\n\t"
        "ldmia   r0!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t" /* Burst 1: a0=r3, b0=r6, a1=r7, b1=r10 */
        "ldr     r2,  [sp, #0]\n\t"
        "shsub16 r3,  r3,  r2\n\t"
        "shsub16 r7,  r7,  r2\n\t"
        "ldr     r2,  [sp, #4]\n\t"
        "shsub16 r6,  r6,  r2\n\t"
        "shsub16 r10, r10, r2\n\t"
        "smuad   r2,  r3,  r12\n\t"
        "smusdx  r12, r12, r3\n\t"
        "smlad   r2,  r7,  r3,  r2\n\t"
        "smlsdx  r12, r3,  r7,  r12\n\t"
        "smlad   r2,  r6,  r14, r2\n\t"
        "smlsdx  r12, r14, r6,  r12\n\t"
        "smlad   r2,  r10, r6,  r2\n\t"
        "smlsdx  r12, r6,  r10, r12\n\t"
        "eor.w   r3,  r2,  r2,  asr #31\n\t"
        "ldr.w   r14, [sp, #8]\n\t"
        "eor.w   r4,  r12, r12, asr #31\n\t"
        "orr.w   r3,  r3,  r4\n\t"
        "cmp     r3,  r14\n\t"
        "orr.w   r3,  r3,  #16\n\t"
        "clz     r3,  r3\n\t"
        "rsb.w   r3,  r3,  #27\n\t"
        "asr.w   r2,  r2,  r3\n\t"
        "asr.w   r12, r12, r3\n\t"
        "and.w   r2,  r2,  #63\n\t"
        "bfi     r2,  r12, #6,  #6\n\t"
        "ldrb.w  r3,  [r11, r2]\n\t"
        "it      lo\n\t"
        "ldrlo   r3,  [sp, #12]\n\t"
        "str     r3,  [sp, #24]\n\t"        /* save y0 */
        "mov     r12, r7\n\t"               /* pA = a1 */
        "mov     r14, r10\n\t"              /* pB = b1 */
        "ldmia   r0!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t" /* Burst 2: a2=r3, b2=r6, a3=r7, b3=r10 */
        "ldr     r2,  [sp, #0]\n\t"
        "shsub16 r3,  r3,  r2\n\t"
        "shsub16 r7,  r7,  r2\n\t"
        "ldr     r2,  [sp, #4]\n\t"
        "shsub16 r6,  r6,  r2\n\t"
        "shsub16 r10, r10, r2\n\t"
        "smuad   r2,  r3,  r12\n\t"
        "smusdx  r12, r12, r3\n\t"
        "smlad   r2,  r7,  r3,  r2\n\t"
        "smlsdx  r12, r3,  r7,  r12\n\t"
        "smlad   r2,  r6,  r14, r2\n\t"
        "smlsdx  r12, r14, r6,  r12\n\t"
        "smlad   r2,  r10, r6,  r2\n\t"
        "smlsdx  r12, r6,  r10, r12\n\t"
        "eor.w   r3,  r2,  r2,  asr #31\n\t"
        "ldr.w   r14, [sp, #8]\n\t"
        "eor.w   r4,  r12, r12, asr #31\n\t"
        "orr.w   r3,  r3,  r4\n\t"
        "cmp     r3,  r14\n\t"
        "orr.w   r3,  r3,  #16\n\t"
        "clz     r3,  r3\n\t"
        "rsb.w   r3,  r3,  #27\n\t"
        "asr.w   r2,  r2,  r3\n\t"
        "asr.w   r12, r12, r3\n\t"
        "and.w   r2,  r2,  #63\n\t"
        "bfi     r2,  r12, #6,  #6\n\t"
        "ldrb.w  r5,  [r11, r2]\n\t"
        "ldr     r3,  [sp, #24]\n\t"        /* restore y0 (does NOT alter flags!) */
        "it      lo\n\t"
        "movlo   r5,  r3\n\t"
        "str     r5,  [sp, #12]\n\t"        /* prev_byte = y1 */
        "orr.w   r3,  r3,  r5,  lsl #8\n\t"
        "strh    r3,  [r1], #2\n\t"
        "mov     r12, r7\n\t"               /* next pA = a3 */
        "mov     r14, r10\n\t"              /* next pB = b3 */
        "ldr     r2,  [sp, #16]\n\t"
        "cmp     r1,  r2\n\t"
        "bne     10b\n\t"
        "19:\n\t"
        "ldr     r3, [sp, #20]\n\t"
        "str     r12, [r3, #0]\n\t"
        "str     r14, [r3, #4]\n\t"
        "ldr     r6, [sp, #12]\n\t"
        "str     r6, [r3, #16]\n\t"
        "2:\n\t"
        "add     sp, sp, #28\n\t"
        "pop     {r4-r11, pc}\n\t"
    );
}

/* Shared 8-sample DC + envelope mean_abs update helper (compact -Os, runs once per chunk). */
static __attribute__((noinline)) uint32_t fm_update_dc_pack(
    const uint32_t *src, uint32_t stride,
    int32_t *io_dc_i_q10, int32_t *io_dc_q_q10, uint32_t *io_mean_abs)
{
    int32_t dc_i = *io_dc_i_q10;
    int32_t dc_q = *io_dc_q_q10;
    if (stride > 0u) {
        int32_t si = 0, sq = 0;
        int32_t dci_cur = dc_i >> 10, dcq_cur = dc_q >> 10;
        uint32_t es = 0u;
        for (uint32_t j = 0u; j < 8u; j++) {
            uint32_t w = src[j * stride];
            int32_t vi = (int16_t)(w & 0xffffu);
            int32_t vq = (int16_t)(w >> 16);
            si += vi;
            sq += vq;
            int32_t di = vi - dci_cur; if (di < 0) di = -di;
            int32_t dq = vq - dcq_cur; if (dq < 0) dq = -dq;
            es += (uint32_t)(di + dq);
        }
        dc_i += ((si >> 3) << 6) - (dc_i >> 4);
        dc_q += ((sq >> 3) << 6) - (dc_q >> 4);
        *io_dc_i_q10 = dc_i;
        *io_dc_q_q10 = dc_q;
        if (io_mean_abs) {
            uint32_t ma = es >> 4;
            uint32_t cur = *io_mean_abs;
            *io_mean_abs = cur ? ((cur * 7u + ma) >> 3) : ma;
        }
    }
    return ((uint32_t)(uint16_t)(int16_t)(dc_i >> 10)) |
           ((uint32_t)(uint16_t)(int16_t)(dc_q >> 10) << 16);
}

/* Shared 256-sample cold-start DC + envelope mean_abs seeder (works for both 1-ant stride=2 & 2-ant stride=4). */
static __attribute__((noinline)) uint32_t fm_seed_dc_env(
    const uint32_t *src, uint32_t word_stride, int32_t *io_dc_i_q10, int32_t *io_dc_q_q10)
{
    int32_t si = 0, sq = 0;
    for (uint32_t k = 0u; k < 256u; k++) {
        uint32_t w = src[k * word_stride];
        si += (int16_t)(w & 0xffffu);
        sq += (int16_t)(w >> 16);
    }
    int32_t dci = si >> 8, dcq = sq >> 8;
    *io_dc_i_q10 = dci << 10;
    *io_dc_q_q10 = dcq << 10;
    uint32_t es = 0u;
    for (uint32_t k = 0u; k < 256u; k++) {
        uint32_t w = src[k * word_stride];
        int32_t di = (int16_t)(w & 0xffffu) - dci; if (di < 0) di = -di;
        int32_t dq = (int16_t)(w >> 16)     - dcq; if (dq < 0) dq = -dq;
        es += (uint32_t)(di + dq);
    }
    uint32_t ma = es >> 9; /* / 512 */
    return (ma > 0xffffu) ? 0xffffu : ma;
}

#ifdef TARGET_G3_1400
#include "s2_dcf.h"
#endif

/* Detect 16 B/sample half-updated 2-ant DMA beats ([A[k],B[k-1]], [A[k],B[k]])
 * vs clean 8 B/sample beats ([A[k],B[k]]). Phase-invariant: both eq_e and eq_o
 * place time-aligned (A[0], B[0]) at (p[0], p[3]) and (A[1], B[1]) at (p[4], p[7])! */
static __attribute__((noinline)) int detect_dual_dup2(const uint32_t *p)
{
    uint32_t eq_e = 0u, eq_o = 0u, b_nz = 0u;
    for (uint32_t k = 0u; k < 32u; k++) {
        uint32_t i = k << 2;
        if (p[i + 3u] != 0u) b_nz++;
        if (p[i + 1u] == p[i + 3u] && p[i + 2u] == p[i + 4u]) eq_e++;
        if (p[i + 0u] == p[i + 2u] && p[i + 3u] == p[i + 5u]) eq_o++;
    }
    return (b_nz >= 16u && (eq_e >= 20u || eq_o >= 20u)) ? 1 : 0;
}

/* Dual-antenna MRC chunk packer: zero-tile single-pass for BOTH 7.68M B/W (decim2_bw=1, n_units=take>>2)
 * and 10.24M full color (decim2_bw=0, n_units=take/3, multiple of 4 -> exact 12-sample chunks!). */
static __attribute__((noinline)) void burst_pack_fm_dual(
    const uint32_t *src, void *dst, uint32_t n_units,
    uint32_t io_state[5], int32_t dc_q10[4], uint32_t ma_ab[2],
    uint32_t *io_live_ma, int decim2_bw, int dup2)
{
    uint32_t wsh    = dup2 ? 2u : 1u; /* words per clean sample: 2 (dup2=0) or 4 (dup2=1) */
    uint32_t b_off  = dup2 ? 3u : 1u; /* phase-invariant clean B offset: +1 (dup2=0) or +3 (dup2=1) */
    uint32_t stride = (n_units >= 16u) ? ((n_units >> 2) << wsh) : 0u;
    uint32_t dc_ab[2];
    dc_ab[0] = fm_update_dc_pack(src + 0u,    stride, &dc_q10[0], &dc_q10[1], &ma_ab[0]);
    dc_ab[1] = fm_update_dc_pack(src + b_off, stride, &dc_q10[2], &dc_q10[3], &ma_ab[1]);
    uint32_t a = ma_ab[0], b = ma_ab[1];
    if (io_live_ma) *io_live_ma = (a > b) ? a : b;
    if (decim2_bw) {
        uint32_t thr = 0u;
        if (io_live_ma && (a >= 24u || b >= 24u)) {
            if (a > 2048u) a = 2048u;
            if (b > 2048u) b = 2048u;
            thr = (a * a + b * b) >> 3u;
        }
        m7_fm_dual_coh_decim2_asm(src, (uint16_t *)dst, n_units | (dup2 ? 0x80000000u : 0u),
                                  io_state, dc_ab, g_atan2_6x6, thr);
    } else {
        /* Single-Pass Zero-Tile 4-Quadrant Coherent Block MRC @ 10.24 MSPS (250 us = 4 kHz tracking!) */
        uint32_t *dst32 = (uint32_t *)dst;
        int32_t re_ema = (int32_t)io_state[2];
        int32_t im_ema = (int32_t)io_state[3];
        uint32_t ea_ema = (a * a) >> 5;
        uint32_t eb_ema = (b * b) >> 5;
        uint32_t prev_a = io_state[0], prev_b = io_state[1];
        uint32_t dca = dc_ab[0], dcb = dc_ab[1];
        while (n_units > 0u) {
            uint32_t blk  = (n_units > 1280u) ? 1280u : n_units; /* multiple of 4 -> 250 us (4 kHz MRC tracking, 4x less C overhead!) */
            uint32_t step = (blk >= 4u) ? (blk >> 2) : 1u;
            uint32_t ea = 0u, eb = 0u;
            int32_t cre = 0, cim = 0;
            const uint32_t *ps = src;
            for (uint32_t j = 0u; j < 4u && j * step < blk; j++) {
                uint32_t za, zb;
                int32_t pa, pb, cr, ci;
                __asm__(
                    "shsub16 %[za], %[wa], %[dca]\n\t"
                    "shsub16 %[zb], %[wb], %[dcb]\n\t"
                    "smuad   %[pa], %[za], %[za]\n\t"
                    "smuad   %[pb], %[zb], %[zb]\n\t"
                    "smuad   %[cr], %[za], %[zb]\n\t"
                    "smusdx  %[ci], %[zb], %[za]\n\t"
                    : [za] "=&r"(za), [zb] "=&r"(zb),
                      [pa] "=&r"(pa), [pb] "=&r"(pb),
                      [cr] "=&r"(cr), [ci] "=&r"(ci)
                    : [wa] "r"(ps[0]), [wb] "r"(ps[b_off]),
                      [dca] "r"(dca), [dcb] "r"(dcb)
                );
                ps += (step * 3u) << wsh;
                ea  += (uint32_t)pa >> 6;
                eb  += (uint32_t)pb >> 6;
                cre += cr >> 6;
                cim += ci >> 6;
            }
            ea_ema = (ea_ema * 3u + ea) >> 2;
            eb_ema = (eb_ema * 3u + eb) >> 2;
            re_ema = (re_ema * 7 + cre) >> 3;
            im_ema = (im_ema * 7 + cim) >> 3;
            uint32_t mode;
            if (ea_ema >= (eb_ema << 1)) {
                mode = 0u;
            } else if (eb_ema >= (ea_ema << 1)) {
                mode = 1u;
            } else {
                int32_t are = re_ema < 0 ? -re_ema : re_ema;
                int32_t aim = im_ema < 0 ? -im_ema : im_ema;
                if (are >= aim) mode = (re_ema >= 0) ? 2u : 3u;
                else            mode = (im_ema >= 0) ? 4u : 5u;
            }
            uint32_t ez = (mode == 0u) ? ea_ema : ((mode == 1u) ? eb_ema : ((ea_ema + eb_ema) >> 1));
            uint32_t rz = isqrt32(ez);
            if (rz < 1u) rz = 1u;
            uint32_t agc_q10 = ((mode >= 2u) ? 6400u : 5632u) / rz;
            if (agc_q10 < 1u) agc_q10 = 1u;
            if (agc_q10 > 28672u) agc_q10 = 28672u;
            uint32_t dc_z    = mrc_combine_word(dca, dcb, mode);
            uint32_t pz_raw  = mrc_combine_word(prev_a, prev_b, mode);
            uint32_t prev_ph = fm_agc_phase1(pz_raw, dc_z, agc_q10);
            uint32_t ctrl    = (prev_ph << 24) | ((uint32_t)(dup2 ? 1u : 0u) << 23) | (mode << 16) | agc_q10;
            (void)m7_fm_32_asm(src, dst32, blk >> 1, ctrl, dc_z, g_atan2_6x6);
            /* Exact midpoint sample (s[3*blk-2] + s[3*blk-1])/2 matches t = N - 1.5 of last phase! */
            uint32_t i2 = (blk * 3u - 2u) << wsh;
            uint32_t i1 = (blk * 3u - 1u) << wsh;
            __asm__("shadd16 %0, %1, %2" : "=r"(prev_a) : "r"(src[i2]),         "r"(src[i1]));
            __asm__("shadd16 %0, %1, %2" : "=r"(prev_b) : "r"(src[i2 + b_off]), "r"(src[i1 + b_off]));
            src     += (blk * 3u) << wsh;
            dst32   += blk >> 1;
            n_units -= blk;
        }
        io_state[0] = prev_a;
        io_state[1] = prev_b;
        io_state[2] = (uint32_t)re_ema;
        io_state[3] = (uint32_t)im_ema;
    }
}

/* Zero-tile single-pass 1-antenna FM-S8 packer (10.24M color via m7_fm_32_asm or 7.68M B/W via
 * m7_fm_dual_coh_decim2_asm with B=0 -> ZERO stack tiles, >18 MSPS, ovr=0!). */
static __attribute__((noinline)) void burst_pack_fm_i8_dc(
    const uint32_t *src, void *dst, uint32_t n_units,
    uint32_t io_state[5], int32_t *io_dc_i_q10, int32_t *io_dc_q_q10,
    uint32_t *io_mean_abs, int decim2_bw)
{
    uint32_t stride  = (n_units >= 32u) ? ((n_units >> 3) * (decim2_bw ? 8u : 6u)) : 0u;
    uint32_t dc_pack = fm_update_dc_pack(src, stride, io_dc_i_q10, io_dc_q_q10, io_mean_abs);
    if (decim2_bw) {
        uint32_t dc_ab[2] = { dc_pack, 0u };
        uint32_t a = io_mean_abs ? *io_mean_abs : 0u;
        uint32_t thr = 0u;
        if (a >= 24u) {
            if (a > 2048u) a = 2048u;
            thr = (a * a) >> 3u;
        }
        m7_fm_dual_coh_decim2_asm(src, (uint16_t *)dst, n_units,
                                  io_state, dc_ab, g_atan2_6x6, thr);
    } else {
        uint32_t agc_q10 = fm_calc_agc_q10(io_mean_abs ? *io_mean_abs : 256u);
        uint32_t ctrl    = ((io_state[0] & 0xffu) << 24) | agc_q10;
        io_state[0]      = m7_fm_32_asm(src, (uint32_t *)dst, n_units >> 1, ctrl, dc_pack, g_atan2_6x6);
    }
}

#ifndef TARGET_G3_1400
/* Direct AXI INCR8 burst raw int8 I/Q packer (ZERO FM math on M7 — 100% E3T demod!).
 * Reads 4 complex 16-bit I/Q samples (8 words) via LDMIA directly into registers,
 * shifts by sh, saturates to int8, and writes 2 packed uint32_t words (>40 MSPS!). */
static __attribute__((noinline)) int32_t burst_pack_iq_i8(const uint32_t *src, uint32_t *dst32,
                                                          uint32_t n_groups4, uint32_t sh,
                                                          int track_pk)
{
    int32_t pk = 0;
    for (uint32_t k = 0u; k < n_groups4; k++) {
        uint32_t w0, w1, w2, w3;
        __asm__ volatile(
            "ldmia %[p]!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t"
            "mov %[w0], r3\n\t"
            "mov %[w1], r5\n\t"
            "mov %[w2], r7\n\t"
            "mov %[w3], r9\n\t"
            : [p] "+r"(src), [w0] "=r"(w0), [w1] "=r"(w1), [w2] "=r"(w2), [w3] "=r"(w3)
            :
            : "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "memory"
        );
        int32_t i0 = (int16_t)(w0 & 0xffffu), q0 = (int16_t)(w0 >> 16);
        int32_t i1 = (int16_t)(w1 & 0xffffu), q1 = (int16_t)(w1 >> 16);
        int32_t i2 = (int16_t)(w2 & 0xffffu), q2 = (int16_t)(w2 >> 16);
        int32_t i3 = (int16_t)(w3 & 0xffffu), q3 = (int16_t)(w3 >> 16);
        if (track_pk && ((k & 15u) == 0u)) {
            int32_t ai = i0 < 0 ? -i0 : i0;
            int32_t aq = q0 < 0 ? -q0 : q0;
            if (ai > pk) pk = ai;
            if (aq > pk) pk = aq;
        }
        uint32_t o0 = ((uint32_t)(uint8_t)ssat8(i0 >> sh)) |
                      ((uint32_t)(uint8_t)ssat8(q0 >> sh) << 8) |
                      ((uint32_t)(uint8_t)ssat8(i1 >> sh) << 16) |
                      ((uint32_t)(uint8_t)ssat8(q1 >> sh) << 24);
        uint32_t o1 = ((uint32_t)(uint8_t)ssat8(i2 >> sh)) |
                      ((uint32_t)(uint8_t)ssat8(q2 >> sh) << 8) |
                      ((uint32_t)(uint8_t)ssat8(i3 >> sh) << 16) |
                      ((uint32_t)(uint8_t)ssat8(q3 >> sh) << 24);
        *dst32++ = o0;
        *dst32++ = o1;
    }
    return pk;
}
#endif

/* Continuous gapless real-time int8 streamer from SHARERAM ring using AXI INCR8 LDMIA bursts.
 * - decim=0: ON-M7 FM DISCRIMINATOR! Full 15.36 MSPS real int8 CVBS baseband = 15.36 MB/s
 *            (preserves full 4.43 MHz PAL + 3.58 MHz NTSC color at half the USB bandwidth!)
 * - decim=1: full 15.36 MSPS int8 I/Q = 30.72 MB/s
 * - decim=2: 7.68 MSPS int8 I/Q = 15.36 MB/s
 * - shift=0..8: fixed right-shift; shift=0xff: per-burst dynamic auto-shift
 * - total_out_bytes=0xffffffff: stream continuously forever until USB host disconnects
 */
static __attribute__((noinline)) uint32_t ant_sel_to_mask(uint32_t ant_sel)
{
    if (ant_sel == 0u)      return 0x04u; /* ANT2 (RXDFE2) */
    if (ant_sel == 1u)      return 0x08u; /* ANT3 (RXDFE3) */
    if (ant_sel == 2u)      return 0x01u; /* RX0  (RXDFE0, G3) */
    if (ant_sel == 3u)      return 0x02u; /* RX1  (RXDFE1, G3) */
    /* Only 0x0c (ANT2+ANT3) is 100% continuous zero-duplicate 8 B/samp MRC in Sparrow2 silicon!
     * (0x03 is 100% 16 B/samp duplicated; 0x05 & 0x0a intermittently duplicate 12% of DMA words.) */
    if (ant_sel >= 4u && ant_sel <= 6u) return 0x0cu;
    return ant_sel & 0x0fu;
}

static __attribute__((noinline)) void run_iq_field_fm(void *dev, uint32_t total_out_bytes, uint32_t ant_sel,
                            uint32_t bw_code, uint32_t flags);
static uint32_t run_iq_capture(uint32_t cfg, uint32_t len, uint32_t ant_mask, uint32_t sf_count,
                               uint32_t timeout_ms, uint32_t *out_st);

static __attribute__((noinline)) void run_iq_stream_i8(void *dev, uint32_t ant_sel, uint32_t decim,
                             uint32_t total_out_bytes, uint32_t shift)
{
    if (decim == 0u) {
        run_iq_field_fm(dev, total_out_bytes, ant_sel, 0u, 0u);
        return;
    }
#ifdef TARGET_G3_1400
    /* Compact G3 snapshot int8 I/Q streamer (frees ~850 B ITCM for zero-TBB 32B-aligned FM kernels) */
    uint32_t ant_mask = (ant_sel <= 3u) ? ant_sel_to_mask(ant_sel) : (ant_sel & 0x0fu);
    uint32_t max_out  = (IQ_DUMP_MAX >> 2) & ~31u;
    if (total_out_bytes == 0u || total_out_bytes > max_out) total_out_bytes = max_out;
    uint32_t cap_len  = total_out_bytes << 2;
    uint32_t st = 0u;
    (void)run_iq_capture(0x00103100u, cap_len, ant_mask, 0xffffu, 250u, &st);
    const uint32_t *p0 = (const uint32_t *)(uintptr_t)IQ_DUMP_DST;
    int32_t pk = 0;
    for (uint32_t k = 0u; k < 512u; k++) {
        uint32_t w = p0[k << 1];
        int32_t vi = (int16_t)(w & 0xffffu); if (vi < 0) vi = -vi;
        int32_t vq = (int16_t)(w >> 16);     if (vq < 0) vq = -vq;
        if (vi > pk) pk = vi;
        if (vq > pk) pk = vq;
    }
    uint32_t sh = (shift == 0xffu) ? 0u : (shift > 8u ? 8u : shift);
    if (shift == 0xffu) { while (sh < 7u && (pk >> sh) > 110) sh++; }
    if (send_rsp(dev, CMD_IQ_STREAM_I8, (((uint32_t)pk & 0xffffu) << 16) | (sh << 8),
                 NULL, total_out_bytes) < 0) return;
    uint32_t nsamp = total_out_bytes >> 1, done = 0u;
    while (done < nsamp) {
        uint32_t take = nsamp - done;
        if (take > 32768u) take = 32768u;
        int8_t *dst = (int8_t *)g_stream_buf;
        for (uint32_t k = 0u; k < take; k++) {
            uint32_t w = p0[(done + k) << 1];
            dst[2u * k]      = (int8_t)ssat8(((int16_t)(w & 0xffffu)) >> sh);
            dst[2u * k + 1u] = (int8_t)ssat8(((int16_t)(w >> 16)) >> sh);
        }
        if (usb_send_all(dev, g_stream_buf, take << 1) < 0) break;
        done += take;
    }
    return;
#else
    stop_warm_dma_if_active();
    uint32_t base = get_live_dump_base();
    const uint32_t ring_base = IQ_DUMP_DST;
    const uint32_t ring_len  = (IQ_DUMP_MAX < 0x001e0000u) ? IQ_DUMP_MAX : 0x001e0000u;
    if (decim > 4u) decim = 4u;
    if (total_out_bytes == 0u) total_out_bytes = 0x00400000u; /* 4 MiB default */
    const int infinite = (total_out_bytes == 0xffffffffu) ? 1 : 0;
    uint32_t ant_mask = (ant_sel <= 3u) ? ant_sel_to_mask(ant_sel) : (ant_sel & 0x0fu);
    const int auto_shift = (shift == 0xffu) ? 1 : 0;
    uint32_t cur_shift = auto_shift ? 3u : (shift > 8u ? 8u : shift);

    wait_g3_rx_active(1500u);

    const uint32_t expected_ctl = 1u | (1u << 8) | (ant_mask << 16);
    uint32_t start_wr = ring_base;
    if (!rxdfe_arm_dma_wait(base, ring_base, ring_len, 0x00103100u,
                            expected_ctl, 0x00040000u, &start_wr)) {
        send_rsp(dev, CMD_IQ_STREAM_I8, 0xe0000005u, NULL, 0u);
        goto stop;
    }

    int32_t init_pk = 0;
    {
        for (uint32_t w = 0u; w < 20u; w++) {
            uint32_t cur = REG32(base + 0x5cu);
            if (cur >= ring_base + 8192u && cur < ring_base + ring_len) break;
            VTASK_DELAY(1);
        }
        dcache_invalidate_range(ring_base, 8192u);
        const uint32_t *p0 = (const uint32_t *)(uintptr_t)ring_base;
        for (uint32_t k = 0u; k < 1024u; k += 4u) {
            uint32_t w0 = p0[k * 2u];
            int32_t vi = (int16_t)(w0 & 0xffffu);
            int32_t vq = (int16_t)(w0 >> 16);
            if (vi < 0) vi = -vi;
            if (vq < 0) vq = -vq;
            if (vi > init_pk) init_pk = vi;
            if (vq > init_pk) init_pk = vq;
        }
        if (auto_shift) {
            uint32_t want = 0u;
            while (want < 7u && (init_pk >> want) > 110) want++;
            cur_shift = want;
        }
    }

    uint32_t status_word = (((uint32_t)init_pk & 0xffffu) << 16) | ((cur_shift & 0xffu) << 8);
    if (send_rsp(dev, CMD_IQ_STREAM_I8, status_word, NULL, total_out_bytes) < 0) goto stop;

    uint32_t rd_off = 0u;
    uint32_t prev_wr = (start_wr - ring_base) & ~31u;
    uint32_t dma_total_samps = prev_wr >> 3;
    uint32_t out_sent = 0u;
    uint32_t need_dma_samps = infinite ? 0xffffffffu : (total_out_bytes >> 1);
    int dma_frozen = 0;
    uint32_t stalls = 0u;
    uint32_t overruns = 0u;

    while (infinite || out_sent < total_out_bytes) {
        if (!dma_frozen) {
            if (REG32(L1C_RXDFE_DUMP_CTL + 0x00u) != expected_ctl)
                REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;
            uint32_t wr = REG32(base + 0x5cu);
            if (wr < ring_base || wr >= ring_base + ring_len) {
                VTASK_DELAY(1);
                if (++stalls > 500u) break;
                continue;
            }
            uint32_t wr_off = (wr - ring_base) & ~31u;
            uint32_t delta = (wr_off >= prev_wr) ? (wr_off - prev_wr)
                                                 : (ring_len - prev_wr + wr_off);
            prev_wr = wr_off;
            dma_total_samps += delta >> 3;
            if (!infinite && dma_total_samps >= need_dma_samps + 512u) {
                rxdfe_stop_dma(base);
                dma_frozen = 1;
            }
        }
        uint32_t avail = (prev_wr >= rd_off) ? (prev_wr - rd_off) : (ring_len - rd_off + prev_wr);
        if (!dma_frozen && avail > (ring_len - 65536u)) {
            overruns++;
            rd_off += 737280u;
            if (rd_off >= ring_len) rd_off -= ring_len;
            avail -= 737280u;
        }
        uint32_t rem_samps = infinite ? 32768u : ((total_out_bytes - out_sent) >> 1);
        uint32_t target_samps = rem_samps < 32768u ? rem_samps : 32768u;
        uint32_t avail_samps = avail >> 3;
        if (dma_frozen) {
            if (avail_samps < 4u) break;
            if (target_samps > avail_samps) target_samps = avail_samps;
        } else if (avail_samps < target_samps) {
            if (avail_samps < target_samps / 2u && avail_samps < 8192u) VTASK_DELAY(1);
            if (++stalls > 40000u) break;
            continue;
        }
        stalls = 0u;

        uint32_t n_samps = target_samps & ~3u;
        if (n_samps == 0u) n_samps = target_samps;
        uint32_t sh = cur_shift;
        uint32_t done = 0u;
        uint32_t *dst32 = (uint32_t *)g_stream_buf;
        while (done < n_samps) {
            uint32_t contig_samps = (ring_len - rd_off) >> 3;
            uint32_t take = n_samps - done;
            if (take > contig_samps) take = contig_samps;
            take &= ~3u;
            if (take == 0u) { rd_off = 0u; continue; }
            (void)burst_pack_iq_i8((const uint32_t *)(uintptr_t)(ring_base + rd_off),
                                   dst32 + (done >> 1), take >> 2, sh, 0);
            rd_off += take << 3;
            if (rd_off >= ring_len) rd_off -= ring_len;
            done += take;
        }

        uint32_t nbytes = n_samps << 1;
        if (usb_send_all(dev, g_stream_buf, nbytes) < 0) break;
        out_sent += nbytes;
    }
    g_last_stream_overruns = overruns;
    /* Guarantee exact hdr.len bytes on USB even on unexpected early break */
    if (!infinite && out_sent < total_out_bytes) {
        for (uint32_t k = 0u; k < 1024u; k++) ((uint32_t *)g_stream_buf)[k] = 0u;
        while (out_sent < total_out_bytes) {
            uint32_t rem = total_out_bytes - out_sent;
            if (rem > 4096u) rem = 4096u;
            if (usb_send_all(dev, g_stream_buf, rem) < 0) break;
            out_sent += rem;
        }
    }

stop:
    rxdfe_stop_dma(base);
#endif
}

/* Drop-free full-field 15.36 MSPS / 7.68 MSPS int8 FM-CVBS capture into HOOK_RAM (g_fm_field).
 * flags:
 *   bit 0 (1): wait_win       - wait for active RX dwell window
 *   bit 1 (2): decim2_bw      - 4-tap [1,1,1,1]/4 anti-aliased 2:1 decimator (7.68 MSPS FAST B/W)
 *   bit 2 (4): async_tx       - overlap M7 FM-demod with odji_usb_tx_task 16 KiB USB3 DMA (~45-50 FPS!)
 *   bit 3 (8): keep_dma_warm  - keep RXDFE DMA continuously running across fields (0 ms re-arm gap!)
 *   bit 13 (8192): gap_fill   - when the RXDFE DMA stands still (the stock receiver's 6.000 ms seize, only
 *                               with a signal on air), emit FM_FILL_WORD marker bytes for the samples that
 *                               never arrived, at their exact stream position, so the sample timeline stays
 *                               intact; the daemon blanks the run and conceals those rows (ported from djAI).
 *   bit 14 (16384): dc_fit    - G3 CP offload: fit the DC per <= 512-sample segment by circle fit and hand
 *                               the CP one DC per segment (cut at DC steps) instead of its mean tracker.
 * hdr.status packs (mean_abs << 16) | (tx_diag << 6) | (prev overruns & 0x3f); tx_diag =
 * dup2 << 9 | prev tx_full_waits << 6 | start lag behind DMA in 0.25 ms units (6 bits).
 */
#define DWT_CYCCNT_REG (*(volatile uint32_t *)0xE0001004u)
#define FM_FILL_WORD   0x807f807fu   /* +127 / -128 alternating: never produced by the FM packers in runs */
#ifdef TARGET_G3_1400
/* dc_fit pipeline: the AP fits chunk N+1 while the CP demodulates chunk N (the CP alone uses ~87 % of
 * real time, the serial fit pushed it past). A TX slot the CP job writes is published (g_tx_wr) only
 * once that job is done. Waits for the job in flight and publishes; 0 = the CP job failed. */
static int cp_pipe_flush(uint32_t *io_inflight, uint32_t *io_pub, uint32_t *io_ma)
{
    if (!*io_inflight) return 1;
    uint32_t ma = *io_ma;
    const int ok = cp_wait_job(*io_inflight, &ma);
    *io_inflight = 0u;
    if (ok) *io_ma = ma;
    else {   /* timed out: its slot bytes are stale, mark them as a hole (n_samps/dst_addr still describe this job) */
        cp_ctrl_t *cp = (cp_ctrl_t *)(uintptr_t)CP_CTRL_ADDR;
        uint32_t *w = (uint32_t *)(uintptr_t)cp->dst_addr;
        for (uint32_t n = cp->n_samps >> (cp->op == CP_OP_DEMOD_7M_BW); n >= 4u; n -= 4u) *w++ = FM_FILL_WORD;
    }
    if (*io_pub) {
        __asm__ volatile("dmb sy\n\t" ::: "memory");
        g_tx_wr = *io_pub;
        *io_pub = 0u;
    }
    return ok;
}
#endif
static uint32_t g_rate_q20[2];       /* gap filler: ring bytes per 2^20 DWT cycles (EMA over streams), per stride (dup2) */
static __attribute__((noinline)) void run_iq_field_fm(void *dev, uint32_t total_out_bytes, uint32_t ant_sel,
                            uint32_t bw_code, uint32_t flags)
{
    uint32_t base = get_live_dump_base();
    const int wait_win      = (flags & 1u) ? 1 : 0;
    const int decim2_bw     = (flags & 2u) ? 1 : 0;
    const int keep_dma_warm = (flags & 8u) ? 1 : 0;
#ifdef TARGET_G3_1400
    const int use_cp        = ((flags & 64u) && ((cp_ctrl_t *)(uintptr_t)CP_CTRL_ADDR)->cp_ready == CP_READY_MAGIC) ? 1 : 0;
#else
    const int use_cp        = 0;
#endif
    const int decim32_clr   = (!decim2_bw && !use_cp); /* 10.24M AP fallback when CP not active */
    if (total_out_bytes == 0u) {
        total_out_bytes = decim2_bw ? (FM_FIELD_MAX_BYTES >> 1) : FM_FIELD_MAX_BYTES;
    } else if (total_out_bytes > 0x00800000u) {
        total_out_bytes = 0x00800000u;
    }
    total_out_bytes &= ~31u;
    if (total_out_bytes < 1024u) total_out_bytes = 1024u;

#ifdef TARGET_G3_1400
    if (bw_code == 4u || bw_code == 5u) (void)set_bw_code(bw_code);
    if (wait_win) {
        wait_g3_rx_active(550u);
    }
#else
    (void)wait_win;
    if (bw_code >= 1u && bw_code <= 6u) (void)set_bw_code(bw_code);
#endif

    const uint32_t ring_base = IQ_DUMP_DST;
    /* 0x00135000 = 1,265,664 B: exact multiple of 32, 64, 96, 128, 192, AND 256 B;
     * stays strictly within 0x73280000..0x733b4fff (44 KiB below Ch0 & 100% in CP R10)! */
    const uint32_t ring_len  = 0x00135000u;
    uint32_t ant_mask = ant_sel_to_mask(ant_sel);
    const int      dual_mrc       = (popcount4(ant_mask) == 2u) ? 1 : 0;
    const uint32_t expected_ctl   = 1u | (1u << 8) | (ant_mask << 16);
    const uint32_t warm_key       = expected_ctl | ((uint32_t)decim2_bw << 31) |
                                    ((uint32_t)decim32_clr << 30) | ((uint32_t)use_cp << 29);

    uint32_t rd_off      = 0u;
    uint32_t prev_wr     = 0u;
    uint32_t dma_total   = 0u;
    uint32_t fm_state[5];
    fm_state[0] = 0x00000001u;
    fm_state[1] = dual_mrc ? 0x00000001u : 0u;
    fm_state[2] = 0u; fm_state[3] = 0u; fm_state[4] = 0u;
    int32_t  fm_dc_q10[4];
    fm_dc_q10[0] = 0; fm_dc_q10[1] = 0; fm_dc_q10[2] = 0; fm_dc_q10[3] = 0;
    uint32_t fm_ma_ab[2];
    fm_ma_ab[0] = 0u; fm_ma_ab[1] = 0u;
#ifdef TARGET_G3_1400
    const int dc_fit = (flags & 16384u) ? 1 : 0;   /* circle-fit DC for the CP offload (daemon set-dcfit) */
    dcf_t dcf_a, dcf_b;
    dcf_reset(&dcf_a);
    dcf_reset(&dcf_b);
    cp_ctrl_t *const cpc = (cp_ctrl_t *)(uintptr_t)CP_CTRL_ADDR;
    uint32_t cp_inflight = 0u;   /* seq of the CP job in flight (dc_fit pipeline), 0 = none */
    uint32_t cp_pub      = 0u;   /* g_tx_wr to publish once it is done, 0 = nothing */
    uint32_t stg[CP_MAX_SEG][3]; /* next job's DC segments, staged while the CP still reads seg[] */
#endif
    int      dc_seeded   = 0;
    int      warm_ok     = 0;
    int      dup2        = 0;
    uint32_t start_lag_b = 0u; /* DMA bytes still unread when this epoch starts */
    uint32_t overruns    = 0u;

    if (keep_dma_warm && g_warm_ctl == warm_key &&
        REG32(L1C_RXDFE_DUMP_CTL + 0x00u) == expected_ctl) {
        uint32_t wr = REG32(base + 0x5cu);
        if (wr >= ring_base && wr < ring_base + ring_len) {
            uint32_t wr_off = (wr - ring_base) & ~31u;
            uint32_t lag = (wr_off >= g_warm_rd_off) ? (wr_off - g_warm_rd_off)
                                                     : (ring_len - g_warm_rd_off + wr_off);
            /* lag is modulo ring_len, so a gap of more than one ring (10.6 ms) since the last
             * epoch shows up as a small lag. Bound it by the clock: backlog at the end of the
             * last epoch + DMA since then (+2 ticks covers tick granularity and the last chunk).
             * If that could reach a full ring, resume at live and count an overrun. A large but
             * unlapped lag resumes and the loop's own (counted) snap handles it; this replaces
             * the uncounted 6 ms snap and a third branch that was dead (lag < ring_len). */
            uint32_t end_lag = (g_warm_wr >= g_warm_rd_off) ? (g_warm_wr - g_warm_rd_off)
                                                            : (ring_len - g_warm_rd_off + g_warm_wr);
            uint32_t el = XTASK_GET_TICK() - g_warm_tk + 2u;
            prev_wr = wr_off;
            dup2    = (int)g_warm_dup2;
            start_lag_b = lag;
            rd_off    = g_warm_rd_off;
            dma_total = lag;
            if (el > 31u || end_lag + el * (122880u << dup2) >= ring_len) {
                overruns    = 1u;
                start_lag_b = ring_len;
                rd_off      = wr_off;
                dma_total   = 0u;
            }
            dc_seeded = 1;
            for (uint32_t i = 0u; i < 5u; i++) fm_state[i]  = g_warm_fm_state[i];
            for (uint32_t i = 0u; i < 4u; i++) fm_dc_q10[i] = g_warm_dc_q10[i];
            fm_ma_ab[0] = g_warm_ma_ab[0];
            fm_ma_ab[1] = g_warm_ma_ab[1];
            warm_ok = 1;
        }
    }

    if (!warm_ok) {
        /* Cold (re)arm: let the last epoch's TX tail finish first (epochs end without
         * draining), so neither USB DMA nor the higher-prio TX task overlaps the arm and the
         * 2 ms mux-latch wait before the dup2 probe. Spins like the old epoch-end drain did, so
         * the arm keeps its old (not tick-aligned) timing. Warm resumes skip this. */
        {
            uint32_t t_d0 = XTASK_GET_TICK(), dw = 0u;
            while (g_tx_rd != g_tx_wr && dw < 2000u) {
                if ((XTASK_GET_TICK() - t_d0) < 3u) __asm__ volatile("nop" ::: "memory");
                else { VTASK_DELAY(1); dw++; }
            }
        }
        g_warm_ctl = 0u;
        uint32_t start_wr = 0u;
        if (!rxdfe_arm_dma_wait(base, ring_base, ring_len, 0x00103100u,
                                expected_ctl, 0x00040000u, &start_wr)) {
            rxdfe_stop_dma(base);
            send_rsp(dev, CMD_IQ_FIELD_FM, 0xe0000005u, NULL, 0u);
            return;
        }
        /* Wait 2 ms on dual_mrc cold start so L1C's 1 ms ISR latches the 0x0c mux into HW
         * before probing dup2 (otherwise ring[0..64K] can still contain a 0x04 subframe!). */
        if (dual_mrc) {
            VTASK_DELAY(2);
            uint32_t wr2 = REG32(base + 0x5cu);
            if (wr2 >= ring_base && wr2 < ring_base + ring_len) start_wr = wr2;
        }
        prev_wr   = (start_wr - ring_base) & ~31u;
        rd_off    = dual_mrc ? ((prev_wr >= 4096u) ? ((prev_wr - 4096u) & ~255u) : 0u) : 0u;
        dma_total = (prev_wr >= rd_off) ? (prev_wr - rd_off) : 0u;
#ifdef TARGET_G3_1400
        if (use_cp) {
            (void)cp_exec_job(CP_OP_RESET_STATE, 0u, 0u, 0u, 0u, 1u, NULL);
            g_cp_need_reseed = 1u;
        }
#endif
    }

    uint32_t produced   = 0u;
    uint32_t max_avail  = (prev_wr >= rd_off) ? (prev_wr - rd_off) : (ring_len - rd_off + prev_wr);
    uint32_t stalls     = 0u;
    int      dma_frozen = 0;

#ifdef TARGET_G3_1400
    if (flags & 4096u) usb_tx_pool_upgrade(dev);   /* bit 12: 24 KiB USB TX requests (see usb_tx_pool_upgrade) */
#endif
    /* Always stream via overlapped 8 KiB USB3 TX ring (odji_usb_tx_task) for both streaming & one-shot! */
    const uint32_t tx_chunk_max = TX_SLOT_BYTES;
    uint32_t tx_slot_seq = 0u;
    uint32_t tx_fill     = 0u;
    uint32_t tx_target   = (total_out_bytes >= tx_chunk_max) ? tx_chunk_max : total_out_bytes;
    uint32_t live_mean_abs = (warm_ok && dc_seeded) ? g_warm_mean_abs : 0u;

    {
        uint32_t init_mean_abs = live_mean_abs;
        const uint32_t seed_bytes = dual_mrc ? 4096u : 2048u; /* 256 samples (up to 16 B/s if dup2=1!) */
        if (!warm_ok || !dc_seeded || init_mean_abs == 0u) {
            uint32_t init_avail = max_avail;
            for (uint32_t w = 0u; w < 200u && init_avail < seed_bytes; w++) {
                uint32_t wr = REG32(base + 0x5cu);
                if (wr >= ring_base && wr < ring_base + ring_len) {
                    uint32_t wr_off = (wr - ring_base) & ~31u;
                    uint32_t delta = (wr_off >= prev_wr) ? (wr_off - prev_wr) : (ring_len - prev_wr + wr_off);
                    prev_wr = wr_off;
                    dma_total += delta;
                    init_avail = (prev_wr >= rd_off) ? (prev_wr - rd_off) : (ring_len - rd_off + prev_wr);
                }
                if (init_avail < seed_bytes) VTASK_DELAY(1);
            }
            if (init_avail >= seed_bytes) {
                uint32_t probe_off = (prev_wr >= seed_bytes) ? ((prev_wr - seed_bytes) & ~31u) : 0u;
                const uint32_t *psrc = (const uint32_t *)(uintptr_t)(ring_base + probe_off);
                if (dual_mrc) {
                    dup2 = detect_dual_dup2(psrc);
                    uint32_t ws    = dup2 ? 4u : 2u;
                    uint32_t b_off = dup2 ? 3u : 1u;
                    fm_ma_ab[0] = fm_seed_dc_env(psrc + 0u,    ws, &fm_dc_q10[0], &fm_dc_q10[1]);
                    fm_ma_ab[1] = fm_seed_dc_env(psrc + b_off, ws, &fm_dc_q10[2], &fm_dc_q10[3]);
                    init_mean_abs = (fm_ma_ab[0] > fm_ma_ab[1]) ? fm_ma_ab[0] : fm_ma_ab[1];
                } else {
                    init_mean_abs = fm_seed_dc_env(psrc, 2u, &fm_dc_q10[0], &fm_dc_q10[1]);
                }
                dc_seeded = 1;
                live_mean_abs = init_mean_abs;
            }
        }
        /* 0.25 ms of DMA at 15.36 MSPS = 3840 samples x (8 or 16 B) */
        uint32_t lag_q = start_lag_b / (dup2 ? 61440u : 30720u);
        if (lag_q > 63u) lag_q = 63u;
        uint32_t st_w = ((init_mean_abs & 0xffffu) << 16) |
                        (((g_last_stream_tx_diag & 0x3c0u) | lag_q) << 6) |
                        (g_last_stream_overruns & 0x3fu);
        /* Queue the header as its own 16 B TX slot (the same 16 B USB write send_rsp did)
         * instead of blocking here until the host reads it: host turnaround was DMA backlog.
         * A failed write sets g_tx_err, which ends this epoch cold like a failed send_rsp.
         * The last epoch's tail may still be queued: the header goes behind it (FIFO). After
         * an error, wait until the TX task has dropped those slots before clearing g_tx_err. */
        while ((g_tx_wr - g_tx_rd) >= (g_tx_err ? 1u : TX_RING_SLOTS)) VTASK_DELAY(1);
        tx_slot_seq = g_tx_wr;
        uint32_t *hp = (uint32_t *)(g_fm_field + ((tx_slot_seq & TX_RING_MASK) * TX_SLOT_BYTES));
        hp[0] = ODJI_MAGIC;
        hp[1] = CMD_IQ_FIELD_FM;
        hp[2] = st_w;
        hp[3] = total_out_bytes;
        g_tx_len[tx_slot_seq & TX_RING_MASK] = sizeof(struct odji_rsp);
        g_tx_err = 0;
        g_tx_dev = dev;
        __asm__ volatile("dmb sy\n\t" ::: "memory");
        g_tx_wr = ++tx_slot_seq;
    }

    const uint32_t need_samps = decim2_bw ? (total_out_bytes << 1)
                                          : (use_cp ? total_out_bytes : ((total_out_bytes >> 1) * 3u));
    uint32_t t_field0        = XTASK_GET_TICK();
    uint32_t last_yield_tick = t_field0;
    uint32_t stall_t0        = 0u;
    uint32_t tx_full_waits   = 0u;
    int      stalling        = 0;
    const uint32_t samp_shift     = dup2 ? 4u : 3u;
    const uint32_t need_dma_bytes = need_samps << samp_shift;
    g_diag[3] = t_field0;
    g_diag[4] = 0u;

    /* Gap filler. off = dma_total - rate * (now - cyc0) in ring bytes; the DMA can only lag the clock,
     * so env (the highest off since the last gap) minus off at the resume is what never arrived. */
    REG32(0xE000EDFCu) |= (1u << 24); /* DEMCR.TRCENA */
    REG32(0xE0001000u) |= 1u;         /* DWT_CTRL.CYCCNTENA */
    const int      gap_fill     = ((flags & 8192u) && keep_dma_warm) ? 1 : 0;
    const uint32_t unit_samps   = decim2_bw ? 8u : (use_cp ? 4u : 12u);  /* packer input granule */
    /* 15.36 MSPS x 8 B (x2 with dup2) at DWT 624 MHz (measured on G3 by djAI), self-calibrated below */
    const uint32_t rate_nom_q20 = 206488u << dup2;
    const uint32_t rate_q20     = (g_rate_q20[dup2] > (rate_nom_q20 >> 1) && g_rate_q20[dup2] < (rate_nom_q20 << 1))
                                  ? g_rate_q20[dup2] : rate_nom_q20;
    /* output bytes of the nominal 6.000 ms seize: 92160 input samples at the packer's ratio */
    const uint32_t fill_nom     = decim2_bw ? 46080u : (use_cp ? 92160u : 61440u);
    const uint32_t cyc0         = DWT_CYCCNT_REG;
    uint32_t last_adv_c = cyc0, flow_bytes = 0u, flow_cyc = 0u;
    uint32_t fill_pending = 0u, fill_at_total = 0u;
    /* snap above 6 ms + 4096 samples (latency cap), never past the 2.1 ms lap margin */
    uint32_t snap_at = 737280u + (4096u << samp_shift);
    if (snap_at > ring_len - (32768u << samp_shift)) snap_at = ring_len - (32768u << samp_shift);
    int32_t  off_env = 0;
    int      off_env_ok = 0;
    if (warm_ok && !overruns) {   /* a seize can span the epoch boundary: continue the filler where it stopped */
        fill_pending  = g_warm_gf[0];
        fill_at_total = g_warm_gf[1];
        off_env       = (int32_t)g_warm_gf[2] + (int32_t)(((uint64_t)(cyc0 - g_warm_gf[5]) * g_warm_gf[6]) >> 20);
        off_env_ok    = (int)g_warm_gf[3];
        last_adv_c    = g_warm_gf[4];
    }
    while (produced < total_out_bytes) {
#ifdef TARGET_G3_1400
        /* publish a finished CP job's slot right away (also while waiting for samples) */
        if (cp_inflight && cpc->done_seq == cp_inflight) (void)cp_pipe_flush(&cp_inflight, &cp_pub, &live_mean_abs);
#endif
        if (!dma_frozen) {
            uint32_t ctl_now = REG32(L1C_RXDFE_DUMP_CTL + 0x00u);
            if (ctl_now != expected_ctl) {
                g_diag[1]++;
                g_diag[2] = ctl_now;
                REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;
            }
            uint32_t wr = REG32(base + 0x5cu);
            if (wr >= ring_base && wr < ring_base + ring_len) {
                uint32_t wr_off = (wr - ring_base) & ~31u;
                uint32_t delta = (wr_off >= prev_wr) ? (wr_off - prev_wr)
                                                     : (ring_len - prev_wr + wr_off);
                prev_wr = wr_off;
                dma_total += delta;
                if (delta != 0u) {   /* gap detection + ring-rate measurement */
                    const uint32_t now_c = DWT_CYCCNT_REG;
                    const uint32_t adv_c = now_c - last_adv_c;
                    const int32_t  off   = (int32_t)(dma_total -
                                           (uint32_t)(((uint64_t)(now_c - cyc0) * rate_q20) >> 20));
                    if (adv_c > 1000u * 624u) {   /* > 1 ms without DMA progress: a seize ended */
                        if (off_env_ok && off_env > off) {
                            const uint32_t miss_s = (uint32_t)(off_env - off) >> samp_shift;
                            uint32_t miss_out = decim2_bw ? (miss_s >> 1) : (use_cp ? miss_s : ((miss_s / 3u) << 1));
                            /* The seize is a fixed 6.000 ms of the sample clock (djAI measured 92096..92140
                             * output samples, limited by the poll): snap to it, the decoder needs the line
                             * grid to continue within a few samples. Anything else is not filled: a poll
                             * stall longer than one ring lap (5-10 ms) also shows up here as a deficit. */
                            const int is_seize = (miss_out > fill_nom - fill_nom / 30u &&
                                                  miss_out < fill_nom + fill_nom / 30u) ? 1 : 0;
                            if (gap_fill && is_seize && fill_nom < (total_out_bytes >> 1)) {
                                miss_out = fill_nom;
                                if (!fill_pending) fill_at_total = dma_total - delta;
                                fill_pending += miss_out;
                                g_diag[5]++;
                                g_diag[6] = miss_out;
                            }
                        }
                        off_env = off;
                        off_env_ok = 1;
                    } else {
                        flow_bytes += delta;
                        flow_cyc   += adv_c;
                        if (!off_env_ok || off > off_env) { off_env = off; off_env_ok = 1; }
                    }
                    last_adv_c = now_c;
                }
                {
                    /* Log DMA stalls >= 2 ms (in single-antenna mode the M7 outruns the DMA, so
                     * a poll without progress for 2 ticks means the DMA itself stopped). */
                    uint32_t tk = XTASK_GET_TICK();
                    uint32_t *e = &g_diag[8u + (g_diag[0] & 15u) * 16u];
                    if (delta != 0u) {
                        if (g_diag[4]) { e[1] = tk - g_diag[3]; g_diag[0]++; g_diag[4] = 0u; }
                        g_diag[3] = tk;
                    } else if (!g_diag[4] && (uint32_t)(tk - g_diag[3]) >= 2u) {
                        e[0] = g_diag[3];
#ifdef TARGET_G3_1400
                        e[2] = REG32(L1C_RF_RX_STATE);
#endif
                        e[3] = REG32(L1C_RF_CUR_NF);
                        e[4] = REG32(L1C_RXDFE_DUMP_CTL + 0x00u);
                        g_diag[4] = 1u;
                    }
                }
                if (!keep_dma_warm && dma_total >= need_dma_bytes) {
                    rxdfe_stop_dma(base);
                    dma_frozen = 1;
                }
            }
        }

        uint32_t avail = (prev_wr >= rd_off) ? (prev_wr - rd_off)
                                             : (ring_len - rd_off + prev_wr);
        if (avail > max_avail) max_avail = avail;
        /* Margin 2.1 ms of DMA (either stride): one chunk plus a <= 1 tick yield between two
         * polls must not lap the ring, or the modulo avail above silently loses 10.6 ms. */
        if (!dma_frozen && avail > snap_at) {
            /* Exact 6.0000 ms (dup2=0) / 3.0000 ms (dup2=1) 737,280 B overrun snap, marked like a seize */
            overruns++;
            if (gap_fill && fill_nom < (total_out_bytes >> 1)) {
                if (!fill_pending) fill_at_total = dma_total - avail;
                fill_pending += fill_nom >> dup2;
            }
            rd_off += 737280u;
            if (rd_off >= ring_len) rd_off -= ring_len;
            avail -= 737280u;
        }
        /* Gap filler: read the ring up to where the seize began, then emit the missing samples as markers */
        uint32_t fill_n = 0u;
        int      capped = 0;
        if (fill_pending) {
            const uint32_t until = fill_at_total - (dma_total - avail);   /* ring bytes left before the gap */
            if ((int32_t)until < (int32_t)(unit_samps << samp_shift)) {
                fill_n = fill_pending;
            } else if (until < avail) {
                avail  = until;
                capped = 1;
            }
        }
        uint32_t rem_out     = total_out_bytes - produced;
        uint32_t rem_samps   = decim2_bw ? (rem_out << 1)
                                         : (use_cp ? rem_out : ((rem_out >> 1) * 3u));
        uint32_t avail_samps = avail >> samp_shift;
        if (fill_n) {
            /* no ring read this pass */
#ifdef TARGET_G3_1400
        } else if (cp_inflight && !dma_frozen && !capped && avail_samps < 4096u && avail_samps < rem_samps) {
            /* dc_fit pipeline: the CP is busy, let the next job grow to >= half a slot instead of queueing
             * a small one (each CP job has a fixed cost, and the CP alone runs at ~87 % of real time) */
            if (XTASK_GET_TICK() - last_yield_tick >= 25u) {
                VTASK_DELAY(1);
                last_yield_tick = XTASK_GET_TICK();
            }
            continue;
#endif
        } else if (dma_frozen) {
            if (avail_samps < (decim2_bw ? 8u : (use_cp ? 4u : 12u))) break;
        } else if (!capped && avail_samps < 512u && avail_samps < rem_samps) {
            if (++stalls >= 512u) {
                uint32_t now_tk = XTASK_GET_TICK();
                if (!stalling) {
                    stalling = 1;
                    stall_t0 = now_tk;
                } else if ((uint32_t)(now_tk - stall_t0) > 150u) {
                    dma_frozen = 1; /* DMA stalled: zero-fill, then re-arm cold (not warm) */
                    break;
                }
                VTASK_DELAY(1);
                last_yield_tick = XTASK_GET_TICK();
            }
            continue;
        }
        stalls   = 0u;
        stalling = 0;
        uint32_t take = 0u;
        if (fill_n) {
#ifdef TARGET_G3_1400
            /* the fill may complete a slot: the CP job before it must be published first */
            if (!cp_pipe_flush(&cp_inflight, &cp_pub, &live_mean_abs)) { dma_frozen = 1; break; }
#endif
            if (fill_n > rem_out) fill_n = rem_out;
            if (fill_n > tx_target - tx_fill) fill_n = tx_target - tx_fill;
            fill_n &= ~3u;
            if (fill_n == 0u) { fill_pending = 0u; continue; }
        } else {
        take = avail_samps;
        if (take > rem_samps) take = rem_samps;
        uint32_t max_take = use_cp ? 8192u : 8184u;
        if (take > max_take) take = max_take;
        {
            uint32_t slot_rem_out = tx_target - tx_fill;
            uint32_t slot_rem_in  = decim2_bw ? (slot_rem_out << 1)
                                              : (use_cp ? slot_rem_out : ((slot_rem_out >> 1) * 3u));
            if (take > slot_rem_in) take = slot_rem_in;
        }
        uint32_t contig_samps = (ring_len - rd_off) >> samp_shift;
        if (take > contig_samps) take = contig_samps;
        if (decim2_bw)   take &= ~7u;
        else if (use_cp) take &= ~3u;
        else             take = (take / 12u) * 12u;
        if (take == 0u) { rd_off = 0u; continue; }
        }

        const uint32_t *chunk_src = (const uint32_t *)(uintptr_t)(ring_base + rd_off);
        if (g_tx_err) break;
        if (tx_fill == 0u) {
            /* tx_slot_seq, not g_tx_wr: a slot of the CP job in flight is written but not yet published */
            uint32_t tw = 0u;
            while ((tx_slot_seq - g_tx_rd) >= TX_RING_SLOTS) {
                if (tw == 0u && tx_full_waits < 7u) tx_full_waits++;
                if (g_tx_err || ++tw > 1500u) break;
                VTASK_DELAY(1);
            }
            if (g_tx_err || tw > 1500u) break;
        }
        uint32_t slot = tx_slot_seq & TX_RING_MASK;
        uint32_t *out_ptr32 = (uint32_t *)(g_fm_field + (slot * TX_SLOT_BYTES) + tx_fill);

        uint32_t n_out   = decim2_bw ? (take >> 1) : (use_cp ? take : ((take / 3u) << 1));
        if (fill_n) {
            for (uint32_t k = 0u; k < (fill_n >> 2); k++) out_ptr32[k] = FM_FILL_WORD;
            n_out = fill_n;
            fill_pending -= fill_n;
        } else
#ifdef TARGET_G3_1400
        if (use_cp) {
            uint32_t cpf = CP_FLG_CLICK_BLANK |
                           (dual_mrc ? CP_FLG_DUAL_MRC : 0u) |
                           (dup2 ? CP_FLG_DUP2 : 0u) |
                           (g_cp_need_reseed ? CP_FLG_SEED_DC : 0u);
            if (dc_fit) {
                /* DC per <= 512-sample segment from the circle fit (lane A cuts a segment at a DC step),
                 * fitted while the CP still demodulates the previous chunk */
                const uint32_t fit_c0 = DWT_CYCCNT_REG;
                const uint32_t ws = dup2 ? 4u : 2u, b_off = dup2 ? 3u : 1u;
                if (fm_ma_ab[0] == 0u) fm_ma_ab[0] = live_mean_abs;
                uint32_t ns = 0u, off = 0u;
                while (off < take && ns < CP_MAX_SEG) {
                    uint32_t len = take - off;
                    if (len > DCF_TAKE && ns < CP_MAX_SEG - 1u) len = DCF_TAKE;
                    uint32_t cut = 0u;
                    const uint32_t *s = chunk_src + off * ws;
                    const uint32_t da = dcf_update(s, ws, len, &dcf_a, &fm_dc_q10[0], &fm_dc_q10[1],
                                                   &fm_ma_ab[0], &cut);
                    if (cut) len = cut;
                    const uint32_t db = dual_mrc ? dcf_update(s + b_off, ws, len, &dcf_b, &fm_dc_q10[2],
                                                              &fm_dc_q10[3], &fm_ma_ab[1], NULL) : 0u;
                    stg[ns][0] = len;
                    stg[ns][1] = da;
                    stg[ns][2] = db;
                    ns++;
                    off += len;
                }
                const uint32_t fc = DWT_CYCCNT_REG - fit_c0;
                /* the previous job must be done before its control block is reused */
                if (!cp_pipe_flush(&cp_inflight, &cp_pub, &live_mean_abs)) { dma_frozen = 1; break; }
                for (uint32_t i = 0u; i < ns; i++) {
                    cpc->seg[i][0] = stg[i][0];
                    cpc->seg[i][1] = stg[i][1];
                    cpc->seg[i][2] = stg[i][2];
                }
                const uint32_t ma = fm_ma_ab[0], mb = dual_mrc ? fm_ma_ab[1] : 0u;
                cpc->seg_ma = ((ma > 0xffffu ? 0xffffu : ma) << 16) | (mb > 0xffffu ? 0xffffu : mb);
                cpc->n_seg  = ns;
                cpc->param0 = fc;   /* DIAG (readmem 611ff074 8): AP fit cycles, last job / stream max */
                if (fc > cpc->param1 || produced == 0u) cpc->param1 = fc;
                cp_inflight = cp_submit_job(decim2_bw ? CP_OP_DEMOD_7M_BW : CP_OP_DEMOD_15M,
                                            cpf, (uint32_t)(uintptr_t)chunk_src,
                                            (uint32_t)(uintptr_t)out_ptr32, take, 1u);
                if (!cp_inflight) { dma_frozen = 1; break; }
                g_cp_need_reseed = 0u;
            } else {
                uint32_t cp_ma = live_mean_abs;
                cpc->n_seg = 0u;   /* CP's own mean-based DC tracker, synchronous as before */
                if (!cp_exec_job(decim2_bw ? CP_OP_DEMOD_7M_BW : CP_OP_DEMOD_15M,
                                 cpf, (uint32_t)(uintptr_t)chunk_src,
                                 (uint32_t)(uintptr_t)out_ptr32, take, 1u, &cp_ma)) {
                    dma_frozen = 1;
                    break;
                }
                g_cp_need_reseed = 0u;
                live_mean_abs = cp_ma;
            }
        } else
#endif
        {
            uint32_t n_units = decim2_bw ? (take >> 2) : (take / 3u);
            if (dual_mrc) {
                burst_pack_fm_dual(chunk_src, out_ptr32, n_units,
                                   fm_state, fm_dc_q10, fm_ma_ab,
                                   &live_mean_abs, decim2_bw, dup2);
            } else {
                burst_pack_fm_i8_dc(chunk_src, out_ptr32, n_units,
                                    fm_state, &fm_dc_q10[0], &fm_dc_q10[1],
                                    &live_mean_abs, decim2_bw);
            }
        }
        rd_off += take << samp_shift;
        if (rd_off >= ring_len) rd_off -= ring_len;
        produced += n_out;
        tx_fill  += n_out;
        if (tx_fill >= tx_target) {
            g_tx_len[slot] = tx_fill;
            __asm__ volatile("dmb sy\n\t" ::: "memory");
            tx_slot_seq++;
#ifdef TARGET_G3_1400
            if (cp_inflight) cp_pub = tx_slot_seq;   /* published once the CP job is done */
            else
#endif
            g_tx_wr = tx_slot_seq;
            tx_fill = 0u;
            uint32_t rem_o = total_out_bytes - produced;
            tx_target = (rem_o >= tx_chunk_max) ? tx_chunk_max : rem_o;
        }
        /* Yield every 25 ticks WHATEVER the backlog. The AP soft watchdog (wdt 2500 ms,
         * "system client"/"hdvt client") runs in stock tasks below prio 0x1a; gating this
         * on a small backlog never fired in DUAL (never caught up), so they starved and
         * the die reset itself (reboot_reason 23 glb_rst_by_glb_sw). Costs <= 1 tick/25.
         * Don't stretch it: every 50 ticks (~1% for the stock tasks) reset the die again
         * within ~7 min of DUAL (tested 2026-12-10). */
        if (XTASK_GET_TICK() - last_yield_tick >= 25u) {
            VTASK_DELAY(1);
            last_yield_tick = XTASK_GET_TICK();
        }
    }

#ifdef TARGET_G3_1400
    /* the last CP job: its output must be in place before the tail / the next stream touches the slots */
    if (!cp_pipe_flush(&cp_inflight, &cp_pub, &live_mean_abs)) dma_frozen = 1;
#endif
    {   /* measured ring rate (bytes per 2^20 DWT cycles), 32-bit only: q = B / (C >> 8), then the fraction */
        const uint32_t c8 = flow_cyc >> 8;
        if (keep_dma_warm && c8 > 20000u) {   /* > ~9 ms of steady flow */
            const uint32_t q1 = flow_bytes / c8, r1 = flow_bytes % c8;
            const uint32_t meas = (q1 << 12) + ((r1 << 12) / c8);
            if (meas > (rate_nom_q20 >> 1) && meas < (rate_nom_q20 << 1))
                g_rate_q20[dup2] = (g_rate_q20[dup2] > (rate_nom_q20 >> 1) && g_rate_q20[dup2] < (rate_nom_q20 << 1))
                                   ? (g_rate_q20[dup2] - (g_rate_q20[dup2] >> 3) + (meas >> 3)) : meas;
            g_diag[7] = g_rate_q20[dup2];
        }
    }
    g_last_stream_overruns = overruns;
    if (!g_tx_err && (tx_fill > 0u || produced < total_out_bytes)) {
        if (tx_fill > 0u) {
            uint32_t slot = tx_slot_seq & TX_RING_MASK;
            g_tx_len[slot] = tx_fill;
            __asm__ volatile("dmb sy\n\t" ::: "memory");
            tx_slot_seq++;
            g_tx_wr = tx_slot_seq;
            tx_fill = 0u;
        }
        while (!g_tx_err && produced < total_out_bytes) {
            uint32_t tw = 0u;
            while ((g_tx_wr - g_tx_rd) >= TX_RING_SLOTS && !g_tx_err && tw < 1500u) {
                VTASK_DELAY(1); tw++;
            }
            if (g_tx_err || tw >= 1500u) break;
            uint32_t rem = total_out_bytes - produced;
            if (rem > tx_chunk_max) rem = tx_chunk_max;
            uint32_t slot = tx_slot_seq & TX_RING_MASK;
            uint32_t *zp = (uint32_t *)(g_fm_field + (slot * TX_SLOT_BYTES));
            for (uint32_t k = 0u; k < (rem >> 2); k++) zp[k] = 0u;
            g_tx_len[slot] = rem;
            __asm__ volatile("dmb sy\n\t" ::: "memory");
            tx_slot_seq++;
            g_tx_wr = tx_slot_seq;
            produced += rem;
        }
    }
    __asm__ volatile("dmb sy\n\t" ::: "memory");
    if (keep_dma_warm && !g_tx_err && !dma_frozen && produced == total_out_bytes) {
        g_warm_ctl       = warm_key;
        g_warm_rd_off    = rd_off;
        g_warm_wr        = prev_wr;
        g_warm_tk        = XTASK_GET_TICK();
        g_warm_dup2      = (uint8_t)dup2;
        for (uint32_t i = 0u; i < 5u; i++) g_warm_fm_state[i] = fm_state[i];
        for (uint32_t i = 0u; i < 4u; i++) g_warm_dc_q10[i]   = fm_dc_q10[i];
        g_warm_ma_ab[0]  = fm_ma_ab[0];
        g_warm_ma_ab[1]  = fm_ma_ab[1];
        {   /* filler state, rebased to the reader: the next epoch's dma_total counts from it */
            const uint32_t rdpos = dma_total - ((prev_wr >= rd_off) ? (prev_wr - rd_off)
                                                                    : (ring_len - rd_off + prev_wr));
            g_warm_gf[0] = fill_pending;
            g_warm_gf[1] = fill_at_total - rdpos;
            g_warm_gf[2] = (uint32_t)(off_env - (int32_t)rdpos);
            g_warm_gf[3] = (uint32_t)off_env_ok;
            g_warm_gf[4] = last_adv_c;
            g_warm_gf[5] = cyc0;
            g_warm_gf[6] = rate_q20;   /* rebase the next epoch's envelope with this epoch's rate (O07) */
        }
        g_warm_mean_abs  = (live_mean_abs == 0u) ? 1u :
                           ((live_mean_abs > 0xffffu) ? 0xffffu : live_mean_abs);
    } else {
        rxdfe_stop_dma(base);
        g_warm_ctl = 0u;
#ifdef TARGET_G3_1400
        if (use_cp) cp_idle_hint();
#endif
    }
    /* No drain here: waiting for the host to read the tail was DMA backlog at every epoch
     * start (~1 ms; DUAL has ~1% spare speed). The next header queues behind the tail and
     * send_rsp drains before any direct write. g_tx_dev stays set until the tail is sent. */
    g_last_stream_overruns = (((XTASK_GET_TICK() - t_field0) & 0xffu) << 24) |
                             (((max_avail >> 12) & 0x3ffu) << 6) | (overruns & 0x3fu);
    g_last_stream_tx_diag  = ((uint32_t)(dup2 ? 1u : 0u) << 9) | ((tx_full_waits & 7u) << 6);
}

/* Zero-copy continuous raw 16-bit I/Q DMA streamer (CMD_IQ_STREAM_RAW) */

#ifdef TARGET_G3_1400
static __attribute__((noinline)) void run_iq_stream_raw(void *dev, uint32_t total_out_bytes, uint32_t ant_mask,
                              uint32_t bw_code, uint32_t tap_sel)
{
    if (total_out_bytes == 0u) total_out_bytes = 0x00090000u;
    ant_mask &= 0x0fu;
    if (ant_mask == 0u) ant_mask = 0x04u;
    uint32_t tap = (tap_sel == 2u) ? 0u : 1u;
    uint32_t n_chains = popcount4(ant_mask);
    uint32_t sample_bytes = n_chains * 4u;
    int c1 = (n_chains == 1u), c2 = (ant_mask == 0x0cu);
    uint32_t max_dma = IQ_DUMP_MAX - 32768u;
    uint32_t dma_need = (c1 || c2) ? (total_out_bytes * 2u) : total_out_bytes;
    if (dma_need > max_dma) {
        total_out_bytes = (c1 || c2) ? (max_dma >> 1) : max_dma;
        dma_need = (c1 || c2) ? (total_out_bytes * 2u) : total_out_bytes;
    }
    total_out_bytes = (total_out_bytes / sample_bytes) * sample_bytes;
    if (total_out_bytes == 0u) { send_rsp(dev, CMD_IQ_STREAM_RAW, 0xe0000004u, NULL, 0u); return; }
    if (bw_code == 4u || bw_code == 5u) (void)set_bw_code(bw_code);
    wait_g3_rx_active(1500u);
    uint32_t st = 0u;
    (void)run_iq_capture(tap ? 0x00103100u : 0x00123100u, dma_need, ant_mask, 0xffffu, 250u, &st);
    if (send_rsp(dev, CMD_IQ_STREAM_RAW, XTASK_GET_TICK(), NULL, total_out_bytes) < 0) return;
    uint32_t rd_off = 0u, out_sent = 0u;
    while (out_sent < total_out_bytes) {
        uint32_t rem = total_out_bytes - out_sent;
        uint32_t chunk = rem < sizeof(g_stream_buf) ? rem : (uint32_t)sizeof(g_stream_buf);
        if (c1) {
            chunk &= ~3u;
            uint32_t *dst = (uint32_t *)g_stream_buf;
            for (uint32_t k = 0u; k < (chunk >> 2); k++, rd_off += 8u)
                dst[k] = *(const volatile uint32_t *)(uintptr_t)(IQ_DUMP_DST + rd_off);
            if (usb_send_all(dev, g_stream_buf, chunk) < 0) break;
        } else if (c2) {
            chunk &= ~7u;
            uint32_t *dst = (uint32_t *)g_stream_buf;
            for (uint32_t k = 0u; k < (chunk >> 3); k++, rd_off += 16u) {
                const volatile uint32_t *s = (const volatile uint32_t *)(uintptr_t)(IQ_DUMP_DST + rd_off);
                dst[2u * k] = s[0]; dst[2u * k + 1u] = s[3];
            }
            if (usb_send_all(dev, g_stream_buf, chunk) < 0) break;
        } else {
            if (usb_send_all(dev, (const uint8_t *)(uintptr_t)(IQ_DUMP_DST + rd_off), chunk) < 0) break;
            rd_off += chunk;
        }
        out_sent += chunk;
    }
}
#else
static __attribute__((noinline)) void run_iq_stream_raw(void *dev, uint32_t total_out_bytes, uint32_t ant_mask,
                              uint32_t bw_code, uint32_t tap_sel)
{
    stop_warm_dma_if_active();
    uint32_t base = get_live_dump_base();
    if (total_out_bytes == 0u) total_out_bytes = 0x00090000u; /* 576 KiB clean Mode A snapshot default */
    ant_mask &= 0x0fu;                                        /* RXDFE0..RXDFE3 only */
    if (ant_mask == 0u)        ant_mask        = 0x04u;       /* ANT2 single-ant default */
    uint32_t tap = (tap_sel == 2u) ? 0u : 1u;

    const uint32_t n_chains     = popcount4(ant_mask);
    const uint32_t sample_bytes = n_chains * 4u;              /* 4/8/12/16 B per clean output sample set */
#ifndef TARGET_G3_1400
    const uint32_t align_bytes  = (n_chains == 3u) ? 192u : 64u;
#endif
    total_out_bytes = (total_out_bytes / sample_bytes) * sample_bytes;
    if (total_out_bytes == 0u) {
        send_rsp(dev, CMD_IQ_STREAM_RAW, 0xe0000004u, NULL, 0u);
        return;
    }

#ifdef TARGET_G3_1400
    if (bw_code == 4u || bw_code == 5u) (void)set_bw_code(bw_code);
    wait_g3_rx_active(1500u);
#else
    if (bw_code >= 1u && bw_code <= 6u) (void)set_bw_code(bw_code);
#endif

    const uint32_t ring_base = IQ_DUMP_DST;
    uint32_t ring_len = (IQ_DUMP_MAX < 0x00180000u) ? IQ_DUMP_MAX : 0x00180000u;
    if (n_chains == 3u) ring_len = (ring_len / 192u) * 192u;

    /* Hardware-verified 64-bit DMA beat format:
     *  - 1-ant (0x04 or 0x08): 8 B/sample = [ACTIVE_IQ, 0x00000000] -> 2x compaction to 4 B/sample
     *  - 2-ant (0x0c):        16 B/sample = [A2[k], A3[k-1], A2[k], A3[k]] -> 2x compaction to [A2[k], A3[k]]
     */
    const int compact_1ant = (n_chains == 1u) ? 1 : 0;
    const int compact_2ant = (ant_mask == 0x0cu) ? 1 : 0;
    const uint32_t hw_stride = compact_2ant ? 16u : (compact_1ant ? 8u : sample_bytes);
    uint32_t dma_bytes_needed = (compact_1ant || compact_2ant) ? (total_out_bytes * 2u) : total_out_bytes;
    const uint32_t snap_limit = ring_len - 32768u;           /* 32 KiB headroom before wrap */
#ifdef TARGET_G3_1400
    if (dma_bytes_needed > snap_limit) {
        total_out_bytes = (compact_1ant || compact_2ant) ? (snap_limit >> 1) : snap_limit;
        total_out_bytes = (total_out_bytes / sample_bytes) * sample_bytes;
        dma_bytes_needed = (compact_1ant || compact_2ant) ? (total_out_bytes * 2u) : total_out_bytes;
    }
#endif

    const uint32_t expected_ctl = 1u | (tap << 8) | (ant_mask << 16);
    uint32_t start_wr = 0u;
    if (!rxdfe_arm_dma_wait(base, ring_base, ring_len,
                            tap ? 0x00103100u : 0x00123100u,
                            expected_ctl, ring_len, &start_wr)) {
        send_rsp(dev, CMD_IQ_STREAM_RAW, 0xe0000005u, NULL, 0u);
        goto stop_raw;
    }

    uint32_t t0 = XTASK_GET_TICK();
    if (send_rsp(dev, CMD_IQ_STREAM_RAW, t0, NULL, total_out_bytes) < 0) goto stop_raw;

    /* ---- Mode A: drop-free snapshot (capture-then-drain) when dma_bytes_needed fits the ring ---- */
#ifdef TARGET_G3_1400
    if (1) {
#else
    if (dma_bytes_needed <= snap_limit) {
#endif
        uint32_t prev_off = start_wr - ring_base;
        uint32_t filled   = 0u;
        uint32_t stalls   = 0u;
        while (filled < dma_bytes_needed) {
            if (REG32(L1C_RXDFE_DUMP_CTL + 0x00u) != expected_ctl)
                REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;      /* re-assert if a bg task clobbered it */
            uint32_t wr = REG32(base + 0x5cu);
            if (wr < ring_base || wr >= ring_base + ring_len) {
                VTASK_DELAY(1);
                if (++stalls > 500u) break;
                continue;
            }
            uint32_t cur_off = wr - ring_base;
            uint32_t delta = (cur_off >= prev_off) ? (cur_off - prev_off)
                                                   : (ring_len - prev_off + cur_off);
            prev_off = cur_off;
            if (delta == 0u) { VTASK_DELAY(1); if (++stalls > 500u) break; continue; }
            stalls = 0u;
            filled += delta;
        }
        /* Stop DMA BEFORE draining so USB reads completely frozen memory. */
        rxdfe_stop_dma(base);
        VTASK_DELAY(1);

        /* Drain the exact newest contiguous dma_bytes_needed ending at end_off. */
        uint32_t end_wr  = REG32(base + 0x5cu);
        uint32_t end_off = (end_wr >= ring_base && end_wr < ring_base + ring_len)
                               ? (end_wr - ring_base) : prev_off;
        end_off = (end_off / hw_stride) * hw_stride;
        uint32_t rd_off = (end_off + ring_len - dma_bytes_needed) % ring_len;
        dcache_invalidate_ring(ring_base, ring_len, rd_off, dma_bytes_needed);
        uint32_t out_sent = 0u;

        while (out_sent < total_out_bytes) {
            uint32_t rem   = total_out_bytes - out_sent;
            uint32_t chunk = rem < sizeof(g_stream_buf) ? rem : (uint32_t)sizeof(g_stream_buf);
            if (compact_1ant) {
                chunk &= ~3u;
                uint32_t nwords = chunk >> 2;
                uint32_t *dst = (uint32_t *)g_stream_buf;
                for (uint32_t k = 0u; k < nwords; k++) {
                    dst[k] = *(const volatile uint32_t *)(uintptr_t)(ring_base + rd_off);
                    rd_off += 8u;
                    if (rd_off >= ring_len) rd_off -= ring_len;
                }
                if (usb_send_all(dev, g_stream_buf, chunk) < 0) break;
            } else if (compact_2ant) {
                chunk &= ~7u;
                uint32_t npairs = chunk >> 3;
                uint32_t *dst = (uint32_t *)g_stream_buf;
                for (uint32_t k = 0u; k < npairs; k++) {
                    const volatile uint32_t *src = (const volatile uint32_t *)(uintptr_t)(ring_base + rd_off);
                    dst[2u * k]      = src[2]; /* A2[k] */
                    dst[2u * k + 1u] = src[3]; /* A3[k] */
                    rd_off += 16u;
                    if (rd_off >= ring_len) rd_off -= ring_len;
                }
                if (usb_send_all(dev, g_stream_buf, chunk) < 0) break;
            } else {
                uint32_t contig = ring_len - rd_off;
                if (chunk > contig) chunk = contig;
                dcache_invalidate_range(ring_base + rd_off, chunk);
                if (usb_send_all(dev, (const uint8_t *)(uintptr_t)(ring_base + rd_off), chunk) < 0) break;
                rd_off += chunk;
                if (rd_off >= ring_len) rd_off = 0u;
            }
            out_sent += chunk;
        }
        goto stop_raw;
    }

    /* ---- Mode B: continuous zero-copy ring-follower for captures larger than the ring ---- */
#ifndef TARGET_G3_1400
    {
        uint32_t rd_off = ((start_wr - ring_base) / align_bytes) * align_bytes;
        uint32_t out_sent = 0u, stalls = 0u;
        uint32_t prev_wr_off = rd_off;
        const uint32_t hi_water   = (ring_len * 3u) / 4u;
        const uint32_t resync_lag = ((ring_len / 4u) / align_bytes) * align_bytes;
        while (out_sent < total_out_bytes) {
            if (REG32(L1C_RXDFE_DUMP_CTL + 0x00u) != expected_ctl)
                REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;
            uint32_t wr = REG32(base + 0x5cu);
            if (wr < ring_base || wr >= ring_base + ring_len) {
                VTASK_DELAY(1);
                if (++stalls > 500u) break;
                continue;
            }
            uint32_t wr_off = ((wr - ring_base) / align_bytes) * align_bytes;
            uint32_t avail  = (wr_off >= rd_off) ? (wr_off - rd_off) : (ring_len - rd_off + wr_off);
            if (avail > hi_water) {                          /* overrun: skip ahead cleanly */
                rd_off = (wr_off + ring_len - resync_lag) % ring_len;
                rd_off = (rd_off / align_bytes) * align_bytes;
                avail  = resync_lag;
            }
            uint32_t rem  = total_out_bytes - out_sent;
            uint32_t need = rem < 65536u ? rem : 65536u;     /* 64 KiB bursts matching USB3 URB size */
            if (avail < need) {
                if (wr_off == prev_wr_off) {                 /* genuine stall */
                    VTASK_DELAY(1);
                    if (++stalls > 500u) break;
                } else {                                     /* DMA actively filling */
                    prev_wr_off = wr_off; stalls = 0u;
                    if (avail < (need / 2u)) VTASK_DELAY(1);
                }
                continue;
            }
            prev_wr_off = wr_off; stalls = 0u;
            uint32_t contig = ring_len - rd_off;
            uint32_t chunk  = need < contig ? need : contig;
            chunk = (chunk / hw_stride) * hw_stride;
            if (chunk == 0u) { rd_off = 0u; continue; }
            dcache_invalidate_range(ring_base + rd_off, chunk);
            if (usb_send_all(dev, (const uint8_t *)(uintptr_t)(ring_base + rd_off), chunk) < 0) break;
            rd_off += chunk;
            if (rd_off >= ring_len) rd_off = 0u;
            out_sent += chunk;
        }
    }
#endif

stop_raw:
    rxdfe_stop_dma(base);
}
#endif

static int usb_send_all(void *dev, const uint8_t *src, uint32_t len)
{
    uint32_t sent = 0;
    uint32_t retries = 0;
    while (sent < len) {
        uint32_t chunk = len - sent;
        if (chunk > 65536u) chunk = 65536u;
        int n = DEV_WRITE(dev, 0, src + sent, chunk);
        if (n > 0) {
            sent += (uint32_t)n;
            retries = 0;
        } else {
            if (++retries > 500u) return -1;
            VTASK_DELAY(1);
        }
    }
    return (int)sent;
}

static int send_rsp(void *dev, uint32_t cmd, uint32_t status,
                    const void *payload, uint32_t len)
{
    struct odji_rsp hdr;
    /* FM epochs end without draining their TX slots (the next header queues behind them):
     * finish them before writing directly, so the byte order on the wire stays the same. */
    for (uint32_t dw = 0u; g_tx_rd != g_tx_wr && dw < 2000u; dw++) VTASK_DELAY(1);
    hdr.magic  = ODJI_MAGIC;
    hdr.cmd    = cmd;
    hdr.status = status;
    hdr.len    = len;
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) return -1;
    if (len > 0 && payload != NULL) {
        return usb_send_all(dev, (const uint8_t *)payload, len);
    }
    return 0;
}

/* Trigger Hardware I/Q Dump Engine (via live base *(0x71201ddc)) + L1C RXDFE_DUMP_CTRL
 * (0x71202e64) into SHARERAM 0x731d8000.
 *
 * Live-verified on DJI Goggles N3 (01.00.0900):
 *  - RXDFE post-filter (30.72 MSPS/ant, DC-removed): cfg = 0x00103100, tap = 1
 *  - RXDFE raw ADC     (61.44 MSPS/ant):             cfg = 0x00123100, tap = 0
 *  - ant_mask (a2): 0x0c = ANT2+ANT3 (2x2 MIMO, 245,760 B/ms @ tap=1),
 *                   0x04 = ANT2 only (122,880 B/ms @ tap=1),
 *                   0x08 = ANT3 only (122,880 B/ms @ tap=1)
 *  - sf_count (a3): subframe count to capture (0 = auto from len, 0xffff = continuous)
 */
static uint32_t run_iq_capture(uint32_t cfg, uint32_t len, uint32_t ant_mask, uint32_t sf_count,
                               uint32_t timeout_ms, uint32_t *out_st)
{
    stop_warm_dma_if_active();
    uint32_t base = get_live_dump_base();
    if (cfg == 0u)      cfg      = 0x00103100u; /* RXDFE post-filter (30.72 MSPS, DC-removed) */
    if (len == 0u)      len      = 0x00078000u; /* 491,520 B = 2 ms x 2 antennas @ 30.72 MSPS */
    if (len > IQ_DUMP_MAX) len   = IQ_DUMP_MAX;
    if (ant_mask == 0u) ant_mask = 0x0cu;       /* ANT2 + ANT3 (N3 active 2x2 MIMO chains) */
    if (sf_count == 0u) sf_count = 0xffffu;
    if (timeout_ms == 0u) timeout_ms = 250u;

    uint32_t tap = ((cfg & 0x00020000u) == 0u) ? 1u : 0u; /* bit17=0 -> post-filter, bit17=1 -> raw ADC */
    uint32_t expected_ctl = 1u | (tap << 8) | ((ant_mask & 0xffu) << 16);
    uint32_t old_wr = rxdfe_arm_dma_nowait(base, IQ_DUMP_DST, len, cfg, sf_count, expected_ctl);

    /* 4. Wait until hardware DMA fills full len (wrap or end) or sf_count completes & settles */
    uint32_t st = 0u;
    uint32_t prev_st = 0u;
    uint32_t wrapped = 0u;
    uint32_t settle = 0u;
    int started = 0;
    for (uint32_t t = 0; t < timeout_ms; t++) {
        st = REG32(base + 0x5cu);
        uint32_t done_sf = (REG32(L1C_RXDFE_DUMP_CTL + 0x10u) >> 16) & 0xffffu;
        if (!started) {
            if (st >= IQ_DUMP_DST && st < IQ_DUMP_DST + len && (st != old_wr || done_sf > 0u)) {
                started = 1;
                prev_st = st;
            }
            VTASK_DELAY(1);
            continue;
        }
        if (st >= IQ_DUMP_DST) {
            if (prev_st > st) {
                wrapped = 1u;
                break;
            }
            if (st >= IQ_DUMP_DST + len) break;
            if (sf_count != 0xffffu) {
                if (done_sf >= sf_count && st > IQ_DUMP_DST) {
                    if (st == prev_st) {
                        if (++settle >= 3u) break;
                    } else {
                        settle = 0u;
                    }
                }
            }
            prev_st = st;
        }
        VTASK_DELAY(1);
    }

    /* 5. Clean freeze so SHARERAM snapshot is 100% coherent during USB3 readout */
    rxdfe_stop_dma(base);
    VTASK_DELAY(1);
    if (started) st = REG32(base + 0x5cu);
    dcache_invalidate_range(IQ_DUMP_DST, len);

    if (out_st) *out_st = wrapped ? (st | 1u) : st;
    return len;
}

static void odji_sdr_task(void *arg)
{
    (void)arg;
    VTASK_DELAY(1500);
    AP_LOG(4, "[ODJI-AP] tick=%u\r\n", XTASK_GET_TICK());

    void *dev = NULL;
    for (int i = 0; i < 50 && !dev; i++) {
        dev = DEV_FIND_NAME("usb0bulk10");
        if (!dev) VTASK_DELAY(200);
    }
    if (!dev) {
        AP_LOG(4, "[ODJI-AP] no dev\r\n");
        for (;;) VTASK_DELAY(1000);
    }

    uint32_t dev_id = *(uint32_t *)((uint8_t *)dev + 12);
    void *opened = DEV_OPEN_ID(dev_id, 3u);
    if (!opened) {
        AP_LOG(4, "[ODJI-AP] open err 0x%x\r\n", dev_id);
        for (;;) VTASK_DELAY(1000);
    }
    AP_LOG(4, "[ODJI-AP] ok %p 0x%x 0x%x\r\n",
           opened, dev_id, get_live_dump_base());

    for (;;) {
        int n = DEV_READ(opened, 0, g_rx_buf, sizeof(g_rx_buf));
        if (n < 0) {
            VTASK_DELAY(20);
            continue;
        }
        if (n < (int)sizeof(struct odji_req)) {
            continue;
        }

        const struct odji_req *req = (const struct odji_req *)g_rx_buf;
        if (req->magic != ODJI_MAGIC) {
            continue;
        }

        switch (req->cmd) {
        case CMD_PING: {
            uint32_t base = get_live_dump_base();
            uint32_t info[8];
            info[0] = XTASK_GET_TICK();
            info[1] = REG32(base + 0x00u);
            info[2] = REG32(base + 0x24u);
            info[3] = REG32(base + 0x2cu);
            info[4] = REG32(0x52040000u);
            info[5] = REG32(0x5200c000u);
            info[6] = base;
            info[7] = g_last_stream_overruns; /* live DMA ring overrun counter from last FM stream */
            send_rsp(opened, CMD_PING, 0u, info, sizeof(info));
            break;
        }
        case CMD_R32: {
            uint32_t addr  = req->a0 & ~3u;
            uint32_t count = req->a1;
            if (count == 0u) count = 1u;
            if (count > 512u) count = 512u;
            for (uint32_t i = 0; i < count; i++) {
                g_mmio_buf[i] = REG32(addr + i * 4u);
            }
            send_rsp(opened, CMD_R32, 0u, g_mmio_buf, count * 4u);
            break;
        }
        case CMD_W32: {
            uint32_t addr = req->a0 & ~3u;
            if (is_write_forbidden(addr)) {
                uint32_t err = 0xe0000001u;
                send_rsp(opened, CMD_W32, 0xe0000001u, &err, 4u);
                break;
            }
            REG32(addr) = req->a1;
            uint32_t rb = REG32(addr);
            send_rsp(opened, CMD_W32, 0u, &rb, 4u);
            break;
        }
        case CMD_READ_MEM: {
            uint32_t addr = req->a0;
            uint32_t len  = req->a1;
            if (len > IQ_DUMP_MAX) len = IQ_DUMP_MAX;
            send_rsp(opened, CMD_READ_MEM, 0u, (const void *)(uintptr_t)addr, len);
            break;
        }
        case CMD_IQ_CAPTURE: {
            uint32_t st = 0u;
            uint32_t cap_len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 500u, &st);
            send_rsp(opened, CMD_IQ_CAPTURE, st, (const void *)(uintptr_t)IQ_DUMP_DST, cap_len);
            break;
        }
        case CMD_BENCH_TX: {
            /* Stream a0 total bytes in <=1 MiB chunks strictly inside IQ_DUMP_DST..+IQ_DUMP_MAX (adv25 F4) */
            uint32_t total = req->a0 ? req->a0 : 0x00400000u;
            uint32_t src   = req->a1 ? req->a1 : IQ_DUMP_DST;
            uint32_t t0 = XTASK_GET_TICK();
            (void)send_rsp(opened, CMD_BENCH_TX, t0, NULL, total);
            uint32_t rem = total;
            while (rem > 0u) {
                uint32_t blk = rem > 0x00100000u ? 0x00100000u : rem;
                if (usb_send_all(opened, (const uint8_t *)(uintptr_t)src, blk) < 0) break;
                rem -= blk;
            }
            break;
        }
        case CMD_IQ_ARM_ONLY: {
            uint32_t st = 0u;
            uint32_t base = get_live_dump_base();
            uint32_t cap_len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 250u, &st);
            uint32_t res[8];
            res[0] = st;
            res[1] = cap_len;
            res[2] = REG32(base + 0x5cu);
            res[3] = REG32(base + 0x24u);
            res[4] = REG32(IQ_DUMP_DST + 0u);
            res[5] = REG32(IQ_DUMP_DST + 4u);
            res[6] = REG32(IQ_DUMP_DST + 8u);
            res[7] = REG32(IQ_DUMP_DST + 12u);
            send_rsp(opened, CMD_IQ_ARM_ONLY, st, res, sizeof(res));
            break;
        }
        case CMD_W32_BATCH: {
            uint32_t pairs = req->a0;
            if (pairs > 64u) pairs = 64u;
            const uint32_t *kv = (const uint32_t *)(g_rx_buf + sizeof(struct odji_req));
            uint32_t ok = 0u;
            for (uint32_t i = 0; i < pairs; i++) {
                uint32_t a = kv[i * 2u] & ~3u;
                if (is_write_forbidden(a)) continue;
                REG32(a) = kv[i * 2u + 1u];
                ok++;
            }
            send_rsp(opened, CMD_W32_BATCH, ok, NULL, 0u);
            break;
        }
        case CMD_TUNE_5G: {
            uint32_t nf = req->a0 & 0xffffu;
            if (!is_valid_n3_5g_nf(nf)) {
                uint32_t err = 0xe0000002u;
                send_rsp(opened, CMD_TUNE_5G, err, &err, 4u);
                break;
            }
            uint32_t ms = 0u;
            uint32_t cur = tune_5g_sync(nf, &ms);
            uint32_t res[2] = { cur, ms };
            send_rsp(opened, CMD_TUNE_5G, (cur == nf) ? 0u : 0xe0000003u, res, sizeof(res));
            break;
        }
        case CMD_SET_BW: {
            uint32_t bw = req->a0 & 0xffffu;
            if (bw != 4u && bw != 5u) {
                uint32_t err = 0xe0000004u;
                send_rsp(opened, CMD_SET_BW, err, &err, 4u);
                break;
            }
            uint32_t rb = set_bw_code(bw);
            send_rsp(opened, CMD_SET_BW, 0u, &rb, 4u);
            break;
        }
        case CMD_SCAN_CH: {
            /* Dual-purpose fast on-die RF probe:
             *  - a0 != 0: channel scan -> tune nf=a0, capture 0x0c (ANT2+ANT3), return [cur,lock,nsamp,st,rms2,pk2,rms3,pk3]
             *  - a0 == 0: 4 ms 4-antenna fast diversity probe on CURRENT channel (ZERO retune!):
             *             captures 0x0c (ANT2+ANT3) & 0x03 (RX0+RX1) for ~1.5 ms each and returns
             *             [rms_a2, cm_a2, rms_a3, cm_a3, rms_r0, cm_r0, rms_r1, cm_r1] where cm = FM constant-modulus score! */
            uint32_t nf = req->a0 & 0xffffu;
            uint32_t cap_len = req->a1 ? req->a1 : (nf ? 0x0003c000u : 0x00028000u);
            if (cap_len > 0x000f0000u) cap_len = 0x000f0000u;
            uint32_t res[8];
            for (uint32_t i = 0u; i < 8u; i++) res[i] = 0u;
            uint32_t cur = nf, lock_ms = 0u;
            if (nf != 0u) {
                if (!is_valid_n3_5g_nf(nf)) {
                    uint32_t err = 0xe0000002u;
                    send_rsp(opened, CMD_SCAN_CH, err, &err, 4u);
                    break;
                }
                cur = tune_5g_sync(nf, &lock_ms);
                wait_g3_rx_active(1500u);
            } else {
                stop_warm_dma_if_active();
            }
            const uint32_t masks[2] = { 0x0cu, 0x03u };
#ifdef TARGET_G3_1400
            const uint32_t npairs = (nf == 0u) ? 2u : 1u;
#else
            const uint32_t npairs = 1u;
#endif
            for (uint32_t pi = 0u; pi < npairs; pi++) {
                uint32_t st = 0u;
                run_iq_capture(0x00103100u, cap_len, masks[pi], 2u, 40u, &st);
                uint32_t valid = (st > IQ_DUMP_DST && (st & 1u) == 0u) ? ((st - IQ_DUMP_DST) & ~15u) : (cap_len & ~15u);
                if (valid > cap_len) valid = cap_len & ~15u;
                uint32_t nsamp = valid >> 4;
                if (nsamp > (nf ? 16384u : 8192u)) nsamp = nf ? 16384u : 8192u;
                if (nf != 0u) {
                    res[0] = cur; res[1] = lock_ms; res[2] = nsamp; res[3] = st;
                }
                const volatile uint32_t *p = (const volatile uint32_t *)(uintptr_t)IQ_DUMP_DST;
                for (uint32_t c = 0u; c < 2u; c++) {
                    int32_t si = 0, sq = 0;
                    for (uint32_t k = 0u; k < nsamp; k++) {
                        uint32_t w = p[4u * k + 2u + c];
                        si += (int16_t)(w & 0xffffu);
                        sq += (int16_t)(w >> 16);
                    }
                    int32_t mi = nsamp ? (si / (int32_t)nsamp) : 0;
                    int32_t mq = nsamp ? (sq / (int32_t)nsamp) : 0;
                    uint32_t acc = 0u, pk = 0u, env = 0u;
                    for (uint32_t k = 0u; k < nsamp; k++) {
                        uint32_t w = p[4u * k + 2u + c];
                        int32_t di = (int16_t)(w & 0xffffu) - mi;
                        int32_t dq = (int16_t)(w >> 16) - mq;
                        uint32_t e = (uint32_t)(di * di + dq * dq);
                        acc += (e + 8u) >> 4;
                        if (e > pk) pk = e;
                        if (nf == 0u) {
                            env += (uint32_t)(di < 0 ? -di : di) + (uint32_t)(dq < 0 ? -dq : dq);
                        }
                    }
                    uint32_t m = nsamp ? ((acc / nsamp) * 10000u + ((acc % nsamp) * 10000u) / nsamp) : 0u;
                    uint32_t rms = 4u * isqrt32(m);
                    if (nf == 0u) {
                        uint32_t ma = nsamp ? (env / nsamp) : 0u;
                        uint32_t cm = (rms >= 100u) ? ((ma * 100000u) / (rms + 1u)) : 0u;
                        res[pi * 4u + c * 2u + 0u] = rms;
                        res[pi * 4u + c * 2u + 1u] = cm;
                    } else {
                        res[4u + c * 2u + 0u] = rms;
                        res[4u + c * 2u + 1u] = isqrt32(pk);
                    }
                }
            }
            send_rsp(opened, CMD_SCAN_CH, (nf == 0u || cur == nf) ? 0u : 0xe0000003u, res, sizeof(res));
            break;
        }
        case CMD_IQ_STREAM_I8: {
            run_iq_stream_i8(opened, req->a0, req->a1, req->a2, req->a3);
            break;
        }
        case CMD_IQ_STREAM_RAW: {
            run_iq_stream_raw(opened, req->a0, req->a1, req->a2, req->a3);
            break;
        }
        case CMD_RESTORE_DIGITAL: {
            restore_digital_stock();
            uint32_t ok = REG32(L1C_SCAN_BW);
            send_rsp(opened, CMD_RESTORE_DIGITAL, 0u, &ok, 4u);
            break;
        }
        case CMD_IQ_FIELD_FM: {
            run_iq_field_fm(opened, req->a0, req->a1, req->a2, req->a3);
            break;
        }
        case CMD_SET_RX_GAIN: {
#ifdef TARGET_G3_1400
            uint32_t res[4];
            res[0] = 0u; res[1] = 0u; res[2] = 0u; res[3] = 0u;
            uint32_t st = g3_set_rx_gain(req->a0, req->a1, res);
            g_warm_mean_abs = 0u; /* warm DC/envelope are for the old gain: reseed next epoch */
            g_cp_need_reseed = 1u;
            send_rsp(opened, CMD_SET_RX_GAIN, st, res, sizeof(res));
#else
            uint32_t res[4];
            res[0] = 0x7cu; res[1] = 0x16u; res[2] = 0u; res[3] = 0u;
            send_rsp(opened, CMD_SET_RX_GAIN, 0u, res, sizeof(res));
#endif
            break;
        }
        default:
            send_rsp(opened, req->cmd, 0xdead0001u, NULL, 0u);
            break;
        }
    }
}

static __attribute__((noinline)) int spawn_task(
    void **handle, const char *name, uint32_t stack_size, uint32_t prio, void (*entry)(void *))
{
    struct kal_task_attr attr;
    attr.name       = name;
    attr.stack_buf  = NULL;
    attr.stack_size = stack_size;
    attr.priority   = prio;
    attr.flags      = 0u;
    attr.entry      = entry;
    attr.arg        = NULL;
    attr.rsv[0]     = 0u;
    attr.rsv[1]     = 0u;
    attr.rsv[2]     = 0u;
    return KAL_TASK_CREATE(handle, &attr);
}

__attribute__((section(".text.entry")))
int odji_omc_hook(void)
{
    /* Map SHARERAM 0x73000000..0x733fffff RW via unused MPU region R12 */
    map_shareram_mpu_r12();

    /* Zero .bss in already-RW former LK SRAM (0x61180000, MPU R4) */
    extern uint32_t __bss_start, __bss_end;
    for (uint32_t *p = &__bss_start; p < &__bss_end; p++) {
        *p = 0u;
    }

    int ret = STOCK_OMC_INIT();
    int rc  = spawn_task(&g_task_handle, "odji_sdr", 0x1000u, 0x1au, odji_sdr_task);
    (void)spawn_task(&g_tx_task_handle, "odji_tx", 0x0800u, 0x1bu, odji_usb_tx_task);

    AP_LOG(4, "[ODJI-AP] hook %d %d %p %p\r\n",
           ret, rc, g_task_handle, g_tx_task_handle);
    return ret;
}
