# Changelog

## v10 preview (branch `v10-rebuild`): Rebuilt CVBS Decoder, fp16 NEON, 52 ms Glass-to-Glass

<p align="center">
  <img src="docs/media/v9-vs-v10.png" alt="Same recorded signal decoded by v9.2 (left) and v10 (right)" width="100%"><br>
  <em>Before / after on the same recorded signal: <strong>v9.2 (left)</strong> vs <strong>v10 (right)</strong>.</em>
</p>

| Live on Goggles 3 (R5, strong signal) | v9.2 | first v10 build | v10 now |
|---|---|---|---|
| Decoder time per field | ~11.4 ms | 16.2 ms | **8.0 ms** |
| Video waiting for the decoder | not measured | 13-19 ms | **0.5 ms** |
| Field received → frame ready | not measured | 20-26 ms | **2.6 ms** |
| Glass-to-glass (phone test) | ~70 ms | ~79 ms | **~52 ms** (single antenna) |

<p align="center">
  <video src="https://codeberg.org/yi5/AnalG3N/raw/branch/main/docs/media/latency-240fps-slowmo.mp4" controls muted playsinline width="360"></video><br>
  <a href="docs/media/latency-240fps-slowmo.mp4"><strong>▶ 240 fps slow-motion latency test (full clip, 88 s at 8x slow, muted)</strong></a><br>
  <em>Uncut 240 fps clip: a counter runs from each PC screen flip until the goggle eyepiece follows (11-14 frames, 46-58 ms, over 18 flips).</em>
</p>

- **New decoder (`sdr/cvbs/`, replaces `sdr/fm_cvbs_demod.{c,h}` and `sdr/analog_offline.c`):**
  - One decoder object with no file-scope state. It reads straight from the daemon's ring through a stream view that knows about the radio's RX gaps, and decodes 4 strips per field as soon as each strip's lines arrive. A late last strip closes the field at a deadline instead of costing a whole refresh.
  - Sub-sample H edges with robust per-line levels, a fitted line grid (no per-line tears), voted V sync and field parity, and pause re-anchoring.
  - FM click removal, a Lanczos-4 resampler onto a 640-px line-locked grid, and a 3-line adaptive chroma comb with a notched match test.
  - Colour: burst-referenced colour plus automatic colour control for NTSC and PAL. Saturation defaults to 60 % (`set-sat <pct>`, 0-200). Soft chroma coring and cross-colour suppression at sharp luma steps.
  - Temporal noise reduction on still areas: static-wall noise 2.2 → 1.1 vs v9.2.
  - Scene-cut-aware concealment with per-band motion checks, so a cut no longer shows a stale band from the previous field.
  - `BOB` / `ELA` / `WEAVE` / `ADAPTIVE` deinterlacing on rotating field buffers. Weave combing is about 3x lower than v9.2.
  - Host tests (`sdr/cvbs/test_cvbs.c`: NTSC/PAL, 525i/625i/240p, noise, clicks, holes, pauses, cuts) and an offline capture replay (`cvbs_replay`).
- **Speed (G3 Cortex-A55):**
  - The row renderer (`sdr/cvbs/cvbs_render.inc`) is written once and built for float and for `_Float16`. The line resampler has an fp16 NEON path too, so each instruction handles 8 pixels instead of 4.
  - The daemon picks fp16 when `HWCAP_ASIMDHP` is present (`/proc/self/auxv`). `set-fp16 0|1` switches it live for A/B tests, and the `[perf]` line shows `fp16=`.
  - On one core: render 15.0 → 9.1 ms and resample 4.3 → 3.0 ms per field. Output is about 55 dB PSNR against float, with no brightness or colour shift.
  - Line measurement, resampling and rendering run in parallel slices across the daemon thread and 2 helpers. Field buffers rotate instead of being copied.
- **Radio / USB (`sdr/s2_ap_hook.c`, `sdr/s2_sdr_daemon.c`):**
  - 24 KiB USB TX requests (flag bit 12) let `DUAL` antenna mode keep up in real time on radio boots where it comes up cleanly: concealed rows 23 % → 0, overruns 2-3/s → 0. On about 2 of 3 radio boots DUAL still comes up in the slower `dup=1` layout and falls back to the best single antenna.
  - 6 ms RX-gap fill (`set-gapfill`, adapted from djAI) and a corrected NTSC V sign (default `+1`).
