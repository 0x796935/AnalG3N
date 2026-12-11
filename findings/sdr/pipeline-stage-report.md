# OpenDJI-Analog — Analog FPV RX Pipeline Report (S1–S11)

> ATTEMPTED 2026-12-11: opportunity #10 (windowed-sinc on the 15.36 MSPS path) was tried as the
> documented 3-edit gate extension. It REGRESSED the host quality tests (TEST7 full-TBC,
> TEST21 15.36M: cleanSD 4.57→5.18) and was reverted. The 10.24 MSPS Lanczos kernels interpolate
> (px_step<1); at 15.36 MSPS px_step≈1.26 is mild decimation, so a drop-in gate flip helps degraded
> signals but adds error on clean ones. A real fix needs a px_step-matched (wider / lower-cutoff)
> kernel plus the real-footage A/B this report already called for — not a gate change.

Scope: current working tree (uncommitted + 2 prior review rounds), static analysis + web/docs only.
Every surviving opportunity below carries a verdict from an adversarial verify pass (CONFIRMED / MIXED; REJECTED dropped). `file:line` = VERIFIED against tree; URLs = DOCUMENTED; otherwise INFERRED.

Bottom line up front: **no stage uses a wrong algorithm.** Every stage rates *good — minor gains*. The method choices (MRC, circle-fit DC, per-line TBC + flywheel, adaptive 2D/comb chroma, triple-buffer seqlock handoff, zero-copy async URBs) are at or near best-known for low-latency analog RX on this hardware. The real wins are (a) one shipping-path **quality** gap (linear resampler on the 15.36 MSPS color path) and (b) a cheap **correctness** bundle. The big **latency** levers (genlock, kill-USB-framing, force-8B DUAL) are hardware/device-gated and stay blocked.

---

## 1. Per-stage

### S1 — RF→IQ + RXDFE DMA (`sdr/s2_ap_hook.c`)
L1C dump engine DMAs 16-bit I/Q into one fixed SHARERAM ring (`IQ_DUMP_DST=0x731d8000`, len `0x135000`≈10.3 ms @ bw=4, s2_ap_hook.c:81,1846); `keep_dma_warm` re-arms with 0 gap; steady loop polls the DMA write pointer, floors to 32 B, LDMIA-bursts non-cacheable (D-cache off on G3). dup2 ZOH 16 B/sample pack mode (`detect_dual_dup2` :1378) doubles bus reads when silicon boots it.
**Verdict: good — minor gains.** 15.36 MSPS capture + FM-discriminate is correct (DOCUMENTED pysdr.org FPV, vhs-decode wiki). bw=3 on-radio decimate is hard-blocked (set_bw_code guards {4,5} :677).
**Correctness:** latent — no `dmb` between the Device write-pointer read (:2075,:1695) and the Normal-NC ring read, unlike the cold-seed/snapshot paths which do (:1661). Low; empirically clean (symptom would be torn samples, not seen).

### S2 — M7 FM discriminator + DUAL MRC (live path = CP core on G3)
Arctan-LUT phase-difference discriminator (6-bit atan2 LUT in ITCM, atan2_6x6_itcm.h:1) + Brennan differential maximal-ratio combine (Σ z·conj(z_prev) over both antennas; smuad/smusdx algebra VERIFIED s2_cp_hook.c:418-440). Live G3 path adds a backwards [1,1]/2 IF pre-filter and per-sample click-blank (s2_cp_hook.c:408-415,347-363).
**Verdict: good — minor gains.** MRC is provably optimal diversity (DOCUMENTED Brennan 1959, MRC wiki); the open-loop differential detector is near-ML above threshold. The documented ceiling (PLL/FMFB threshold extension) is infeasible at 15.36 MSPS real-time.
**Correctness:** none in the live CP path. The M7 10.24M *fallback* lacks the CP path's click-blank + prefilter and uses a 90°-quantized block combine (fallback-only, CP-off / non-G3).

