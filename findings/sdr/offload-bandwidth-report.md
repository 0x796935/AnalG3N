# OpenDJI-Analog — Offload / Latency / Bandwidth: Final Ranked Report

Scope: analog FPV receive on DJI Goggles 3. Pipeline: Sparrow2 radio die (M7 "AP" FM
discrim + DUAL MRC, CP core 15.36 MSPS demod offload, DSP blocked) → internal USB
(usb0bulk10, ~25-27 MB/s) → E3T quad-A55 daemon → NEON CVBS/TBC/deinterlace → SHM3 →
viewer 3x upscale → free-running 100 Hz OLED.

Method: static analysis + web/docs only. No device, no repo edits. Load-bearing
file:line facts in this report were spot-verified against the tree this session (see
"Verification notes"). Tags: **VERIFIED** (repo code/dumps/docs), **DOCUMENTED**
(public source), **INFERRED**.

Baseline measured latency budget (mid-screen ~24 ms): field-complete wait ~9 ms avg
(0-18 by row), OLED vsync+scanout ~10 ms, viewer scale 1.3-4.2 ms, M7 path ~1.2 ms,
DUAL backlog ~3-5 ms. DUAL compute is ~2-3% short of real time.

---

## 1. Ranked table

Surviving ideas only. Duplicates merged. Two ideas judged **wrong** are dropped (see
§4). Rank is by expected realized value × tractability, honest about overstated gains.