- **Display (`mods/mods/display-hook`, `mods/mods/analog-menu`):** the G3 OLED refresh follows the standard (59.94 Hz 1:1 NTSC, 100 Hz on locked PAL). The `OLED REFRESH` menu row and the 100 Hz user modes are removed.
- **Latency instrumentation & tools:**
  - The daemon `[perf]` line adds `arr2buf_us` (last sample of a field → frame ready) and `q_us` (video waiting for the decoder). `sdr-view.log` adds `[lat] buf2flip_us` / `push_us`.
  - `tools/latency_flash.html` is a random white/black flash page. `tools/video_latency.py` measures glass-to-glass from a phone clip, with cross-correlation, `--pc-box`, and timestamps scaled back to real time for slow-motion clips.
- The binaries still report version `9.2.0` until the v10 release bump.

## License change: MIT -> GPL-3.0-or-later

- AnalG3N is now licensed under **GPL-3.0-or-later** (`LICENSE`). Earlier releases remain available under MIT.
- The original OpenDJI MIT notice (`Copyright (c) 2026 LAP87`) is preserved in `LICENSE.MIT` and `mods/LICENSE`; unmodified OpenDJI files keep their MIT headers, and modified files note that they contain MIT code.

## v9.2.0 (624 MHz CP 15.36 MSPS DSP Offload, 0-Stall L1C2 Fix, Native SHM3 Scaler, Color/Concealment Upgrades & tchomes/HaloG3N Integration)

- **Sparrow2 624 MHz CP Cortex-M7 DSP Offload & 0-Stall L1C2 Fix (Goggles 3, `sdr/s2_cp_hook.c`, `sdr/s2_ap_hook.c`, `sdr/s2_rf_switch.sh`, `TEST21`):**
  - Offloaded the `[1,1]/2` complex IF prefilter and 15.36 MSPS FM / dual-antenna 360-MRC discriminator onto Sparrow2's idle 624 MHz CP core (`s2_cp_hook_g3.bin`, `<= 6,912 B` ITCM hole at `0x0006e500`), doubling usable analog baseband bandwidth and keeping AP free for USB 3.0 TX with zero overruns (N3 cleanly falls back to AP 10.24 MSPS).
  - Applied a surgical 1-word L1C2 patch (`0x730572e4 -> 0xbf00bf00` in `sdr/s2_rf_switch.sh`) eliminating the periodic 6 ms RX DMA stalls at their hardware source (`events=0`).
  - Added blank-free fixed-timing OLED presentation with `GfxBeginUpdate`/`GfxEndUpdate` EW render gating (`mods/mods/display-hook/display_hook.c`), `SCHED_FIFO` real-time scheduling, pipelined `g_spec_req` USB epochs, H-step strip re-anchoring, field-aligned TBC resync windows, and BT.601 PAL vertical framing.