### S3 — CP demod offload @15.36 MSPS + circle-fit DC tracker
Circle-fit DC tracker (`dcf_update` s2_dcf.h:160) fits the FM carrier-circle centre (correct estimator; sample-mean is biased), with alternating-stride probes, radius gate, and per-segment change-point cuts; AP fits chunk N+1's DC while CP demods chunk N (pipelined, s2_ap_hook.c:2281). Host test: 1.26 LSB vs 161 LSB for the mean tracker — load-bearing.
**Verdict: good — minor gains.** Algebraic circle fit (Kåsa/Pratt/Taubin family) is the right model; per-segment DC cut matches broadcast per-line clamp. Step-detection latency (~5.7 µs band) is the only real lever.
**Correctness:** three latent/edge items — unguarded `di*di` int32 overflow (s2_dcf.h:114,177); lane B has no independent step detector (assumes ANT2/ANT3 DC steps are time-aligned, s2_ap_hook.c:2273); `CP_MAX_SEG=40` exit with `off<take` leaves a stale band unguarded. All unreachable under 1 ms step cadence; all cheap to harden.

### S4 — USB transport (die→E3T, usb0bulk10, EP 0x8b/0x0b)
Device TX coalesces up to 8×8 KiB slots per DEV_WRITE; host RX keeps 32×3072 B async usbfs URBs in flight (3072 sized to absorb one 2048 B + ZLP so each reaps 2048), reaps via REAPURBNDELAY/ppoll, pushes into the 1 MiB cached `g_bb_ring`, pre-queues next epoch (s2_sdr_daemon.c:505-508,2680-2749).
**Verdict: good — minor gains.** Fixed-pool async URBs + pipelined request is the textbook low-latency pattern (DOCUMENTED libusb async; rtl-sdr/SoapySDR). The ~25-27 MB/s ceiling is set by the stock CherryUSB 2048 B+ZLP framing on the die, not the host.
**Correctness:** none new. `ppoll` rebuilds the full timeout on every EAGAIN (no cumulative deadline) — robustness only.

### S5 — Daemon ingest: bb_ring, hole/gap-fill, epoch, worker wakeups
SPSC lock-free 1 MiB ring, release/acquire + SEQ_CST fence + single edge-triggered futex per armed strip (s2_sdr_daemon.c:2554-2563); worker beam-races 4 strips/field, predicts windows from `stream_vsync_abs`, snaps to live edge (detaches latency from the 82 ms USB-command epoch). djAI gap-fill substitutes markers for 6 ms-seize losses; `bb_hole_scan` records holes and overwrites markers with blank level.
**Verdict: good — minor gains.** Pull/latest-edge + precise futex + strip beam-race is best-in-class ingest; gap-fill preserves the sample timeline so the flywheel coasts ~95 lines. (INFERRED vs HW frame-sync practice.)
**Correctness:** worker merges all holes overlapping a strip into one span (over-conceals if multiple/sub-strip gaps are ever added — latent); full-field recovery path forces `hole_s/e=0` (:3247) so a recovery field spanning a hole feeds blank bytes to the TBC with no concealment. (The "65536 B read over-indexes g_async_buf[0]" item is **not** a real overflow — 65536 < 98304 B backing store; subobject-UB hygiene only.)

### S6 — Line TBC (vsync/hsync, per-line resample, flywheel/coast) `sdr/fm_cvbs_demod.c`
Hybrid SW sample-rate TBC: LM1881-style broad-pulse vsync detect; per-line sub-sample sync-edge snap (±~1 µs search, boxcar threshold-crossing); OLS line-rate fit + ±450 ppm clamp + circular-phase ppm consensus (flywheel); EMA'd line period; pause re-anchor across the 6 ms seize. Resample: 8/12-tap Lanczos **only** for fs∈[9,12) MHz; the shipping 15.36 MSPS CP path falls to **linear** interp (fm_cvbs_demod.c:2190,2198,2650,2663).
**Verdict: good — minor gains.** This is the real-time synthesis of HW frame-sync + ld-decode SW TBC — gold-standard architecture (DOCUMENTED ld-decode/vhs-decode, TBC wiki). Only the production-path interpolation **kernel** trails ld-decode's windowed-sinc.
**Correctness:** none found.

