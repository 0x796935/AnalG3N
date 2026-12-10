/*
 * s2_cp_offload_ap.h — AP-side driver for the Sparrow2 CP demod-offload (model A: overrun-rescue).
 *
 * Include from s2_ap_hook.c. DEFAULT-OFF: while g_cp_offload_en == 0 (the default), nothing here
 * runs and stock AP behaviour is byte-identical. Flip it to 1 only after the CP hook is installed
 * and verified on-chip (see findings/sdr/cp-offload-plan.md).
 *
 * Model A — overrun-rescue: the AP streams a field as a continuous chunk loop. When it is about to
 * fall behind and drop a 6 ms chunk (s2_ap_hook.c:1962), instead of skipping that chunk it hands it
 * to the idle CP (seeded with a snapshot of the AP's current discriminator state), reserves the
 * chunk's TX slot, and keeps streaming the live data itself. The CP demods the chunk into that slot
 * in parallel; the AP releases the slot in order once the CP signals done. Drops become decoded
 * chunks; one phase-splice sample at the hand-off (the CP's seed is one chunk stale) — far better
 * than a 6 ms gap. The AP never blocks: on a CP miss the slot degrades to today's drop.
 *
 * Pure control-block ops here — the CP does the demod, so this header has NO discriminator
 * dependency and is fully syntax-checkable (clang --target=arm-none-eabi).
 */
#ifndef S2_CP_OFFLOAD_AP_H
#define S2_CP_OFFLOAD_AP_H

#include "s2_cp_offload.h"

/* Runtime master switch. Default 0 => inert. The AP hook flips this (e.g. a new CMD_*) only after
 * install + the bit-identical self-check pass. */
static int g_cp_offload_en = 0;

/* Arm the shared control block (call once when enabling offload, after the CP blob and idle-fn
 * redirect are installed). */
static inline void ap_cp_offload_arm(void)
{
    cp_ctrl_t *c = (cp_ctrl_t *)CP_CTRL_ADDR;
    c->go = 0u; c->done = 0u; c->seq = 0u;
    __asm__ volatile("dsb" ::: "memory");
    c->magic = CP_CTRL_MAGIC;          /* CP's idle hook starts taking work */
}

static inline void ap_cp_offload_disarm(void)
{
    cp_ctrl_t *c = (cp_ctrl_t *)CP_CTRL_ADDR;
    c->magic = 0u; c->go = 0u;
    __asm__ volatile("dsb" ::: "memory");
}

/*
 * Hand one chunk to the CP and return immediately (fire-and-forget). `src` is the ring chunk the AP
 * is about to skip; `dst` is the reserved TX-slot pointer the CP writes its FM bytes to; the io/dc/ma
 * snapshots seed the CP from the AP's current state. `seq` tags the hand-off so ap_cp_offload_ready()
 * can confirm this exact chunk finished. The AP does NOT wait — it advances past the chunk and keeps
 * streaming, then releases the slot in order once ready() is true.
 */
static inline void ap_cp_offload_rescue(
    const uint32_t *src, void *dst, uint32_t n_units,
    const uint32_t io_snap[5], const int32_t dc_snap[4], const uint32_t ma_snap[2],
    int decim2_bw, int dup2, uint32_t seq)
{
    cp_ctrl_t *c = (cp_ctrl_t *)CP_CTRL_ADDR;
    c->src = src; c->dst = dst; c->n_units = n_units;
    c->decim2_bw = decim2_bw; c->dup2 = dup2;
    for (int i = 0; i < 5; i++) c->io_state[i] = io_snap[i];
    for (int i = 0; i < 4; i++) c->dc_q10[i]   = dc_snap[i];
    c->ma_ab[0] = ma_snap[0]; c->ma_ab[1] = ma_snap[1];
    c->done = 0u; c->seq = seq;
    __asm__ volatile("dsb" ::: "memory");   /* params + dst visible before go */
    c->go = 1u;
}

/* True once the CP has finished the chunk tagged `seq` (its FM bytes are in dst). */
static inline int ap_cp_offload_ready(uint32_t seq)
{
    cp_ctrl_t *c = (cp_ctrl_t *)CP_CTRL_ADDR;
    if (c->done && c->seq == seq) {
        __asm__ volatile("dmb" ::: "memory");  /* CP's writes visible before we release the slot */
        return 1;
    }
    return 0;
}

/*
 * ===================== Integration into s2_ap_hook.c (dev-box step) =====================
 * All of this is gated by `if (g_cp_offload_en)`, so with offload off the loop is byte-identical.
 *
 *   1. `#include "s2_cp_offload_ap.h"` near the other hook includes.
 *
 *   2. At the overrun branch (s2_ap_hook.c:1962, the `avail > ring_len - margin` check that today
 *      does `rd_off += 737280; ... ` and loses the chunk), when offload is on, hand that chunk to
 *      the CP instead of dropping it:
 *
 *        uint32_t resc_seq = ++g_cp_resc_seq;
 *        uint32_t resc_slot = tx_slot_seq++;                 // reserve this chunk's slot
 *        void *resc_dst = g_fm_field + (resc_slot & TX_RING_MASK) * TX_SLOT_BYTES;
 *        ap_cp_offload_rescue((const uint32_t*)(ring_base + rd_off), resc_dst, CHUNK_UNITS,
 *                             fm_state, fm_dc_q10, fm_ma_ab, decim2_bw, dup2, resc_seq);
 *        // record {resc_slot, resc_seq, expected_len} in a 1-deep pending-slot note
 *        rd_off += 737280u; if (rd_off >= ring_len) rd_off -= ring_len;   // AP skips past it, as today
 *
 *   3. Release the reserved slot IN ORDER: before the AP advances g_tx_wr past resc_slot, poll
 *      ap_cp_offload_ready(resc_seq). When true, set g_tx_len[resc_slot & MASK] and let g_tx_wr
 *      advance through it. If not ready after a bounded budget (one chunk period), DROP it exactly
 *      as today (skip the slot / zero-len) and move on — never block the live stream.
 *
 * Two ceilings to validate ON DEVICE (both timing, unverifiable offline):
 *   - ponytail: RACE. The handed chunk sits at the ring position about to be lapped. Trigger the
 *     hand-off at a SOFT threshold (e.g. avail > ring_len - 2*737680) so the CP has a chunk-period
 *     of margin to read it before the DMA overwrites it; the hard 1962 threshold is too late.
 *   - ponytail: BACKPRESSURE. Holding g_tx_wr at resc_slot until the CP finishes stalls slot
 *     release for up to one chunk period — confirm TX_RING_SLOTS absorbs that without the producer
 *     lapping the consumer. If not, shrink the hold window or drop sooner.
 *
 *   4. Add a command (or reuse a debug W32) to set g_cp_offload_en and call ap_cp_offload_arm(),
 *      used only after the on-chip bit-identical self-check passes.
 */
#endif /* S2_CP_OFFLOAD_AP_H */