- **Native-Resolution 3-Slot SHM v3, One-Pass NEON Scaler & Staged Back-Buffer Presentation (adapted from [tchomes/HaloG3N](https://codeberg.org/tchomes/HaloG3N)):**
  - Added lock-free 3-slot native-resolution shared memory (`mods/mods/sdr-view/sdr_shm3.h`, `640x480` NTSC / `640x576` PAL + `640x16` overlay band) and one-pass AArch64 NEON filtered scaling (`mods/mods/sdr-view/sdr_scale.h`), removing the legacy `640x360` intermediate downscale and BOB half-line parity bounce.
  - Added staged `FIELD` back-buffer pre-scaling (`odji_display_hook_flip_gen()`, `odji_display_hook_stage_back()`, `video_stage_rows()`) so strips 0..2 scale into the off-screen 1080p OLED buffer while strip 3 arrives, keeping 0% tearing and 0% panel blanks.
  - Added `SCALE` row in `ANALOG FPV` menu (`FULL 1080` smooth 2.25x default, or crisp `NATIVE 2X` 1280x960 on NTSC 4:3; `scale_mode=` / `set-scale`).
  - Hardened `mod_sdr_view.so` against black flashes during live video (`g_video_live` + 500 ms hold + `sv_pre_push()` SHM3 fallback, blocking HUD mutex during blit, `+-1 dB` RSSI hysteresis, and `<= 50 Hz` housekeeping deferral).
- **Color Demod Stability, Gap Concealment & Blanking-Line Guard (adapted from [tchomes/HaloG3N](https://codeberg.org/tchomes/HaloG3N), `sdr/fm_cvbs_demod.{c,h}`, `TEST22..TEST25`):**
  - Added >60-degree burst phase outlier rejection, stateful peak-hold/hysteresis color killer (`tbc_sat_ema` / `tbc_acc_ema` / `tbc_color_on`), rate-limited `click_rate` rise, chaos-row half-saturation previous-field chroma hold, and identity/3-tap LPF skip to eliminate grey horizontal bands during brief RF blips (`TEST23`).
  - Added per-row validity tracking (`row_ok[]`), blanking-line black-band filtering (`vbi=`), and motion-compensated missing-row concealment (`fm_cvbs_conceal_field()`, `conceal=0|1`, `set-conceal`) with a zero-cost fast path when all rows are clean (`TEST24`, `TEST25`).
- **Daemon Housekeeping, Single-Source Versioning, CRLF-Safe Installer & Host Tests (adapted from [tchomes/HaloG3N](https://codeberg.org/tchomes/HaloG3N)):**
  - Offloaded `analog.status` sysfs thermal reads and `/data` atomic renames to a low-priority futex-woken `aux_worker_main()` thread; applied forced `NTSC`/`PAL` standard immediately before initial lock; wired `sdr/sdr_command_reader.h` (including honoring `set-mode digital` during auto-scan) and `sdr/sdr_gain.h` directly into `s2_sdr_daemon.c`.
  - Added single-source `mods/analg3n_version.h` (`9.2.0`) feeding `analog-menu` (including SDR daemon version-mismatch warning in `VERSION`), `s2_sdr_daemon` (`--version`, startup banner, `version=` in `analog.status`), `sdr-view` / `display-hook` logs, `installer/payload/VERSION`, and `/vendor/odji/VERSION` (`installer.py --status`).
  - Added `.gitattributes` and `push_payload_file()` LF normalization in `installer/installer.py` to prevent Windows CRLF checkouts from breaking on-device shell scripts, plus host test suites (`installer/tests/test_installer.py`, `sdr/test_canvas_resolution.c`, `sdr/test_sdr_command_reader.c`, `sdr/test_sdr_gain.c`, `mods/mods/switch-aircraft/test_switch_aircraft.c`).

## v9.1 (Native 1080p G3 Analog HUD, Live Customization Menu, Double-Buffered OLED Flip & SD DVR)

- **Native 1080p Goggles 3 Analog HUD (`mods/mods/sdr-view/g3_analog_hud.h`, `mods/mods/sdr-view/sdr_view.c`):**
  - Added a single-pass SDF-rendered 1080p HUD in `mod_sdr_view.so` with live goggles battery telemetry (`libew_gls.so`), active antenna paddles / X-patches, slanted signal bars, channel/mode pill, and pulsing `REC` indicator. The top debug bar is now hidden by default.
- **`ANALOG HUD` Customization Menu (`mods/mods/analog-menu/analog_menu.c`):**
  - Added a dedicated page with a large live preview and `16:9` / `4:3` OLED position map: `HUD SIDE` (`RIGHT` / `LEFT` / `OFF`), `HUD LAYOUT` (`G3 BAR` / 4:3 `SIDE MIDDLE`), 4 fonts (DJI Italic, Clean Sans, Tactical, Retro Pixel), 4 sizes (`80%-135%`), 8 color palettes, and the `TOP DEBUG BAR` toggle. Replaces the `4:3 ANTENNA HUD` row; existing `ant_hud=` settings are migrated.
- **Hardware Double-Buffered OLED Flip (`mods/mods/display-hook/display_hook.c`):**
  - Added true page-flipping (`odji_display_hook_push_flip()`) and stabilized OLED genlock on unlocked / snow frames.
- **Pipeline & DVR Fixes (`sdr/fm_cvbs_demod.c`, `sdr/s2_ap_hook.c`, `sdr/s2_sdr_daemon.c`):**
  - Hardened TBC pause propagation (3 ms + 6 ms + ring-wrap), guarded 240p cameras in `WEAVE` / `ADAPTIVE` deinterlacing, reduced M7 dual-antenna MRC block overhead (`blk=1280`), fixed a `>16 KB` `analog.cmd` stall, and routed DVR output directly to `/mnt/media_rw/sdcard0/DCIM/AnalG3N`.

## v9.1 (10.24 MSPS 3:2 Dual-Ant MRC, 4-Mode Deinterlacer, Vertical-Lock Fixes & 4:3 Side Antenna HUD)

- **10.24 MSPS 3:2 Complex-Interpolated Color Pipeline & Half-Updated DMA Beat Fix (`sdr/s2_ap_hook.c`, `sdr/fm_cvbs_demod.{c,h}`, `sdr/s2_sdr_daemon.c`, `TEST19` & `TEST20`):**
  - Replaced the 15.36 MSPS color loop with a zero-spill, 32-byte-aligned `LDMIA` 3:2 complex-interpolated FM discriminator (`m7_fm_32_asm`) at 10.24 MSPS (`24.04 dB` NTSC/PAL PSNR, `45-49 FPS` live on Goggles 3 with `0` overruns, `0` resyncs, and `0` dropped fields; `s2_ap_hook_g3.bin = 16,103 B`, `s2_ap_hook.bin = 15,801 B`).
  - Added `detect_dual_dup2()` and dedicated 16 B/sample phase-invariant `dup2=1` MRC loops (`m7_fm_32_asm` and `m7_fm_dual_coh_decim2_asm`) to handle half-updated `RXDFE` 2-antenna DMA beats cleanly, eliminating 12-15 FPS stuttering, 1/8-screen vertical jumps, and lower-third black bars.
  - Fixed ring-wrap sync boundaries, V-sync anchor locking (`ancA = 0.00L`), and discontinuity recovery (`fm_cvbs_notify_discontinuity()`).
- **Selectable 4-Mode Deinterlacer with Half-Line Interlace Parity (`sdr/fm_cvbs_demod.{c,h}`, `mods/mods/analog-menu/analog_menu.c`, `TEST18`):**
  - Added true half-line interlace parity detection (`NTSC 525i`, `PAL 625i`, `240p`) and an in-goggles `DEINTERLACE` selector: `BOB` (fastest), `ELA` (3-direction edge-directed diagonals), `WEAVE` (full static detail), and `ADAPTIVE` (motion-adaptive YADIF-lite: sharp static detail + zero motion combing, zero extra latency).
- **Hideable Top Info Bar & 4:3 Side Antenna Visual (`mods/mods/analog-menu/analog_menu.c`, `sdr/s2_sdr_daemon.c`, `mods/mods/sdr-view/sdr_view.c`):**
  - Added `TOP INFO BAR` (`SHOW` / `HIDE`, `banner=0|1`, `set-banner`) to hide the 16 px top telemetry bar for unobstructed edge-to-edge analog video.
  - Added `4:3 ANTENNA HUD` (`OFF` / `LEFT` / `RIGHT`, `ant_hud=0|1|2`, `set-ant-hud`): draws a live Goggles 3 antenna schematic (`A2`/`A3` paddles + `+` MRC bridge + `R0`/`R1` internal patches, 6-bar signal meters, channel/RSSI or flashing `REC mm:ss`) strictly inside the unused 4:3 pillarbox, automatically hidden in `16:9` and cleanly cleared on layout switches.

## v9.1 (4-Strip Quarter-Field Beam-Racing & G3-Gated OLED 100 Hz / VSync Genlock)

- **4-Strip Quarter-Field Beam-Racing (`sdr/fm_cvbs_demod.{c,h}`, `sdr/s2_sdr_daemon.c`, `mods/mods/sdr-view/sdr_view.c`):**
  - Generalized `fm_cvbs_decode_strip_tbc_i8()` to support **4-strip quarter-field decoding** (`72` PAL / `60` NTSC lines per strip → `~5.0 ms` PAL / `~4.17 ms` NTSC RF wait instead of `~10.0 ms` / `~8.34 ms`), with 2-line top & bottom overlap for zero-seam 2D PAL comb & vertical post-processing (`33.65 dB` vs full-field TBC, bit-exact 4-band canvas & OLED blitting).
  - Anchored strip sync-slicing threshold to measured per-line back-porch & sync height (`tbc_frame_blank - 0.37 * tbc_frame_sync_h`) so solid-black or solid-white quarter-strips (night scenes / flash latency tests) stay rock-solid locked.
  - Updated `s2_sdr_daemon` & `mod_sdr_view` to stream and 3-core NEON-blit quarter-height (`90` canvas / `270` OLED) dirty bands (`~0.65–0.9 ms` per strip!) and tag SHM flags with live `NTSC` + `field_end` markers.
- **Hardware Capability-Gated OLED Refresh & VSync Genlock (`mods/mods/display-hook/display_hook.c`, `mods/mods/analog-menu/analog_menu.c`):**
  - Strictly gated to **DJI Goggles 3 (`e3t_zv902`)** dual 100 Hz micro-OLED panels (`odji_display_hook_has_100hz()`); **DJI Goggles N3 (`e3t_zv300`)** 60 Hz LCD hardware is explicitly excluded (never issues VOP timing ioctls and hides the `OLED REFRESH` row from the Cascade Menu!).
  - Added **`OLED REFRESH`** setting in `ANALOG FPV` (G3 only): **`100HZ GENLOCK`** (default: phase-locks OLED VSync ~1.6 ms after strip completion using live-verified factory VOP micro-steps `0x770` / `0x78d` / `0x775` for PAL), **`100HZ LOW-LAT`** (fixed `100.00 Hz`), and **`60HZ ECO`** (lower OLED power usage, with `59.94 Hz` 1:1 NTSC Genlock via `0x77f` / `0x780` / `0x77d` and `60.00 Hz` `0x796` for PAL).
  - Saves factory idle timing (`0x7db`) on Analog entry and automatically restores it on exit back to stock DJI O4 or shutdown; runs VSync monitoring on a dedicated zero-idle-CPU background worker thread so live video blitting is never blocked.

## v9.0 (AnalG3N Rebrand & End-to-End Low-Latency Video Pipeline Rework)

- **Rebrand to `AnalG3N` (**Anal**og + **G3** + **N**3):**
  - Rebranded UI, mixed-case 5×7 OLED bitmap fonts (added full lowercase `'a'..'z'` glyphs across `analog_menu.c`, `sdr_view.c`, and `s2_sdr_daemon.c` so `AnalG3N` always renders in mixed case), 7 OLED wallpapers (`analg3n_*.jpg`), Analog DVR output (`/sdcard/DCIM/AnalG3N/AnalG3N_XXXX.avi`), `tools/g3_mirror.py` (`AG3N` mirror protocol + OLED keep-awake), installer (`v9.0`), and repository links to [`https://codeberg.org/yi5/AnalG3N`](https://codeberg.org/yi5/AnalG3N).
- **Complete end-to-end low-latency video processing rework (Sparrow2 M7 → USB3 → `s2_sdr_daemon` → `fm_cvbs_demod` → `mod_sdr_view`):**
  - **Sparrow2 Cortex-M7 (`sdr/s2_ap_hook.c`):** Replaced `8 × 32 KiB` (`2.13 ms`/slot) async TX ring with **`32 × 8 KiB` (`0.533 ms`/slot)** + contiguous multi-slot coalescing (up to `32 KiB` per DWC3 transfer), added zero-wait warm-DMA header emission via continuous `g_warm_mean_abs` tracking, lowered DMA polling granularity to `512` samples (`33 µs`), and enabled multi-field streaming epochs (`s2_ap_hook_g3.bin`: `15,583 B <= 16 KiB`; `s2_ap_hook.bin`: `13,815 B`).
  - **Rolling Half-Field Beam-Racing TBC & AArch64 NEON demod (`sdr/fm_cvbs_demod.{c,h}`):** Added `fm_cvbs_decode_slice_tbc_i8()` for seamless top/bottom half-field beam-racing (`~10 ms` PAL / `~8.3 ms` NTSC per slice, automatic 6 ms DMA-pause dropout recovery), replaced 172,800 scalar divisions/frame in the 4:3 scaler with fused AArch64 NEON `vld4q_u32`/`vst3q_u32` band blitting (`fm_cvbs_blit_band_640x360_aspect`), removed duplicate LM1881 duty scans, cached circular-phase lock parameters (~26× fewer trig evals), parallelized line analysis across 3 cores, and vectorized `tbc_pp_chaos_slice()` in NEON.
  - **Zero-queue USB3 streaming daemon (`sdr/s2_sdr_daemon.c`):** Eliminated the 2-slot blocking field FIFO (`+25–45 ms` stale queue latency) in favor of a **1 MiB lock-free circular baseband ring** fed live on every `2048 B` (`133 µs`) async USB3 URB completion with sample-accurate wakeups and cross-process `SYS_futex(FUTEX_WAKE)` notifications to `mod_sdr_view`.
  - **3-Core NEON dirty-band OLED presenter (`mods/mods/sdr-view/sdr_view.c`):** Replaced `usleep(1000)` polling with cross-process `SYS_futex(FUTEX_WAIT)` (`< 30 µs` wakeup), added 64-byte ABI-compatible `dirty_y0`/`dirty_y1` SHM fields, and parallelized the 3× NEON upscale + write-combining DMA-BUF blit across 3 persistent threads restricted to only the active dirty half-field band.

## v8.0–v8.2 (Goggles 3 Permanent Analog FPV, QoL Suite, Screen Mirror & One-Click Installer)

- **Goggles 3 `v8.0` real-time Analog FPV stack (`e3t_zv902`, fw `01.00.1600`):**
  - **Cortex-M7 overlapped USB3 TX + warm DMA + zero-spill Thumb-2 loop (`sdr/s2_ap_hook.c`):** Added zero-wait-state 6×6 ITCM atan2 LUT (`sdr/atan2_6x6_itcm.h`), hand-scheduled `m7_fm_loop4_asm`, continuous warm RXDFE DMA, and overlapped bulk TX (`s2_ap_hook_g3.bin` `15,996 B <= 16 KB`, `0` overruns).
  - **Global full-field TBC + AArch64 NEON demod + static-only zero-ghosting TNR (`sdr/fm_cvbs_demod.{c,h}`, `sdr/s2_sdr_daemon.c`):** Added full-field time-base correction, 2D PAL delay comb, coherent frame burst lock, selective 2D median dropout concealment, RF-blip luma calmer, `QUALITY COLOR` / `FAST B/W` / `RAW CLR` modes, and `4:3` / `16:9` aspect switching. Live G3 benchmarks: `~37 FPS` PAL / `~44 FPS` NTSC (`QUALITY COLOR`) and `~43–45 FPS` PAL / `~52–55 FPS` NTSC (`FAST B/W`).
  - **Native UI & Switch Aircraft integration (`mods/`):** Added `mod_switch_aircraft.so` (`Status -> Switch Aircraft -> "Analog FPV"`), full-screen 3× NEON video blit + modal RF popups in `mod_sdr_view.so`, mutex-protected SDR pre-push slot in `mod_display_hook.so`, 7-row live quick drawer in `mod_analog_menu.so`, and 4-flag + 5-arg GOT/PLT input suppression in `mod_input_guard.so`.
  - **Reboot-persistent `/vendor/odji/` boot hook (`sdr/odji_boot.{c,sh}`, `sdr/odji_uninstall.sh`, `sdr/test_dlopen_gps.c`):** Freestanding `-nostdlib` AArch64 boot trigger (`b.so`, `4,048 B`, zero `DT_NEEDED`) hooked via a single reversible 18-byte `DT_NEEDED` slot in `/vendor/lib64/gps.default.so` (`0` `/system` writes, `0` SELinux AVC denials in `u:r:dji_services:s0`, self-healing black-screen watchdog).
  - **Cross-platform One-Click Installer & 4-Tier Recovery (`installer/`):** Automated USB-C/OTG detection, DUML firmware check + ADB root activation, stock backup, live `dlopen()` pre-flight verification, reproducible `build_payload.sh`, prebuilt MIT open-source payload, and interactive `[1] Uninstall` / `[2] Reinstall/Repair` / `[3] 4-Tier Emergency Backup Restore` (including bit-exact 18-byte inverse reconstruction) / `[4] Status` menu.
- **Multi-route analog RX with antenna diversity and combine:** `analog_routes.c/.h` select route and antenna per band, scan candidates and match them against the measured signal; the daemon uses the same table for its 5.8 GHz analog path. `fm_s8_ap.h` adds the FM-S8 phase LUT (max error 1.07 codes). Host tests: `analog_routes` and `FM-S8 AP` both pass; `analog_matrix.sh` measures the route/antenna matrix on hardware and writes the CSVs under `findings/sdr/`.
- **`odji-mods` control plane:** `mods/host/odji_ctl.py` and `odji_tui.py` drive a 21-mod manifest (`mods/manifest.toml`) with risk level, device applicability, dependencies and host helpers; commands cover list/status/doctor/enable/disable/install/uninstall/start/stop/apply/logs/adapters plus persistence install. 19 offline tests run against a fake adb device.
- **Firmware census:** `findings/sdr/sparrow2-firmware-map.md` (core image census, memory map, per-core module inventory, L1C band table, TXDFE register interface, `pwr.bin` decoding, IPC queues) and `findings/sdr/sparrow2-g3-live-surface-scan.md` (live G3 census: on-unit images vs offline corpus, `SDRH` blobs, host SoC and partitions, efuse window behaviour, LK console/fastboot surface).

- **Offline analysis of Goggles 3 Sparrow2 radio firmware containers (TBIE family):**
  - Documented the full `IM*H` v2 scheme end-to-end: per-file `scramble_key_encrypted` unwrap, payload AES-128-CTR (zero nonce, big-endian counter, single cipher across chunks), self-verification via `plain_cksum` + SHA-256 `payload_digest` — G3 `1400` radio set passes 5/5 images / 7 chunks.
  - Key hierarchy as visible in the headers: fourcc family tag, product-generation tag, per-file content key. G3 and N3 builds carry different generation tags for checksum-identical plaintext (controlled comparison on the `scp` image).
  - Plaintext inventory of the G3 `1400` radio firmware (`ap`, `cp`+`CP2`, `dsp`, `l1c`+`L1C2`, `scp`) — including the first Sparrow2 SCP firmware image — enabling G3↔N3 radio diffs and offline analysis of future G3 releases (RX-side, static).
  - Release lineage inventory (`01.00.0029`–`1300`): 236 unique radio images across 7 releases, including per-release radio `bootloader` (LK stage); each vendor image retains up to ~10 radio-firmware generations.
- **Live over-the-air analog FPV video decode on DJI Goggles 3 (`5805 MHz` A4 NTSC):**
  - Integrated `sdr/fm_cvbs_demod.c` into freestanding static ARM64 `sdr/s2_sdr_daemon.c` (`105,768 B`, zero libc/libm), automatically rendering decoded 640×360 NTSC/PAL video into `sdr-canvas.bin` when H-sync locks (falling back to FFT/waterfall otherwise).
  - Calibrated `fm_cvbs_demod.c` for real over-the-air VTX signals (`hsync_locked`/`missed_hsync` PLL acquisition gate, `0.5*(sync_avg + blank_avg)` plateau midpoint slicing, burst color-killer window `0.014..0.16`); host suite passes (`25.02 dB` PSNR @ `242 fps`, `ALL PASS`).
  - Live-verified `CMD_IQ_STREAM_RAW` (`cmd=13`) at **`25.52 MB/s`** (`8 MiB` in `313.5 ms`), added 35 ms post-lock RFIC settle delay in `tune_5g_sync()`, documented G3 4-chain `RXDFE0..3` 5.8 GHz reception, `bw=4` 2-ant ZOH vs 1-ant packing, and O4 idle `~51 ms ON / 60 ms OFF` duty cycle.
- **Goggles 3 (`e3t_zv902`, fw `01.00.1400`, build `32055`) full live Sparrow2 SDR support:**
  - Added `-DTARGET_G3_1400` build (`s2_ap_hook_g3.bin`), G3 AP/L1C symbol & Band 4 (`5470.5–5969.5 MHz`) patches, auto-detection in `sdr/s2_ap_bringup.py` & `sdr/sparrow2_lk_dump.py`, and target-agnostic `CMD_RESTORE_DIGITAL` (`cmd=14`) in `s2_ap_hook.c` / `s2_sdr_daemon.c`.
  - Fixed Windows `libusb-win32` `MI_04` endpoint selection (`tools/root/adb_enable.py`, `tools/duml/duml/transport.py`) and cross-platform `LkConsole` in `sdr/sparrow2_lk_dump.py`.
  - Verified live on G3 from Windows + WSL2: `27.47 MB/s` USB 3.0 bench, `92–163 ms` R1/R4/R8 lock, `15.36`/`30.72 MSPS` `RXDFE2/3` I/Q capture, 47-ch scan, `OSDR` canvas, and `<100 ms` digital restore.
- **Repository cleanup & English standardization:**
  - Promoted the Sparrow2 SDR stack to top-level [`sdr/`](sdr/README.md).
  - Distilled ~225 research notes into 20 authoritative English documents under [`findings/`](findings/README.md).
  - Pruned unused/one-off scripts, precompiled binaries, internal handoff/agent files, and raw flight logs; kept only ADB root, `safe-restore`, `duml`, and the active UI/SDR mod stack.
- **Sparrow2 L1C / RXDFE & FM-CVBS demodulator:**
  - Decoded L1C `bw_code -> MSPS` table (`0x47670`), `RXDFE_DUMP_CTRL` (`0x71202e64`), and `g_link_ctx` (`0x20052a18`).
  - Added zero-copy `CMD_IQ_STREAM_RAW` (`cmd=13`) in `sdr/s2_ap_hook.c`.
  - Added freestanding NTSC/PAL FM-CVBS demodulator (`sdr/fm_cvbs_demod.c`, host-verified up to `24.96 dB` PSNR / `169.1 fps` @ `15.36 MSPS` and `411.0 fps` @ `7.68 MSPS`).

## v0.1.0 (2026-12-06)

- **Sparrow2 radio die opened on retail N3 (`fw 01.00.0900`):**
  - `gpio0` reset → BootROM `2ca3:0040` → `usbfs`-only `die_probe` `brload` → LK `18d1:d00d` (`eagle-fpga`) and `/dev/ttyS1` interactive console.
  - All 6 Sparrow2 firmware images (`lk`, `scp`, `dsp`, `l1c`, `cp`, `ap`) decrypted live to plaintext (`1.77 MB`).
  - Volatile AP hook (`usb0bulk10`, up to `27.37 MB/s`), `15.36/30.72/61.44 MSPS` 2×2 MIMO `RXDFE2/3` I/Q capture, and Band 4 expansion (`5470.5–5969.5 MHz`).
  - `s2_sdr_daemon` 47-channel 5.8 GHz scanner, `<100 ms` `DIGITAL <-> ANALOG` switch, and `mod_sdr_view.so` / `mod_analog_menu.so` v0.3.0 UI bridge.
- **Root & safe-restore tooling:**
  - N3 `fw 0900` `dji_blackbox` `19/31` RCE client, `sys_perf` hook armer, and G3 `fw 1400` session ADB enabler.
  - 9-gate `safe_restore.py` and `rescue_die.py`.
- **MIT `odji-mods` framework:**
  - `libodji_loader.so` (`flock` crash guard, render health) + `analog-menu`, `sdr-view`, `display-hook`, `menu-inject`, `input-guard`.