### S7 — Field decode + parity/interlace (`sdr/fm_cvbs_demod.c`)
Field ID by half-line phase of the broad V-sync (`tbc_measure_vsync_parity` :1670), +2/−1 hysteresis into `interlaced_score`; strip-0 measures parity and snapshots the prior field before overwrite; weave assembly maps `(line&1)==cur_parity` from current field, opposite-parity lines from prev field or ELA/YADIF-lite.
**Verdict: good — minor gains.** Matches ld-decode/LM1881/ADV7180 field-ID. Missing only the phase/opposite-alternation continuity cross-check that robust decoders add.
**Correctness:** parity is re-measured per field with only score hysteresis — a confident wrong half-line measurement overrides alternation → one-field vertical bounce/comb (self-correcting). Also: no test exercises parity/weave on the live strip path (TEST11 uses whole-line V-sync so `interlaced_score` never reaches 2).

### S8 — Deinterlace + concealment + NTSC/PAL colour
Three colour paths that must stay numerically consistent: production strip NEON (strip-coherent burst estimate, PAL V-switch decided once/strip, motion-gated 2D vertical comb + quadrature demod + BT.601 pack), scalar `decode_scanline` (per-line burst PLL, live on i8/i16 scan ingest), and ref fallbacks. Deinterlace: BOB default / ELA (3-dir MELA ±2px) / WEAVE / ADAPTIVE (YADIF-lite motion blend). Concealment: SAD motion-compensated field fill. All add 0 ms latency.
**Verdict: good — minor gains.** Motion-gated 2D/PAL-comb + strip-coherent burst is the real-time hardware-decoder tier (ADV7280/TVP5150); FFT Transform-PAL and 3D combs cost a field — wrong trade for FPV (DOCUMENTED ld-chroma-decoder; bwdif/yadif).
**Correctness:** CONFIRMED — scalar `decode_scanline` hard-codes NTSC V-sign to +1 (fm_cvbs_demod.c:813) and ignores `fmcvbs_ntsc_vflip`, which the TBC path honours (:2077); invalidates the set-ntsc-vflip A/B on the i8/i16 ingest path (knob=0 case only). Plus: PAL `pal_even_vsign` re-decided per strip with no continuity (hue pulsing on weak bursts).

### S9 — SHM3 handoff (3-slot ring + per-slot gen-seqlock)
SPSC lock-free mmap: daemon publishes build slot = commit-2-ago, gen-seqlock + release stores + futex; viewer pre-scales the build slot as strips arrive and only scales the tail at commit (overlaps S10 with S5-S8). Pixels are gen-validated; present is full-frame into a HW double-buffer then page-flip (tear-free). Adds sub-ms, not a field.
**Verdict: good — minor gains.** Textbook N=3 + seqlock + futex SPSC (DOCUMENTED kernel seqlock, futex(2); PixelPilot DRM). Pre-staging is ahead of a naive publish-then-scale design.
**Correctness:** two low-impact — the `commit_seq`/`active_slot` reader reread (:1576) does not close its own window (writer stores slot before seq); at most a single-field drop/dup (benign, triple-buffer still holds). And `ovl_gen` (sdr_shm3.h:72) is dead: the 640×16 overlay band is a single unsynchronized buffer rewritten every commit → 1-field top-strip tear when banner/REC is on (invisible in default config).

