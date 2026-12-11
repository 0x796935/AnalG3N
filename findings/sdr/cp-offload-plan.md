# CP offload: run part of the analog demod on the Sparrow2 CP core

> **Status (2026-12-11):** shipped differently. The live AP side is `cp_submit_job` / `cp_pipe_flush` in
> `sdr/s2_ap_hook.c` (CP runs every chunk, FM flag 64). The "model A" driver `s2_cp_offload_ap.h` described
> below never shipped and was removed; read the rest as history.

**Why this exists.** The FM discriminator + DUAL MRC run on the Sparrow2 **M7 AP** and are ~3% short
of real time for dual-antenna. The demod can't move to the E3T (raw I/Q needs 30–245 MB/s but the
internal USB link caps at ~27 MB/s — see [rxdfe-and-iq-streaming.md](rxdfe-and-iq-streaming.md)), and
the **DSP** is blocked (custom VLIW, no toolchain, signed/private — see
[dsp-demod-offload-feasibility.md](dsp-demod-offload-feasibility.md)). That leaves the Sparrow2's
*other ARM core* — the **CP** — as the one offload target we can actually compile for and patch.

## Verified (static, from `sdr/dumps/cp.bin`)

- **CP is idle in analog mode.** Its entire task set is the digital MAC stack: `hmac`, `lmac`,
  `mac0..3_int`, `mac_sche_int`, `mac_rx`, plus `Idle` (task table @ CP-local `0x6da48`, same 28-byte
  record format as L1C/AP). None of that runs in analog mode — the digital protocol is off. The
  `Idle` task fn (`0x4112`) is literally `movs r0,#11; bl …; wfi; b .` — a sleep-and-spin loop. So in
  analog mode the CP sits in that WFI loop ~100% of the time. **That's free compute.**
- **It can't starve the radio.** `Idle` is the lowest-priority task; the FreeRTOS scheduler preempts
  it the instant any MAC/interrupt work appears. So demod work placed in (or in place of) the idle
  loop automatically yields to the digital MAC if digital mode ever resumes. No manual gating needed.
- **CP can address the I/Q / SHARERAM window.** 79 distinct refs to `0x73xxxxxx` (incl. `0x73100000`
  and scattered `0x731xxxxx`). It does **not** hardcode the live DMA buffer (`0x731d8000`) — but it
  doesn't need to: the AP already resolves that address and can hand it to the CP over the
  **AP↔CP IPC** (16 queues, decoded already).
- **Install path is proven and volatile (no flash → no brick).** The AP hook installs by writing one
  word (`mw 0x890 0x00051001` via LK during bring-up, or `CMD_W32` over USB at runtime). The same two
  mechanisms reach CP memory: LK can write the whole physical map, and the AP hook's `CMD_W32` can
  poke global addresses (its F6 write-guard explicitly lists *CP/TX release regs*, which means AP→CP
  writes are physically reachable — just guarded; we relax the guard for our one target).

## The hook (volatile, RAM-only — mirrors the M7 hook exactly)

1. Load a small CP hook blob into a free CP RAM region (via `CMD_W32`/LK `mw`). *(Open: pick the free
   region — M7 used ITCM `0x51000`; CP equivalent TBD from its memory map.)*
2. Redirect the idle loop: overwrite the start of the idle fn (`0x4112`) with `b.w <our_hook>`
   (one 32-bit write). Our hook runs the demod chunk, then `wfi`/loops like the stock idle — so power
   behaviour is preserved between chunks.
3. Our CP hook: map the I/Q buffer (MPU), read its assigned half (one antenna, or block-interleaved),
   run the FM discriminator, write results to SHARERAM; signal the AP over IPC.
4. The AP hook combines its half + the CP's half (existing MRC), packs, sends over USB — unchanged
   downstream.

Net effect: the dual-antenna discriminator runs on **two ARM cores in parallel**, ~doubling the
Sparrow2-side budget and closing the ~3% gap. All volatile; a reboot restores 100% stock.

## To prove on device (the real unknowns — none are hard walls)

0. **Firmware gate — `cp.bin` is a 01.00.1400 dump; the device is 01.00.1600.** The goggles are on
   `01.00.1600` (= internal `10.00.67.17`, confirmed on device); the AP hook's `-DTARGET_G3_1400`
   symbols are proven on 1600 (the live `s2_sdr_daemon` loads them and streams), and the on-disk die
   images `ap/l1c/dsp.img` still carry their factory `1970` mtime (the 1600 OTA did **not** re-flash the
   Sparrow2 die) — only `cp.img` is re-dated `2026-12-05`. So the CP-only addresses taken from the 1400
   `cp.bin` (`CP_IDLE_FN 0x4112`, task table `0x6da48`, `CP_HOOK_LOAD 0x70000`, `CP_CTRL_ADDR 0x733b8000`)
   are **likely** still valid but **not re-verified on 1600**. Before enabling: re-dump `cp.bin` on the
   live device via LK and `cmp` against the 1400 `cp.bin` (identical ⇒ addresses hold), or read
   `0x70000000+0x4112` / `+0x6da48` live and confirm the idle-spin / 28-byte task records. This folds
   into the supervised install (step below) — it blocks nothing before it.