| # | Idea | Realistic gain | Effort | Risk | Verdict |
|---|------|----------------|--------|------|---------|
| 1 | **A55 RT scheduling bundle** — core affinity + `scaling_min_freq` floor + priority ladder, analog-only, revert on exit | Removes thread-migration/DVFS-ramp jitter + occasional ~20 ms field-drop spikes; sub-ms avg. Directly answers "latency not constant" (host-side only) | days | low (A55 userspace, /proc + 1 syscall, reversible) | plausible |
| 2 | **USB single-TRB framing** — bypass stock CherryUSB f_bulk 2 KB+ZLP loop, submit one large bulk-IN (or queue several TRBs) so DWC3 bursts; retune host async URB reader as the diagnostic | Lifts device USB cap ~27 → ~40-80 MB/s (100+ speculative). Headroom enabler, not a direct latency win today | research→days | med (TRB/ZLP stall → EP hang; firmware hook; watchdog) | plausible |
| 3 | **Force 8B DUAL DMA (kill dup2 ZOH)** — find/clear the RXDFE pack-mode latch so DUAL always boots 8B/sample | DUAL availability ~43% → ~100% of boots (6/14 clean today). Does NOT remove the ~3-4 drops/s (those are 6 ms seize + 2% shortfall, not the format) | research (device-gated) | high (L1C latch; runtime re-clock already shipped & FAILS; may need LK patch) | plausible |
| 4 | **Progressive / beam-raced present** — wire the already-defined `SHM3_PRESENT_STRIP` path so completed strips present mid-field (half-field 2-flip is the low-risk subset) | ~3-6 ms off top-of-frame rows only (NOT the claimed 9→1-2 ms; 100 Hz vsync+scanout floor is untouched). Reintroduces a tear band | weeks | med (tearing on a tear-free path; gated off during 6 ms seize / DUAL drops) | doubtful (real but modest) |
| 5 | **Field-rate genlock (non-blanking)** — porch-stretch / PLL-ppm trim to lock OLED phase to field cadence without a mode-set | ~2-4 ms avg + removes the 0-10 ms drift & 100 Hz beat, IF a non-blank phase knob exists | research | high (Iris6 likely decouples DPU phase from OLED; any mode-set blanks 20-110 ms) | plausible (research lead) |
| 6 | **Decode in place from bb_ring** — drop the per-strip `g_slice_buf` copy via a contiguous-fast-path pointer (copy fallback on the ~7% wrapping strips) | ~0.03-0.06 ms/field + a little A55 bandwidth; headroom not latency. Simpler than the proposed wrap-iterator | days | low (needs a post-decode `bb_wr` lap re-check) | plausible (cheap cleanup) |
| 7 | **ovr=0 clocking config** — default antenna AUTO/single @10.24M for lowest jitter; DUAL@15.36M only near range edge | Removes the DUAL 6 ms compute-overrun snap (27-30% of epochs) → ~3-5 ms backlog + spikes gone. Config nudge, not code | ready | low (user preference; DUAL still wins at range) | plausible (config note) |
| 8 | **DVR → HW H.264/HEVC encoder** (no HW JPEG block exists) | Recording holds full fps (vs 26 fps SW cap at noise) + better quality/size + lower power. Recording-only, zero live/latency effect | weeks-months | med-high (OMX stack breaks the daemon's -nostdlib freestanding property; encoder contended by stock stack) | plausible (recording-only) |

Dropped / blocked ideas are in §4.

---

## 2. Top 5 — concrete next experiment each

### #1 — A55 RT scheduling bundle (best confidence/effort ratio)
There is **zero** CPU affinity, governor, or RT-throttle control anywhere in the tree.
Seven SCHED_FIFO threads float across 4 A55 cores; demod worker + its helpers and the
viewer worker + its helpers all sit at **equal** FIFO prio 2, in two processes that
overlap in time. The viewer already steps itself down to SCHED_OTHER when the menu/idle
(deliberate, to avoid starving `dji_sys` fan PWM), so contention is confined to the fast
live path.

Next experiment (host-only build + supervised A/B, no VTX needed for jitter half):
1. Add `SYS_sched_setaffinity=122` beside the existing `SYS_sched_setscheduler=119` in
   the freestanding daemon; pin reaper to its own core, spread the 2 demod helpers,
   co-locate the 3 viewer threads, leave CPU0 for kernel/`dji_sys`. Wire from
   `odji_analog_start.sh` (taskset/chrt + `echo` to `/proc/irq/*/smp_affinity` for the
   xHCI IRQ), reverted on exit.
2. Add a `scaling_min_freq` **floor** (not `performance` governor — runnable RT tasks
   already request max OPP; the only residual cost is the per-field SCMI DVFS ramp).
   Gate behind a first-boot writability probe (see blocker note).
3. Give the viewer a distinct priority band below the demod worker but above idle; keep
   the reaper highest (it is already FIFO 3). **Measure direction first** — the night
   report's own proposal was viewer-above-decoder, the opposite; do not guess.
Metric: `[perf]` field-drop rate + viewer scale µs spread, with vs without the map.
Caveats: headline "1.3-4.2 ms spread → 1.3 ms floor" is **not in the repo** — treat the
win as tail/jitter + rare dropped-field removal, sub-ms average. Confirm sysfs cpufreq
is writable under the policy-gated root domain before relying on the floor.

### #2 — USB single-TRB framing
VERIFIED: the hook already coalesces 64 KiB and hands it to the stock `DEV_WRITE`, yet
the host still sees 2048 B + ZLP (~76 µs/transfer ⇒ ~27 MB/s) — the framing is
CherryUSB `f_bulk`'s internal block loop, not our code. Zero-copy `CMD_IQ_STREAM_RAW`
caps at the same ~25.5 MB/s, proving the ceiling is USB framing, not data production.

Next experiment (offline → dev build):
1. Offline-disassemble `DEV_WRITE` (ap.bin ~0xe1e0) to find the 2048 constant /
   TX-FIFO size / completion-wait.
2. First do the **cheap host diagnostic**: in the daemon re-run the async path with
   small per-URB chunks (16-32 KiB × many URBs, NOT `ASYNC_URB_LEN=2048` — ZLP
   termination makes that a no-op and 2048 trips the `alen!=2048` guard). If pipelining
   still can't beat the 25.5 MB/s sync path, the device is the wall → justifies the
   firmware work.
3. Dev build: prototype one large `usbd_ep_start_write` (length a multiple of 1024,
   single terminating short packet) or several back-to-back TRBs; bench via
   `CMD_BENCH_TX` (synthetic, no VTX) vs today.
Caveats: true ceiling is gated by the EP companion `bMaxBurst` and DWC3 `GTXFIFOSIZ`
(unresolvable statically). Must not disturb stock ifaces 4/7/8/9. Strategic value is
**future** A53-side offload headroom — today's single-antenna demod already fits under
27 MB/s, so this is not a direct latency win.

### #3 — Force 8B DUAL DMA format
VERIFIED: on a dup=1 boot both CP and AP stride 16 B/sample (`ws = dup2 ? 4u : 2u`,
s2_ap_hook.c:2262; mirror in s2_cp_hook.c) over a memory-bound loop on non-cacheable
SHARERAM, so DUAL can't make real time and falls back to single. Format is diced once
per radio boot (8 dup / 6 clean of 14 boots).

Next experiment (**supervised device, read-only first**):
- Use the daemon's existing `readmem` to dump the RXDFE Ch1 / DMA config block
  (0x5204xxxx RXDFE regs, descriptor rings 0x71213680/0x71214a80, dump-engine Ch1) on a
  **clean** boot and a **dup2** boot; diff to isolate the pack-mode bit (same method
  that found the stall counter). Confirm with a read-only compare before any write.
Caveats: the obvious runtime poke (`set_bw4_clean()` bw5→4 re-clock) is **already
shipped and empirically fails** ("DUAL still dup=1 after re-clock"), so the latch is not
moved by a runtime arm — expect this may need an **LK-time patch**, and if the latch is
in 0x710xxxxx, live writes hardfault/watchdog-reset the radio. Net user value is narrow:
a formerly-dup boot trades a clean single-antenna picture for a dual picture that still
drops 3-4/s — a win only near range edge. **This step cannot be completed under the
research-only rule** (needs device register dumps); it is the top device-gated lead.

### #4 — Progressive / beam-raced present
VERIFIED: present is per-field only — `present_mode = SHM3_PRESENT_FIELD` set
unconditionally (s2_sdr_daemon.c:807,895); `SHM3_PRESENT_STRIP` is defined
(sdr_shm3.h:40 "lowest latency ... may tear") but the viewer never reads `present_mode`
→ the low-latency path is **dead code**. Strips 0..2 are already scaled into the back
buffer as they finish; only the single flip waits for strip 3.

Next experiment:
1. Host/static: wire the viewer to read `present_mode`; add a `set-present strip|field`
   command (alongside the existing `set-gapfill`).
2. Ship the **half-field 2-flip subset first** (flip top half after strip 1, full field
   after strip 3) — a whole-buffer flip, far less timing-critical than true raster
   racing.
3. One VTX session: glass-to-glass latency + a tear counter (extend `fast_flips` to
   count mid-scanout writes) vs the per-field baseline.
Caveats: realistic gain is **~3-6 ms on the top rows only**, not the claimed 9→1-2 ms —
the 100 Hz free-running vsync (0-10 ms) + scanout (0-10 ms) floor is untouched, and mid-
field flips are structurally torn (new top + 2-field-old bottom). Must fall back to
per-field on any strip skip/coast (the 6 ms seize fires ~17/s on a locked VTX and DUAL
drops in 27-30% of epochs, so the fallback engages often). Keep it a runtime toggle.

### #5 — Field-rate genlock (non-blanking)
The display block (~10 ms scanout + 0-10 ms drift) is the single largest budget slice.
The abandoned genlock called `duss_hal_display_timing_set_sync` = a full mode-set that
blanks the panel 20-110 ms; the current GENLOCK mode runs fixed 100 Hz with ~15 ppm
drift. The idea is to slew phase **without** a mode-set (porch-line stretch or DSI PLL
fractional-divider ppm trim).

Next experiment (static RE only here; validation needs a VTX):
- Statically locate the sprd DPU timing/porch and DSI PLL registers reachable through
  `dji_display` (dump the 51 `dji_display` ioctl handlers + the VOP mmio window);
  identify which of the 7 live timing enums differ only in vtotal vs pixel clock.
- If a candidate exists: supervised device, write ±1 porch line/frame and watch dmesg
  for `lcdc out_en = 0` — **any blank = route dead**.
Caveats: Pixelworks Iris6 sits between the DPU and the OLED and (per its MEMC design)
likely retimes output, so a DPU-side porch trim may not move the OLED phase at all — the
idea-killer and currently unknown. Also MMIO/`/proc/iomem`/`/dev/mem` are policy-denied
to root su on this unit, so the DPU-register route may be unreachable; the only possible
lever is a `dji_display` ioctl, undecoded. High uncertainty; pursue as a bench probe.

---

## 3. Revised latency budget if the top items land

Two columns: **conservative** (only the low-risk, non-device items land: #1 scheduling,
#6 decode-in-place, #7 ovr=0 config) and **optimistic** (also #4 progressive present and
#5 genlock succeed — both unproven/device-gated).

| Term (mid-screen) | Baseline | Conservative | Optimistic | Why |
|---|---|---|---|---|
| Field-complete wait | ~9 ms | ~9 ms | ~5-6 ms (top rows) | #4 presents top strips early; bottom unchanged |
| OLED vsync wait | 0-10 (avg ~5) | avg ~5 ms | ~1-3 ms | #5 genlock makes it deterministic (not removed) |
| OLED scanout | ~5-10 ms | unchanged | unchanged | hardware; 100 Hz panel, not reducible here |
| Viewer scale | 1.3-4.2 ms | tighter tail (#1) | tighter tail | jitter flattened, not mean-shifted |
| M7 path | ~1.2 ms | ~1.2 ms | ~1.2 ms | untouched |
| DUAL backlog | ~3-5 ms | **~0** (#7 single/AUTO) | ~0 | removes the 6 ms overrun snap by not running short-of-RT DUAL |
| **Mid-screen total** | **~24 ms** | **~20-21 ms** | **~16-18 ms** | |

Honest reading: the **confident, buildable** win is ~3-4 ms off mid-screen plus a much
flatter latency profile (the user's actual complaint: "latency not constant"). The
larger cut to ~16-18 ms depends on #4 (modest, tear tradeoff) and #5 (may be blocked by
Iris6). The ~10 ms OLED scanout floor and the 6 ms stock-receiver seize are **not**
movable by any item here.

---

## 4. Definitely blocked, and why

### Dropped as WRONG (premise fails)
- **Enable HW RXDFE DC-offset cancel to delete the SW tracker.** Inverted premise
  (VERIFIED s2_dcf.h): the firmware DC-comp loop is *already engaged upstream* and
  re-steps every 1 ms subframe — it is the artifact *source*, not a cure. The circle-fit
  is a deliberately superior FM-specific estimator (a mean is wrong for an FM carrier).
  The loop lives in the L1C2 1 ms task = the 6 ms-seize source, unreachable from the AP
  hook, no safe off-switch. Deleting the tracker regresses the picture.
- **wfb-ng FEC to mask the 6 ms seize.** Category error. The seize is a *source-capture*
  loss (RX dump DMA frozen; samples never arrive) **upstream** of the M7 where parity
  would be computed, from a third-party analog VTX with no transmitter to inject
  redundancy. FEC cannot recover data never received; it degenerates to the motion-comp
  concealment already shipped.

### Hard-blocked architecture (confirmed by repo/dumps)
- **DSP offload** — custom VLIW, no toolchain, `dsp.img` signed + DSP-core-private,
  undumpable (dsp-demod-offload NO-GO).
- **L1C / L1C2 offload** — runs the stock O4 receiver = the 6 ms seize; masking the
  detector or parking the task resets the radio (0xE0000005 loop); never readmem
  0x71000000 live.
- **AP M7 D-cache** — r0p1, erratum 1259864 (write-through store/load corruption, fixed
  only r1p2). Stock keeps it off; cached ring work belongs on the CP (r1p2). Note: for
  the DMA-written I/Q ring the *primary* blocker is DMA coherency, not the erratum.
- **bw=3 (true 7.68 MSPS HW decimate)** — `set_bw_code` hard-guards to {4,5}; "bw=3
  halts L1C completely" and triggered a Sparrow2 reset on G3. The cited Band-4 LK table
  patch only edits freq/NF tables, not the RXDFE decimation ratio / RFIC filter / AGC
  that bw=3 needs.
- **6 ms stock-receiver seize** — L1C2 1 ms frame detector freezes RX DMA ~17/s with a
  VTX; no safe data-register off-switch. Signal-side, cause of the user-visible bars.

### Blocked at the E3T / display layer
- **HW video overlay plane / DPU scaler for the upscale** — not a DRM/KMS stack; DJI's
  proprietary `duss_hal`/`liblw_compositor` with a single app-writable GRAP0 plane. The
  one HW video-blend path (`extra_blending`) is mutually exclusive with the live EW UI
  (needs a display-owner release-fork), which would destroy the menu/HUD mods. Iris6 is
  a final-frame post-processor, not an app-driven per-layer scaler.
- **Readable scanout position (scanline / DSI TE / vblank)** — no reachable source:
  MMIO/`/proc/iomem`/`/dev/mem` policy-denied to root su; not DRM/KMS; micro-OLED behind
  Iris6 almost certainly DSI video mode (no TE). Blocks the "beam-race safe" premise of
  #4/#5 at its root.
- **120 Hz refresh** — VOP timing enum tops at 0x775 = 100.267 Hz; 0.49" 1920×1080
  micro-OLEDs behind Iris6 are panel-capped at 100 Hz. Best case ~1.7 ms NTSC-only and a
  PAL cadence regression.
- **Any panel re-clock / mode-set** — blanks 20-110 ms (`lcdc out_en=0`). This is why
  dynamic genlock was reverted and why #5 must be porch/PLL-only.

### Net-zero / negative (dropped, not worth effort)
Fold DC fit into CP (moves work onto the bottleneck core), spare-DMA de-interleave (no
free DMA engine; net bus traffic rises; inferior to #3), stripe across parallel bulk
endpoints (async URBs already measured *slower*, 18 vs 25.5 MB/s; shared DWC3), 6-bit
compand / active-video-only / damage-rect (link is not binding; add work to the
bottleneck core), finer strips 4→8 (decoder rejects 8; only 2/4/6 allowed, and 6 is
already supported), SMUSDX cross-product discriminator (memory-bound loop — a proven
1-fewer-instruction variant gave no gain; wideband sin-fold accuracy regression), usbfs
mmap into bb_ring (sub-1% core; risks forcing the ring uncached), SHM3 round-trip cut
(already zero-copy mmap; path already tmpfs per sdr_view.c:1789), one-large-bulk-IN
M7-side (ZLP is done by stock ROM, merged into #2), PixelPilot/scanout present prior-art
(direct-scanout present already shipped; novelty note only).

---

## 5. Verification notes (this session, static)
Spot-checked against the tree: `num_strips = 4` (s2_sdr_daemon.c:3147) with decoder
guard `num_strips != 2 && != 4 && != 6` (fm_cvbs_demod.c:4702) → 8 is rejected; dup2
`ws = dup2 ? 4u : 2u` (s2_ap_hook.c:2262); `want_fs = vmode==1?7.68M:(cp_on?15.36M:10.24M)`
(s2_sdr_daemon.c:2952) with ovr=0 epochs `FM_EPOCH_PAL_10M_B` (:2343); `present_mode =
SHM3_PRESENT_FIELD` set unconditionally (:807,895), `SHM3_PRESENT_STRIP` defined but
unread by the viewer; zero-copy mmap reader + tmpfs confirmed (sdr_view.c:1520,1789). All
consistent with the skeptic verdicts' load-bearing citations. Items marked device-gated
(#3 register diff, #4/#5 VTX validation) are **not** completable under the research-only,
no-adb rule and are flagged as such.