### S10 — Viewer upscale to 1080p (CPU NEON) + overlay/HUD composite
Header-only one-pass scaler: align-corners bilinear horizontal (vqtbl1q, 4 px/iter) + eighth-phase vrhadd vertical, each source row filtered once into a 2-row cache. HUD sprite cached/re-rasterised on param change, alpha-blended per output row only where it hits, fused in L1 then one WC burst per DMA-BUF. 3-core SCHED_FIFO on the fast path.
**Verdict: good — minor gains.** CPU upscale is forced, not merely chosen: no GPU, the one HW video-blend plane is mutually exclusive with the EW UI, Iris6 is a final-frame post-processor (DOCUMENTED-in-repo offload report §204-208). Stage is bandwidth-bound; a HW scaler saves ~no bus. Sharpen-at-source-then-bilinear is the right order.
**Correctness:** `SHM3_SCALER_SHARP` (sdr_shm3.h:42) is a dead enum with a false "Catmull-Rom horizontal" comment — the daemon writes only SMOOTH/NATIVE2X and no Catmull-Rom exists. Doc/dead-code only.

### S11 — Display / OLED flip / timing
Timing manager sets one fixed OLED mode on analog entry (`DH_TIMING_100_NOM`=100.0015 Hz for both GENLOCK and 100HZ-FIXED; every `timing_set_sync` blanks 20-110 ms so slewing was abandoned). Per-field double-buffered page-flip latches at the next OLED vsync; staging overlaps scale with decode. Result: tear-free 2:2 pulldown of 50 Hz PAL onto 100 Hz; present latency = async vsync wait (0-10 ms) + scanout (~5-10 ms).
**Verdict: good — minor gains.** Zero-copy direct-scanout + double-buffer flip is optimal for a vblank-blind, compositor-less platform; 100 Hz for 50 Hz PAL halves worst-case present wait and is judder-free. The constant-latency genlock pro gear uses needs a non-blanking phase actuator this HW does not expose.
**Correctness:** none in code. NTSC at 100 Hz judders (1.668 ratio) — but that is HW-gated and the user flies PAL (2:2 clean). `fast_flips` window (10500 µs) mis-counts >95 fps bursts — diagnostic only.

---

## 2. Surviving opportunities — ranked

Verdict: ✅ CONFIRMED · ⚠️ MIXED (gain uncertain or implementation caveat). Gains are the verifier-**corrected** values, not the original claims.