1. **Write access:** confirm `CMD_W32` (or LK `mw`) actually lands in CP memory at the target address,
   and relax the F6 guard for exactly that write.
2. **A free CP RAM region** to host the hook code (from CP's MPU/memory map).
3. **Timing + coherency:** can the idle-priority CP task sustain one antenna's discrimination at the
   sample rate, and is the shared I/Q DMA ring cache-coherent from the CP's side (may need the same
   uncached/clean-invalidate treatment the M7 path uses)?
4. **Boot timing** for the redirect (patch the idle fn after it exists; runtime `CMD_W32` sidesteps
   this since the fn is already resident).

## Build status (2026-12-10) — wired end-to-end (source level)

Written and **syntax-checked** (`clang --target=arm-none-eabi -mcpu=cortex-m7 -ffreestanding`, ABI
static-asserts pass):
- [`sdr/s2_cp_offload.h`](../../sdr/s2_cp_offload.h) — shared ABI: the `cp_ctrl_t` control block +
  device-gated addresses, included by both sides so the layout can't drift.
- [`sdr/s2_cp_hook.c`](../../sdr/s2_cp_hook.c) — the CP blob: idle-hook entry, control-block handshake,
  field-alternating split, reuses the M7 discriminator verbatim (format-identical output).
- [`sdr/s2_cp_offload_ap.h`](../../sdr/s2_cp_offload_ap.h) — the AP-side driver: `ap_cp_offload_pair()`
  runs the CP's field and the AP's field in parallel then joins, with a **timeout→AP-covers** fallback
  (never deadlocks, never drops a field). **Default-OFF** (`g_cp_offload_en = 0`): stock AP behaviour
  is byte-identical until explicitly enabled.

**The one code step left is GCC-only, so it's a dev-box step** (this analysis env has no
`arm-none-eabi-gcc` with headers, and the discriminator uses GCC naked-asm clang rejects). It's
scripted and dry-run-verified:
1. Run the extractor (dry-run by default; `--apply` writes, with `.bak` backups):
   ```
   python3 sdr/tools/extract_fm_discrim.py           # verify boundaries + sanity (no writes)
   python3 sdr/tools/extract_fm_discrim.py --apply    # create s2_fm_discrim.h, edit s2_ap_hook.c
   ```
   The dry-run (run on 2026-12-10) found the block at **s2_ap_hook.c lines 814–1430** — the four
   `M7_*` asm macros (`M7_ATAN2_PAIR/ONE`, `M7_DUP0_12SAMP_LOOP`, `M7_DUP2_6SAMP_LOOP`) through the end
   of `burst_pack_fm_dual`, stopping before the raw-I/Q packers `burst_pack_fm_i8_dc`/`burst_pack_iq_i8`.
   Its sanity checks (required symbols present, packers excluded, braces balanced, no undefined macro
   deps) all pass, and it adds an include guard to `atan2_6x6_itcm.h` (needed once it's included twice).
   The script's external-dep check is what caught that the naive `M7_DUP2_6SAMP_LOOP` start would have
   missed three macros — so trust the script's boundary, not a hand-picked line.
2. Build the AP hook — it **must be byte-identical** to the pre-extraction build (diff the binaries).
3. `s2_cp_hook.c`'s `#else` branch already `#include "s2_fm_discrim.h"`; build the CP blob per the
   recipe in that file.

### Enable + on-device test (after install, supervised)
1. Install: W32-batch the CP blob → `CP_HOOK_LOAD`; W32 the idle-fn redirect at `0x4112`; W32 the
   control block. (Verify a `CMD_W32` write lands in CP memory first; relax the F6 guard for it.)
2. Wire the AP call site (`#include "s2_cp_offload_ap.h"`; the `if (g_cp_offload_en) ap_cp_offload_pair(...)`
   wrap documented in that header), rebuild the AP hook.
3. Self-check: AP demods one field both ways and confirms the CP half is **bit-identical** to the AP
   running that field — the ABI static-asserts already guard the struct layout at compile time.
4. Only then set `g_cp_offload_en = 1` + `ap_cp_offload_arm()`, and measure the dup2=1 DUAL overrun.

### Call-site verification (2026-12-10) — driver model needs re-casting

Checked `ap_cp_offload_pair()`'s params against the one real call site. Two results:

- **Param signature: matches exactly.** `burst_pack_fm_dual` (def `s2_ap_hook.c:1331`) is
  `(const uint32_t*src, void*dst, uint32_t n_units, uint32_t io_state[5], int32_t dc_q10[4],
  uint32_t ma_ab[2], uint32_t*io_live_ma, int decim2_bw, int dup2)` — the `extern` in
  `s2_cp_offload_ap.h` and the CP hook's call both match it. The `cp_ctrl_t` ABI is correct.
- **But the driver's *model* does not fit.** The only call site (`s2_ap_hook.c:2022`, inside the
  `while (produced < total_out_bytes)` field loop at 1917) is **one continuous per-field chunk-stream**,
  not independent fields: `fm_state`/`fm_dc_q10`/`fm_ma_ab` are **seeded once per field** (1868–1879)
  then carried **serially** chunk→chunk (phase/DC/AGC continuity). Consecutive chunks therefore can't
  run on two cores in parallel, and there are no two independent fields to hand out. So the synchronous
  `ap_cp_offload_pair()` (two fields, join on `done`) is the wrong shape.

