/*
 * s2_cp_offload.h — Lock-free shared ABI between Sparrow2 AP (bank 0x00) and
 * Sparrow2 CP (bank 0x20, 624 MHz Cortex-M7 r1p2 with L1 I/D-Cache + FPU).
 *
 * Memory layout (verified live on Goggles 3 e3t_zv902 fw 01.00.1600):
 *   - CP ITCM hook load: 0x0006e500 (global LK addr 0x7006e500, 6,912 B free past cp.bin end @ 0x6e490)
 *   - CP Idle redirect : 0x00004118 (global LK addr 0x70004118: 0xe7fdbf30 -> 0xb9f2f06a = b.w 0x6e500)
 *   - I/Q DMA ring     : 0x73280000..0x733b4fff (0x00135000 B, L1 D-Cached on-demand via CP MPU R10 SRD=0x83)
 *   - CP private BSS   : 0x611fe000..0x611fefff (4 KiB cached WT on CP R12, zero SHARERAM writes!)
 *   - Control block    : 0x611ff000 (4 KiB Non-Cacheable on AP R4 & CP R13 -> zero stale cache!)
 */
#ifndef S2_CP_OFFLOAD_H
#define S2_CP_OFFLOAD_H

#include <stdint.h>
#include <stddef.h>

#define CP_HOOK_LOAD_LOCAL  0x0006e500u
#define CP_HOOK_LOAD_GLOBAL 0x7006e500u
#define CP_IDLE_PATCH_LOCAL 0x00004118u
#define CP_IDLE_PATCH_GLOB  0x70004118u
#define CP_IDLE_ORIG_WORD   0xe7fdbf30u   /* wfi; b.n .-2 */
#define CP_IDLE_BRANCH_WORD 0xb9f2f06au   /* b.w 0x6e500  */

#define CP_CTRL_ADDR        0x611ff000u
#define CP_CTRL_MAGIC       0x31485043u   /* 'CPH1' — AP armed control block */
#define CP_READY_MAGIC      0x59445243u   /* 'CRDY' — CP hook booted & ready */

/* CP job opcodes */
#define CP_OP_NOP           0u
#define CP_OP_BENCH         1u  /* Silicon cycle benchmark */
#define CP_OP_DEMOD_15M     2u  /* Full 15.36 MSPS [1,1]/2 IF + 360-MRC + 42.3dB LUT + Click Blank */
#define CP_OP_DEMOD_7M_BW   3u  /* 7.68 MSPS 2:1 anti-aliased B/W 360-MRC + Click Blank            */
#define CP_OP_RESET_STATE   4u  /* Reset CP continuous discriminator / IF / DC state               */

/* Job flags (bitmask) */
#define CP_FLG_DUAL_MRC     (1u << 0)  /* 2-antenna instantaneous 360-deg coherent MRC (ANT2+ANT3) */
#define CP_FLG_DUP2         (1u << 1)  /* 16 B/sample duplicated 2-ant DMA stride                  */
#define CP_FLG_IF_FILTER    (1u << 2)  /* Complex IF pre-filter active (always-on in 15.36M!)      */
#define CP_FLG_BB_LPF       (1u << 3)  /* Reserved                                                 */
#define CP_FLG_CLICK_BLANK  (1u << 4)  /* Envelope-gated FM click blanker                          */
#define CP_FLG_GAIN_2X      (1u << 5)  /* Reserved                                                 */
#define CP_FLG_SEED_DC      (1u << 6)  /* Cold-seed I/Q DC + envelope from first 128 samples       */

#define CP_MAX_SEG          40u        /* DC segments per job: 8192 samples / 512 + step cuts       */

typedef struct {
    /* ---- CP-owned status & live silicon telemetry (0x00..0x4f) ---- */
    volatile uint32_t cp_ready;        /* +0x00: CP_READY_MAGIC once CP hook entered & MPU set    */
    volatile uint32_t cp_heartbeat;    /* +0x04: increments on every CP idle wake / job           */
    volatile uint32_t cp_cpuid;        /* +0x08: SCB->CPUID (0x411fc272 = Cortex-M7 r1p2)         */
    volatile uint32_t cp_ccr;          /* +0x0c: SCB->CCR (bit16=DC, bit17=IC, bit18=BP)          */
    volatile uint32_t cp_cacr;         /* +0x10: SCB->CACR                                        */
    volatile uint32_t cp_cpacr;        /* +0x14: SCB->CPACR                                       */
    volatile uint32_t cp_systick_load; /* +0x18: SYST->RVR (623999 = 624.000 MHz!)                */
    volatile uint32_t done_seq;        /* +0x1c: echoes req_seq once outputs are committed (dsb)  */
    volatile uint32_t last_cycles;     /* +0x20: DWT->CYCCNT elapsed for last job                 */
    volatile uint32_t out_nbytes;      /* +0x24: FM output bytes written                          */
    volatile uint32_t out_mean_abs;    /* +0x28: live envelope mean_abs (max of A/B)              */
    volatile uint32_t out_mrc_diag;    /* +0x2c: packed (maA<<16 | maB)                           */
    volatile uint32_t bench[8];        /* +0x30..0x4f: CP_OP_BENCH cycle measurements             */

    /* ---- AP-owned request block (0x50..0x7f) ---- */
    volatile uint32_t magic;           /* +0x50: CP_CTRL_MAGIC when AP has armed CP offload       */
    volatile uint32_t req_seq;         /* +0x54: bump to trigger new job (must != done_seq)       */
    volatile uint32_t op;              /* +0x58: CP_OP_*                                          */
    volatile uint32_t flags;           /* +0x5c: CP_FLG_*                                         */
    volatile uint32_t src_addr;        /* +0x60: SHARERAM I/Q source pointer (32-byte aligned)    */
    volatile uint32_t dst_addr;        /* +0x64: LK-SRAM FM output pointer (g_fm_field slot)      */
    volatile uint32_t n_samps;         /* +0x68: input 15.36 MSPS complex samples to consume      */
    volatile uint32_t ring_base;       /* +0x6c: reserved                                         */
    volatile uint32_t ring_len;        /* +0x70: reserved                                         */
    volatile uint32_t param0;          /* +0x74: reserved                                         */
    volatile uint32_t param1;          /* +0x78: reserved                                         */
    volatile uint32_t active_hint;     /* +0x7c: 1 = AP actively streaming (CP fast-polls)        */

    /* ---- AP-owned DC segments (0x80..): the AP fits the DC (circle fit, ported from djAI) and
     * splits the job where it steps; n_seg = 0 -> the CP's own mean-based DC tracker as before ---- */
    volatile uint32_t n_seg;           /* +0x80: segments in seg[] (sum of lengths = n_samps)     */
    volatile uint32_t seg_ma;          /* +0x84: envelope mean_abs (maA << 16 | maB)              */
    volatile uint32_t seg[CP_MAX_SEG][3]; /* +0x88: { n_samps (multiple of 4), dc_a, dc_b } packed int16 I | Q << 16 */
} cp_ctrl_t;

_Static_assert(offsetof(cp_ctrl_t, done_seq) == 0x1c, "cp_ctrl_t.done_seq offset");
_Static_assert(offsetof(cp_ctrl_t, magic)    == 0x50, "cp_ctrl_t.magic offset");
_Static_assert(offsetof(cp_ctrl_t, n_seg)    == 0x80, "cp_ctrl_t.n_seg offset");
_Static_assert(sizeof(cp_ctrl_t)             <= 0x1000, "cp_ctrl_t exceeds its 4 KiB page");

#endif /* S2_CP_OFFLOAD_H */