| # | Stage | Opportunity | Gain (corrected) | Effort | Risk | Verdict |
|---|-------|-------------|------------------|--------|------|---------|
| 1 | S8 | `decode_scanline` honour `fmcvbs_ntsc_vflip` (:813) | Correct NTSC hue consistency on i8/i16 ingest (knob=0 case) | ready | none | ✅ |
| 2 | S3 | Harden `di*di`/`d2` to int64 (s2_dcf.h:114,177) | Removes UB on clip+large-DC; pure robustness | ready | low | ✅ |
| 3 | S1 | `dmb` after DMA wr-ptr read in hot loops (:2075,:1695) | Closes latent Normal-NC read-reorder window; ~0 cost | ready | low | ✅ |
| 4 | S3 | Defensive remainder clamp at `CP_MAX_SEG` (:2265) | Closes latent stale-output cliff; 0 cost on normal path | ready | low | ⚠️(solid on recheck) |
| 5 | S4 | Cumulative deadline on `ppoll` reap (:2718,:547) | Deterministic worst-case epoch-fail; robustness only | ready | low | ✅ |
| 6 | S10 | Delete dead `SHM3_SCALER_SHARP` + false comment (:42) | Removes misleading contract; no behaviour change | ready | none | ✅ |
| 7 | S7 | Drop dead locals `field_lines`/`vs_flywheel` (:5271,:4909) | Clearer hot fn; no behaviour change | ready | none | ✅ |
| 8 | S10 | Keep `sv_black_probe` off uncached scanout read-back (:640) | Removes ~hundreds of uncached reads/tick from UI thread; jitter | ready | low | ✅ |
| 9 | S7 | Add strip-path parity/weave test (test_fm_cvbs.c) | Closes coverage hole on the live `num_strips=4` path | ready | low | ✅ |
| 10 | **S6** | **Windowed-sinc/cubic resample on the 15.36 MSPS path** (gate at :2107) | **Recovers ~2-3 dB HF luma droop + removes per-phase chroma ripple** | ready* | low | ✅ |
| 11 | S7 | Parity opposite-alternation cross-check (:1701) | Removes occasional single-field vertical bounce/comb | days | low-med | ✅ |
| 12 | S6 | Sub-sample sync phase: dual-edge/matched-filter (:2738) | ~√2 lower per-line phase noise → less horizontal shimmer | days | low-med | ✅ |
| 13 | S8 | Cross-strip/field PAL V-sign continuity (:3074) | Prevents strip-to-strip hue pulsing on weak PAL bursts | days | low | ✅ |
| 14 | S5 | Annotate holes on the full-field recovery path (:3533) | Clean concealment when a 6 ms-seize recovery field spans a hole | days | low | ✅ |
| 15 | S6 | Optional light soft-flywheel blend toward OLS (:2946) | Suppresses residual line-to-line jitter (gate on H-step) | ready | low | ⚠️(seam-step caveat) |
| 16 | S5 | Decode-in-place from bb_ring on contiguous windows (:3223) | ~18 MB/s A55 bandwidth headroom (not latency) | days | low-med | ✅(add post-decode lap guard) |
| 17 | S9 | Close/drop `commit_seq`↔`active_slot` pairing (:1576) | Removes rare 1-field drop/dup; drop route deletes code | ready | low | ⚠️(seqlock route breaks frame-gap counter — use drop route) |
| 18 | S9 | Double-buffer overlay band + delete dead `ovl_gen` (:72) | Removes 1-field overlay tear (banner/REC on); drops dead field | ready | low-med | ⚠️(tear-fix needs ABI bump; delete is free) |
| 19 | S5 | Per-interval hole list to strip decoder (:3227) | 0 today; future-proofs against sub-strip/multiple gaps | days | low | ✅ |
| 20 | S3 | Independent lane-B step cut (:2273) | Edge-case only (A/B DC desync unverified); robustness | ready | low-med | ⚠️(naive min breaks dcf_update advance) |
| 21 | S5 | Multi-field jump in SYNC4 skip path (:3192) | Marginal backlog recovery (~µs); self-corrects today | ready | low | ⚠️(stale post_floor; wrong regime) |
| 22 | S4 | Batch per-packet SEQ_CST fence in `bb_ring_push` (:2555) | Marginal A55 jitter; ~0.02% CPU | days | low | ⚠️(low value; only alongside #16) |
| 23 | S2 | Lengthen IF prefilter [1,1]/2 → short matched FIR (:408) | 0–~1-2 dB threshold ext; may net-negative (chroma/HF loss) | days | med | ⚠️ |
| 24 | S8 | Widen MELA search ±2→±4 (:5717) | Less staircase on shallow diagonals; needs real d=2 output dirs + gate | days | med | ⚠️(mechanism caveat + noise risk) |
| 25 | S2 | Full differential-MRC for M7 10.24M fallback (:1455) | Removes 45° quantization — fallback-only, ~0 live-G3 value | days | low | ✅(low priority) |
| 26 | S7 | BWDIF-ward ADAPTIVE spatial-temporal clamp / cubic (:5796) | Modest diagonal-combing cut at 0 ms; low priority | days | low | ✅(low priority) |
| 27 | S1 | 7-tap half-band FIR for the 7.68M B/W decimator (:1773) | Cleaner luma in FAST B/W only (mode discards chroma anyway) | days | low | ✅(low priority) |
| 28 | **S9/S11** | Wire dead `present_mode` so `SHM3_PRESENT_STRIP` is reachable | **~3-6 ms off top-of-frame rows only** (vsync-quantized, PAL) | weeks | high | ✅(reintroduces tear band; gate off during seize/DUAL drops) |
| 29 | S11 | Auto-select ECO 59.94 Hz for locked NTSC (:875) | Removes NTSC judder; costs +6.7 ms floor; 0 value for PAL user | ready | med | ✅(largely duplicates existing ECO mode) |

\* #10 "ready" is for difficulty but requires **three coordinated edits**, not a one-line gate flip — see §3.

---

## 3. Top improvements overall + concrete next step

**1. S6 — real windowed-sinc kernel on the shipping 15.36 MSPS color path (#10).** The single clear algorithmic gap vs ld-decode on the path that actually ships. Linear interp referenced to the 15.36M grid droops ~-2.4 dB @PAL chroma / ~-3.1 dB @5 MHz luma, and its attenuation varies with per-pixel fractional phase (chroma amplitude ripple ACC cannot correct).
Next step: three edits, not one — (a) extend the Lanczos branch gate `c->fs < 12e6` to cover `fs>=12M` at fm_cvbs_demod.c:2107; (b) **also** extend the `tbc_init_sinc12()` call gate (:3215) so `s_sinc8`/`s_sinc12` are actually built at 15.36M — today they are zero-init, so flipping only the branch gate convolves with a zero kernel → black video; (c) bump `w_pad` to 10 for the `fs>=12M` case (:1887) or the position guard `fpos1 < w_len-7` silently falls back to linear (px_step 1.258 consumes the w_pad=8 margin). Validate: A/B vs linear on a static chart, confirm no A55 per-field decode-time regression.

**2. Color correctness on live paths (#1, #13).** `decode_scanline` NTSC V-sign fix is a trivial `1.0f → (fmcvbs_ntsc_vflip?1.0f:-1.0f)` at :813, zero default-behaviour change. PAL V-sign continuity (#13): carry forward the previous strip's sign when the even/odd burst cross-product is ambiguous (with hysteresis, and tracking the inter-strip line-parity offset — a naive carry inverts strips with different start parity). Next step: ship #1 now; prototype #13 behind the existing color-killer EMA.

**3. The cheap correctness bundle (#2, #3, #4, #5) — one small PR.** `di*di` int64, `dmb` in the two hot loops, `CP_MAX_SEG` remainder clamp, `ppoll` cumulative deadline. All `ready`, all latent/robustness, host-verifiable, no behaviour change on the normal path. Next step: single commit; re-run `test_dcf.c` / `test_fm_cvbs.c`.

**4. S7 — kill the single-field vertical bounce (#9, #11).** First add the strip-path parity/weave test (#9) with a true 0.5H-alternating V-sync synth and a **ground-truth-parity** weave assertion; then add the opposite-alternation cross-check (#11) with an N-field escape hatch so a genuine re-sync still works. Next step: #9 first (it validates #11), both host-only.

**5. Latency — present_mode STRIP (#28) is the only non-blocked lever, and it is risky.** Wire the dead `present_mode` path for a half-field 2-flip subset (not literal per-strip — the 100 Hz / 10 ms refresh trips mid-scanout tear beyond 2 flips/field). Gain is vsync-quantized and top-rows-only, and must gate OFF during the 6 ms seize (~17/s near VTX) and DUAL drops (27-30% of epochs) — i.e. disabled exactly when flying near a VTX. Next step: implement the 2-flip subset behind a runtime toggle, FIELD default; needs a VTX to measure real glass-to-glass and tear rate.

---

## 4. Revised budget if the top items land

Measured baseline (mid-screen ~24 ms): field-complete wait ~9 ms, OLED ~10 ms, viewer scale 1.3-4.2 ms, M7 ~1.2 ms, DUAL backlog ~3-5 ms.

**Latency: essentially unchanged.** The floor (field-wait ~9 ms + OLED scanout ~10 ms) is structural and its reducers (genlock, kill-framing, force-8B) are blocked. The only landable latency change is present_mode STRIP (#28): **top-of-frame rows ~24 → ~18-21 ms** (best case, PAL, outside seize/DUAL-drop); mid-screen and bottom unchanged. ECO-NTSC (#29) *adds* ~6.7 ms and is PAL-irrelevant. So the revised glass-to-glass budget is the same ~24 ms mid-screen, with an optional ~3-6 ms shave on the top strip only.

**Quality: the real gains.**
- Luma: +2-3 dB recovered HF (sharper picture / OSD text after the 3× upscale) and removal of per-pixel-phase chroma-subcarrier amplitude ripple — from #10.
- Stability: less horizontal line shimmer (#12, #15), no strip-to-strip hue pulsing (#13), no occasional single-field vertical bounce (#11), correct NTSC hue on the A/B knob (#1).
- Recovery: clean concealment on 6 ms-seize recovery fields that span a hole (#14).

**Headroom (not user-visible): ~18 MB/s A55 bandwidth + reaper/fence jitter** freed by #16/#22 — relieves the A55 side, does **not** touch the radio-die DUAL ~2-3% real-time shortfall (different processor).

---

## 5. Blocked, and why

| Item | Stage | Why blocked |
|------|-------|-------------|
| Field-rate genlock (ppm/porch phase trim) | S11 | The only change that both lowers **and** makes present latency *constant* (the user's complaint). Triple-blocked: the sole timing HAL is a discrete mode-set that blanks 20-110 ms (no ~15 ppm knob); MMIO/`/dev/mem` policy-denied even to root (no register-poke, no phase sensor); Iris6 likely decouples OLED phase from the DPU. The vblank-sensor prerequisite (`peek_displaying_frame`) is itself an unverifiable symbol with no underlying vblank/TE source. Realized gain today ≈ 0. |
| Kill device 2048 B + ZLP USB framing | S4 | Root cause of the ~27 MB/s cap and ~22k syscalls/s A55 transport overhead. Requires M7-firmware RE of the stock CherryUSB `DEV_WRITE` block loop; not completable or validatable under no-adb/research-only; DWC3 GTXFIFOSIZ/bMaxBurst gating + EP-hang/watchdog risk. |
| Force 8 B DUAL pack mode (kill dup2 ZOH) | S1 | Would restore DUAL **availability** ~43%→~100% of boots (real), but **not** the ~2-3% real-time shortfall (measured on already-clean 8 B boots — mis-attributed). Latch likely in L1C ITCM → LK-time patch; the shipped runtime bw5→4 re-clock empirically fails; live writes near 0x710xxxxx hardfault→watchdog. Device-gated. |
| PLL/FMFB threshold-extension demod | S2 | The documented best-in-class weak-signal FM demod (~2-4 dB, not the claimed 5-7). A sequential per-sample feedback loop at 15.36 MSPS is infeasible on the memory-bound M7/CP (CP already ~87% single-ant, DUAL over real-time) and adds loop-settle latency against a tight budget. Ceiling only. |
| 3D temporal comb / Transform-PAL chroma; QTGMC deinterlace | S8 | Explicitly the wrong trade for live FPV: each costs ≥1 field of latency for static-image quality FPV doesn't benefit from. (The proposed 3D-comb change also targets the wrong buffer — `s_deint_fb`/`s_cc_prev` are post-separation BGRA, not composite subcarrier samples.) |

Rejected opportunities (not in the table): force-8B-as-shortfall-fix (availability only), finer find_step grid (host experiment shows it drops cuts to 0), zero-copy URB into bb_ring (3072≠2048 breaks the ring-tiling + ZLP framing), bound-65536-reads (no real overflow, 65536<98304), YADIF clamp (no-op — `prev_w` is inside its own envelope), progressive 2×-skip (contradicts deliberate 240p-MELA design; also mislabels bilinear as edge-directed), staging 1 s gate (stock pushes are rare; benefit is a transient), shrink SHM 576→480 (demand-paged, ~0 resident saving), collapse GENLOCK mode machinery (load-bearing for ECO V-sign + anti-double-blank), peek-displaying-frame sensor (unverifiable symbol, no vblank source).