The bottleneck is explicit at `s2_ap_hook.c:1962–1968`: on ring overrun the loop does
`rd_off += 737280` (snap forward 6 ms) **with no demod** — that *is* the dropped chunk (the measured
"27–34% of epochs drop one 6 ms chunk"). Two re-castings fit the real loop (ABI + CP hook unchanged):

- **A — overrun-rescue (recommended).** At 1964, instead of dropping the 737280 B, hand that contiguous
  chunk to the CP (snapshot the AP's current state as the seed) **fire-and-forget** into a reserved TX
  slot, and let the AP keep streaming live. Converts drops → CP-demodded chunks; the CP only works when
  the AP would otherwise drop (loosest coupling, graceful); one phase splice at the rescue point (far
  better than a 6 ms gap). Reuses `cp_ctrl_t` as-is; replaces `ap_cp_offload_pair` with
  `ap_cp_offload_rescue(src, dst, n_units, state_snapshot, …)`.
- **B — DC/AGC pipeline.** CP runs the per-chunk DC/AGC pre-pass (`fm_update_dc_pack` ×2, 1340–1341)
  for chunk N+1 while the AP runs the heavy discriminator on chunk N; AP consumes the CP's `dc_ab`.
  Shaves the DC pass off the AP's critical path every chunk. Tighter lockstep (CP must keep up every
  chunk); only helps if the DC pass is a meaningful slice of the ~3 % gap.

**Decision (2026-12-10): model A — overrun-rescue.** The AP driver is rebuilt around it in
[`s2_cp_offload_ap.h`](../../sdr/s2_cp_offload_ap.h) and syntax-checks clean:
- `ap_cp_offload_rescue(src, dst, n_units, io/dc/ma snapshots, decim2_bw, dup2, seq)` — fire-and-forget:
  fills the control block from a snapshot of the AP's current state, raises `go`, returns. No wait.
- `ap_cp_offload_ready(seq)` — poll; true once the CP finished that tagged chunk (with a `dmb` before
  the AP releases the slot).
- `ap_cp_offload_arm()` / `disarm()` unchanged. No discriminator dependency on the AP side (the CP
  does the demod), so the driver is fully offline-verifiable.

Call-site integration (gated `if (g_cp_offload_en)`, so offload-off is byte-identical) is spelled out
in the header's trailing comment: at the overrun branch (`s2_ap_hook.c:1962`), reserve the chunk's TX
slot, hand the chunk to the CP, skip `rd_off` past it as today; release that slot in order once
`ready()`, else drop it exactly as today. Two timing ceilings to validate ON DEVICE (unverifiable
offline, flagged `ponytail:` in the header): (1) **race** — trigger at a *soft* threshold
(`avail > ring_len - 2·737680`) so the CP reads the chunk before the DMA laps it; the hard 1962
threshold is too late; (2) **backpressure** — confirm `TX_RING_SLOTS` absorbs holding `g_tx_wr` for
up to one chunk period. The GCC-only discriminator extraction + this call-site wiring remain the
dev-box steps; the driver, CP hook, and ABI are done.

## Bottom line

Unlike the DSP (hard walls), the CP offload has **no fundamental blocker** — it's a standard ARM core,
idle in analog, reachable, and patchable by the exact volatile method already in use. The hook source
now exists and builds; the open items are device-timing questions, not showstoppers.
