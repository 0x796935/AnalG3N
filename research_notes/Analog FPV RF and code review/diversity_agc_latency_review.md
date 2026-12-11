# Analog FPV diversity, gain control and low-latency display: references and review of the OpenDJI-Analog receiver loop and display path

Scope: (1) how analog FPV receivers and close projects pick antennas, (2) how SDR receivers avoid gain hunting, (3) published analog goggle latency and how digital-panel goggles show analog, (4) related open projects, chiefly the djAI fork, (5) review of the user's daemon and display code against those references.

Reference sources were read from shallow clones under `/private/tmp/claude-501/s/009525546031/scratchpad/refsrc/` (read only, nothing built or run):
- SkinyShark/djAI `main` @ e5e420b (2026-12-11)
- sheaivey/rx5808-pro-diversity `develop` @ 2e64276
- f4exb/sdrangel `master` @ adc88360
- ExpressLRS/Backpack `master` @ 6883c5f

User code was read at the working-tree state of 2026-12-11. That state has uncommitted changes, so the line numbers below refer to the working tree, not HEAD f2560dc.

## Diversity: how analog receivers choose and switch antennas

### Takeaway
Classic analog diversity runs two complete receivers all the time. It switches a video mux on an RSSI difference with a small hysteresis and a short persistence time, so checking the other antenna costs nothing. The closest SDR equivalent, djAI, switches chains inside the M7 without stopping the DMA. It uses envelope levels with a rest time after each switch, ratio hysteresis, and periodic looks that back off from 2 s to 32 s. Premium modules (RapidFire, Fusion) are documented only as "fusing" or reconstructing the image. None of these designs pause the video to look at other antennas, which the user's "4 ms blitz" does.

### Cited Findings
- rx5808-pro-diversity reads both receivers' RSSI every cycle and maps each to 0-100 %. It switches only when the difference is at least `DIVERSITY_HYSTERESIS` = 2 (%) and the same receiver has stayed better for `DIVERSITY_HYSTERESIS_PERIOD` = 5 ms. The timer resets whenever the difference falls below hysteresis or the "best" receiver changes. Code: `src/rx5808-pro-diversity/settings.h:145-149`, `src/rx5808-pro-diversity/receiver.cpp:136-176` — [rx5808-pro-diversity receiver.cpp](https://github.com/sheaivey/rx5808-pro-diversity/blob/develop/src/rx5808-pro-diversity/receiver.cpp), [settings.h](https://github.com/sheaivey/rx5808-pro-diversity/blob/develop/src/rx5808-pro-diversity/settings.h)
- In rx5808-pro-diversity the switch is a plain GPIO write to the video mux (`setActiveReceiver`). Nothing aligns it to vertical blanking, so a switch can land mid-line or mid-field. It is cheap only because both receivers are already demodulating. — [receiver.cpp](https://github.com/sheaivey/rx5808-pro-diversity/blob/develop/src/rx5808-pro-diversity/receiver.cpp)
- In djAI's M7 hook, "switch diversity" over the four chains rewrites the RXDFE chain mask while the DMA runs. The comment says "The DMA keeps running: the sample timeline is not broken, a switch costs one phase step", and also that "only one chain fits the M7 budget". Code: `sdr/s2_ap_hook.c:1772-1779` — [djAI s2_ap_hook.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_ap_hook.c)
- djAI's switch rules (`sdr/s2_ap_hook.c:2225-2265`):
  - Rest time after each switch is 30 ms (100 ms in test mode), set by `g_div_hold_c`.
  - A chain that has never been seen gets one look.
  - It switches when another chain is known to be clearly better (`env*4 < best_env*3`, i.e. the current chain is below 75 %).
  - It switches when the current chain fades below 60 % of its slow average (`env*5 < slow*3`) and a better chain is known.
  - Optional periodic looks start at 2 s and double up to 32 s while the other chains are "far worse".
  - Its own comment warns that periodic looks "cost 4 ms on a possibly much weaker chain (a visible noise band), so they are optional".
  - Source: [djAI s2_ap_hook.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_ap_hook.c)
- djAI's daemon still has a probe sweep, but each probe decodes a full field with a separate demodulator, so the live ring is never touched ("Isolated 4-chain antenna diversity probe (never pollutes live g_bb_ring!)"). The score is picture-based: H-sync×4 + V-sync×180 + colour×2, minus a click penalty and a clip penalty, plus a level term capped at 750/8. The code notes that with a strong signal, picture score alone "picked one of them at random, often a weak one with no fade margin". Code: `sdr/s2_sdr_daemon.c:5076-5113` — [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)
- Commercial modules, from search snippets only. The manufacturer pages returned 403/503 to the fetcher, so treat these as unverified:
  - The ImmersionRC rapidFIRE manual says it "fuses" the images from the two receivers, digitally reconstructs the image with no added latency, and keeps a "classic Diversity" mode.
  - Firmware notes mention a "Sync Lock" time setting that was later removed and defaulted to short.
  - A forum user reports that diversity mode does not need sync lock.
  - Sources: [ImmersionRC rapidFIRE page](https://www.immersionrc.com/?p=5781), [rapidFIRE manual (manuals.online)](https://manuals.online/immersionrc/other/rapidfire/user-manual/1rizi), [IntoFPV thread](https://intofpv.com/printthread.php?tid=15043)
- The TBS Fusion manual (search snippet) lists a full-reconstruction mode and a "traditional diversity mode with no reconstruction" as a "fallback for cameras that cause problems". It also says that, because of the image processing, Fusion does not need two identical antennas. — [TBS Fusion manual (manuals.online)](https://manuals.online/team-blacksheep/control-unit/tbs-fusion/user-manual/1jmqt), [TBS Fusion manual PDF](https://hobbymania.com.ua/file/TBS_FUSION.pdf)
- ClearView sources disagree:
  - The Iftron ClearView Racing manual (search snippet) says it is not a diversity receiver and works best with the same antenna type on both connectors.
  - Mikrokopter's wiki makes vendor-style claims that it removes glitches, fades and "horizontal tearing".
  - A third-party blog calls it "true diversity".
  - Sources: [Mikrokopter ClearViewRacing wiki](https://wiki.mikrokopter.de/en/ClearViewRacing), [uavmodel blog (low reliability)](https://blog.uavmodel.com/?p=3632)
- ExpressLRS Backpack only tunes channels on its VRx modules (rapidFIRE, Fusion, SteadyView, RX5808, HDZero, Skyzone). It does not implement diversity. The SteadyView driver has `ModeMix` and `ModeDiversity` and sets `ModeMix` at init. Code: `src/steadyview.h:37-38`, `src/steadyview.cpp:20,44-61` — [Backpack steadyview.cpp](https://github.com/ExpressLRS/Backpack/blob/master/src/steadyview.cpp)
- Diversity-receiver patents (general background) note that "switching can cause discontinuities in the presentation of the video" and use comparator hysteresis to stop "churning". — [US patent 7792221](https://image-ppubs.uspto.gov/dirsearch-public/print/downloadPdf/7792221), [US patent 4756023](https://image-ppubs.uspto.gov/dirsearch-public/print/downloadPdf/4756023)

### Inferences
- Every open design that switches does so from a measurement it already has (parallel RSSI, or the envelope of the running chain). The other chains are examined rarely and with backoff. The user's blitz instead stops the live stream to examine all four, and it is retriggered by a quality threshold that pure noise always meets.
- None of the open references aligns switches to vertical blanking. djAI accepts "one phase step". With a TBC/strip decoder, a mid-field switch costs at most a few lines, while a probe that pauses the stream costs whole fields.
- Combining (MRC) on one SDR needs both chains' samples. djAI explicitly concluded that only one chain fits the M7 budget. The user's DUAL fallback notes reached the same result (overruns, dup=1, radio drops).

### Gaps
- No primary technical description of how RapidFire or Fusion fuse the images (frame-level, line-level, or sync-based) or whether they switch in blanking. Manufacturer pages and manuals returned 403/503.
- I did not verify the ClearView 2.0 architecture or its "combining" claim from a primary source.

## AGC: how SDR and analog receivers avoid gain hunting

### Takeaway
FM video receivers barely need gain control: the demodulator ignores amplitude, so gain only has to keep the ADC out of clipping and above quantisation. Good loops therefore use a wide dead band (wider than one gain step plus measurement noise), react quickly only to clipping, rise slowly, wait for a reading at the new gain before deciding again, and freeze (gate) when no signal is present. djAI's revision of the same Sparrow2 AGC does most of this.

### Cited Findings
- SDRangel `MagAGC` (`sdrbase/dsp/agc.cpp:113-173`):
  - It normalises by a moving average of |x|².
  - With a threshold enabled, the gain opens only after `m_gate` samples above threshold and holds for a `m_stepDownDelay` grace period.
  - It ramps up and down with a `smootherstep` over `m_stepLength`.
  - It returns 0 (closed) below threshold instead of chasing noise.
  - Source: [SDRangel agc.cpp](https://github.com/f4exb/sdrangel/blob/master/sdrbase/dsp/agc.cpp)
- SDRangel's ATV (analog TV) demodulator uses the same AGC as AM, averaged over "two full images" (`m_ampAverage.resize(m_samplesPerLine * m_nbLines * 2)`). Black and white levels are updated from per-frame min/max. Code: `plugins/channelrx/demodatv/atvdemodsink.cpp:179,279,348-371,587` — [SDRangel atvdemodsink.cpp](https://github.com/f4exb/sdrangel/blob/master/plugins/channelrx/demodatv/atvdemodsink.cpp)
- GNU Radio `agc2` uses separate attack and decay rates: attack when the error exceeds the current gain, decay otherwise. Gain is updated per sample (`_gain -= tmp * rate`) and clamped to `max_gain`. — [GNU Radio agc2.h](https://raw.githubusercontent.com/gnuradio/gnuradio/main/gr-analog/include/gnuradio/analog/agc2.h)
- The RTC6715 5.8 GHz FM receiver (used in RX5808 modules) integrates LNA, mixer, IF amplifier, FM demodulator, AGC, RSSI output and noise squelch. Its gain control is internal, and the host only reads RSSI. Source: datasheet RTC6715-DST-001 (preliminary), seen only as a third-party copy and search snippet — [datasheetspdf RTC6715](https://datasheetspdf.com/amp-datasheet/785220/RTC6715.html)
- djAI `agc_on_header()` (`sdr/s2_sdr_daemon.c:2959-3005`):
  - It holds mean |IQ| in a 350..700 window. That is 6 dB, while table steps are about 2-3 dB.
  - It needs 7 low epochs to step up (2-field epochs) and 2 high epochs to step down.
  - At ≥950 (clipping, where "the reading no longer tells by how much") it drops 3 steps (6-9 dB).
  - AUTO never goes above `GAIN_STOCK`; the +boost step is manual only.
  - After any change it skips one decision (`g_agc_settle = 1`), because the next header still shows the old gain.
  - Its rationale: the radio's 6 ms DMA pauses happen "20..40 pauses per second at the low steps against 3..6 just below clipping". The old window (85..680, "across the 0x08 -> 0x0e hole") parked weak signals too low.
  - Source: [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)
- djAI sends gain changes with the next queued stream request, as `a2 |= 0x80000000 | (0x80 | r25) << 16` in `stream_read_one()` (`sdr/s2_sdr_daemon.c:3014-3035`). A gain step therefore does not break request pipelining. — [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)
- djAI's gain table (`sdr/s2_sdr_daemon.c:1733-1742`) has 18 entries with measured attenuation. r25 0x08 is 26 dB and 0x0e is 14 dB, so the user's idx 4→5 step is about 12 dB. 0x16 is 0 dB and 0x17 is -2 dB, a +2 dB boost, not +4.9 dB. — [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)

### Inferences
- A step-based hardware AGC avoids limit cycles only if, for every index i, `up_thr(i) × G(i→i+1)` lies clearly below `dn_thr(i+1)`. For the 2-step clip drop, the reading at i-2 must also stay above `up_thr(i-2)`. Separately, a reading taken before the new gain shows up must never be acted on.
- For FM video, the useful target is "highest gain that never clips", reached slowly. With no signal there is no correct gain, so the loop should freeze (SDRangel gate) or park at stock.

### Gaps
- The gain step sizes come only from djAI's table. I found no independent measurement of the Sparrow2 RFIC r25 steps. Neither repo documents how mean |IQ| with no signal scales with gain (DC residual, LO leakage, quantisation).

## Low-latency analog display: published latency and how digital-panel goggles show analog

### Takeaway
Published glass-to-glass numbers for complete analog chains (camera, VTX, VRX, goggles) cluster around 16-30 ms. The VTX/VRX radio adds about 1 ms. Visor, an analog plugin for DJI Goggles 3 on the same hardware family as this project, averaged about 20 ms with "occasional latency spikes" as the signal weakens. No public source documents whether digital-panel goggles genlock the panel to the incoming field rate, or how deep their frame buffers are.

### Cited Findings
- Oscar Liang, analog VTX + VRX: the camera direct to a display averaged 24.6 ms (min 15.2, max 33.8). With an analog VTX and VRX (ImmersionRC Uno, or Dominator V2 + True-D) it was 25.2-25.6 ms, so VTX + VRX "add roughly 1ms of delay". He did not test RapidFire or Fusion, and suggested they could add latency because they "do much more signal processing". — [Oscar Liang: VTX & VRX latency](https://oscarliang.com/vtx-vrx-latency-analog/)
- Oscar Liang, end to end: Air65 + SKY04X Pro + RapidFire measured 20 ms, using an LED and a 240 fps camera (±4.17 ms resolution). A commenter reports about 9 ms for Orqa analog goggles with a 400+ fps camera. Another comment says SKY04X Pro firmware ≥4.2.1 added about 7 ms (unconfirmed). — [Oscar Liang: FPV system latency](https://oscarliang.com/fpv-system-latency/)
- Oscar Liang, Visor analog plugin on DJI Goggles 3:
  - Average "around 20ms" on the beta, comparable to his SKY04X Pro + RapidFire using the same method.
  - Visor "appears to introduce some latency variation, particularly when the signal gets weaker"; the average was raised by "occasional latency spikes".
  - Analog goggles "felt somewhat smoother and more predictable".
  - On signal loss it "stays in snow screen and never default[s] to blue/black screen".
  - Developer claims of 12 ms and 8 ms are relayed, not verified.
  - Source: [Oscar Liang: DJI Goggles 3 Visor analog review](https://oscarliang.com/dji-goggles-3-visor-analog-review/)
- IntoFPV forum figures (unverified forum claims):
  - Sky04X Pro + RapidFire "around 16ms".
  - Skyzone 04X v2 + RapidFire "9msec".
  - About 30 ms for Skyzone 04O/04X Pro "comparable to most of the digital FPV systems".
  - Another thread: Fatshark Scout about 40 ms to first bright pixel and 55 ms to first bright field; Skyzone Cobra X V2 about 23 ms and 35 ms.
  - Sources: [IntoFPV thread 29701](https://intofpv.com/archive/index.php/thread-29701.html), [IntoFPV thread 22188](https://intofpv.com/archive/index.php/thread-22188.html)
- unmanned.tech "half-frame latency" tests (low reliability: garbled product names, unnamed tester):
  - Newer analog goggles 16-30 ms.
  - DJI V2 in analog mode about 29-30 ms.
  - RapidFire about 0.5 ms faster than Fusion.
  - An analog camera adds 18-20 ms per extra frame it buffers.
  - Source: [unmanned.tech latency tests](https://blog.unmanned.tech/fpv-latency-tests-which-fpv-goggles-feel-fast/)
- HDZero (vendor model, not measurement): analog frame latency is modelled at about 18.7 ms, HDZero 60 fps at about 19.6 ms and 90 fps at about 14.1 ms; analog pixel latency is about 2 ms. — [HDZero/Divimath whitepaper](https://www.helicomicro.com/wp-content/uploads/2022/09/WhitePaper-LatencyAnalysis-AnalogvsHDZero.pdf)
- A GitHub market-scan issue cites Visor on DJI goggles at "about 20 ms mean" (second hand) and has no data for HDZero, Walksnail or DJI AV-in. — [shramko-analog-fpv-link issue #25](https://github.com/AndriiShramko/shramko-analog-fpv-link/issues/25)

### Inferences
- The user measured 55-80 ms glass to glass. If their camera is a typical analog FPV camera (about 15-35 ms direct to display, per Oscar's Eagle 2 baseline), the goggle pipeline adds about 30-55 ms. That is well above Visor's ~20 ms total on the same goggle family. The gap is in the pipeline, not the radio.
- A digital panel showing analog with no genlock adds a uniformly distributed 0..1 refresh wait (0-16.7 ms at 59.94 Hz). That wait drifts slowly as the VTX field clock and panel clock walk apart. Whenever field completion jitters across the vsync instant, fields alternate between +0 and +1 refresh.

### Gaps
- No published source on whether HDZero, Walksnail, DJI or Skyzone OLED goggles lock panel timing to the analog field rate, or on their frame-buffer depth.
- No measured AV-in latency for DJI V2, Goggles 2 or Walksnail Goggles X from a primary source.
- I did not find "HaloG3N" publicly. Searches return only Visor and DJI pages.

## Related goggle/SDR projects: djAI fork

### Takeaway
djAI (fork of this project) has gone further in several directions that bear directly on the user's stalls:
- Switch diversity inside the M7 with no stream pause.
- Gain changes carried on the next queued request, plus a settle rule.
- A wider AGC window that avoids the 0x08→0x0e hole and favours high gain, because 6 ms DMA seizes are rarer there.
- Optional SCHED_FIFO for the decoder threads.
- A 600 ms frame hold.

### Cited Findings
- Gap fill (also ported into the user's code): the M7 emits `+127/-128` marker words for samples the stalled RXDFE DMA never delivered, "at their exact stream position, so the sample timeline stays intact", and the daemon blanks and conceals the run. Code: djAI `sdr/s2_ap_hook.c:1700,1725,1991,2042`; daemon `bb_hole_scan` `sdr/s2_sdr_daemon.c:2596-2646` — [djAI s2_ap_hook.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_ap_hook.c), [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)
- RT threads (`sdr/s2_sdr_daemon.c:2853-2937,4553-4562`):
  - `set-rt-dec N` gives the three decoder threads SCHED_FIFO, each pinned to its own core.
  - SCHED_FIFO on the USB stream thread is opt-in only. The comment says it "removes the boundary sample loss, but in 4 of 4 runs the hook then died within 2.5-4 min (EPROTO/ESHUTDOWN mid-stream); 11.5 min clean without".
  - The stream thread must answer each epoch boundary within about 1 ms, because the hook's ring holds only 2.1 ms (20 MHz) or 4.3 ms (10 MHz).
  - Source: [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)
- NTSC field prediction across gap-filled holes (`tbc_pred_field_lines`, `s_fw_run`) at `sdr/s2_sdr_daemon.c:3422,3443`. — [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)
- Frame hold is `(t_dec1 - g_last_good_us) < 600000ULL` (600 ms) at `sdr/s2_sdr_daemon.c:3790-3791`. The user's code uses 120 ms. — [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)

### Inferences
- djAI's hook-side diversity and in-request gain are the direct alternatives to the two operations in the user's code that stop the stream (blitz probe and AGC `s2_cmd`).

### Gaps
- djAI's in-hook switch diversity has no published field results (switch rate, visible artefacts). The code exposes counters (`antsw=`, `env rx0/rx1/ant2/ant3=`) but the repo has no logs.

## Review of the user's receiver control loop and display path

### Takeaway
Two control actions stall the live stream and both run without a real signal:
- The diversity "blitz" probe: worker pause, warm-DMA stop, then a cold re-arm.
- Every AGC step: an `s2_cmd` that drains the pipelined epoch and loses pipelining.

The blitz triggers compare scores on a different scale from the probe's own scores. The probe ranks chains by received power, so with no VTX it picks the noisiest chain and refires every 2.5-10 s forever. The AGC thresholds are inconsistent with the real step sizes, it has no settle or no-signal gate, and it allows the +boost step, which together explain the 11→12→13→11 cycle. The display path is reasonable: it is tear-free, and its no-genlock choice is justified by measured mode-set blanking. Its remaining latency costs are field-granular flips with up to 1 refresh of vsync wait, and flips that wait for samples delayed by 6 ms holes.

### Cited Findings

Each finding gives: user location; what the code does; the reference; verdict; expected effect.

1. **Blitz probe stops the stream and the warm DMA** (`sdr/s2_sdr_daemon.c:4657-4712`; hook `sdr/s2_ap_hook.c:2951-2972`).
   - What it does: drains the queued epoch (`spec_consume`), then `bb_pause_worker()`, which polls up to 400×1 ms for the worker to park (`s2_sdr_daemon.c:2605-2616`). It then sends `CMD_SCAN_CH(a0=0)`. In the hook that calls `stop_warm_dma_if_active()` and two 1.5 ms captures (0x0c and 0x03). Afterwards `bb_signal_epoch(pipe_pending_reset)` restarts the stream.
   - Reference: djAI switches inside the running DMA ("sample timeline is not broken"), and its daemon probe never touches the live ring. rx5808 switches a mux between two receivers that are always running.
   - Verdict: weaker technique, and the main cause of stalls.
   - Effect: each probe means at least probe time + USB round trip + cold DMA arm + TBC relock. Earlier project notes say cold arms are fragile. Expect a frozen frame or relock (≥1-3 fields) at every probe, plus a latency step if the restart begins behind the DMA.
   - References: [djAI s2_ap_hook.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_ap_hook.c), [rx5808 receiver.cpp](https://github.com/sheaivey/rx5808-pro-diversity/blob/develop/src/rx5808-pro-diversity/receiver.cpp)

2. **Probe ranks chains by power, so noise wins** (`s2_sdr_daemon.c:4669-4684`).
   - What it does: `sc = min(rms,80000)/25 + (cm>1130 ? (cm-1130)*6 : 0)`, with +80 for the current chain.
   - Why it fails with no VTX: `cm` (the constant-modulus FM score) stays below 1130, so the score is rms/25. The observed 320-400 means rms of about 8000-10000, i.e. pure noise. The probe then picks whichever chain has the highest noise floor or interference. The +80 margin is only about 20-25 % in power (about 1 dB).
   - Reference: rx5808 uses RSSI too, but only to compare two live receivers with a signal. djAI's probe uses a picture score (sync/colour) plus a capped level term, and its hook uses envelope ratios against a slow average of the active chain.
   - Verdict: bug when there is no signal; weak when there is one (power does not capture multipath FM distortion except through `cm`).
   - Effect: with no VTX, pointless switches, and each switch resets the backoff to 2.5 s (finding 3). With a signal, it can choose a strong but distorted chain.
   - References: [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c), [rx5808 receiver.cpp](https://github.com/sheaivey/rx5808-pro-diversity/blob/develop/src/rx5808-pro-diversity/receiver.cpp)

3. **Trigger and backoff never settle** (`s2_sdr_daemon.c:3393-3412` strip path; `3658-3669` no-lock path; backoff at `4686-4687`).
   - What it does:
     - Strip path: probe when `qscore<600 || click≥3.5 %` for 40 strips and `15 ≤ cur_pk < 850`.
     - No-lock path: probe when `g_nolock_streak ≥ 8` and `15 ≤ cur_pk < 850`, and `nolock_streak==8` resets the gap to 2.5 s.
     - Backoff: the gap doubles 2.5→5→10 s when the probe keeps the same chain, and resets to 2.5 s on any switch.
   - Problems:
     - The trigger uses decode qscore (h_gain×16+180+…), while the probe stores RMS-scale numbers into the same `g_ant_scores[]`. The two scales are unrelated, and nothing checks whether the probe found a chain better than the threshold.
     - The `cur_pk` window (15..850) is met by noise, so with no VTX the trigger is always armed.
   - Reference: djAI's hook backs periodic looks off to 32 s "while the others are weak", and treats looks as optional because they cost "a visible noise band". SDRangel gates AGC/squelch on a threshold before acting.
   - Verdict: bug (unbounded retrigger, mixed score scales).
   - Effect: matches the observed refire every 2.5-10 s with all chains at 320-400. Each refire is a stream stall (finding 1).
   - Fix direction: require FM presence (`cm` > threshold on some chain, or H-sync found) before probing; do not reset the backoff on a switch made on noise; cap the backoff at 30-60 s when no chain shows signal.
   - References: [djAI s2_ap_hook.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_ap_hook.c), [SDRangel agc.cpp](https://github.com/f4exb/sdrangel/blob/master/sdrbase/dsp/agc.cpp)

4. **Legacy sweep path** (`s2_sdr_daemon.c:1696-1733`). Per-field `qscore<320 && pk≥200` for 6 fields sets `g_ant_probe_rem = 4`. In the current loop any `g_ant_probe_rem>0` takes the blitz branch (`4630-4633`), so this is one more trigger of the same stall.
   - Verdict: redundant; fine once finding 3 is gated.
   - Effect: extra probes on weak signals.

5. **AUTO gain limit cycle** (`s2_sdr_daemon.c:4816-4843`).
   - What it does:
     - Up thresholds are 175 (idx 5-11), 95 (idx 12), 85 (idx 4) and 115 (idx <4), after 3-5 epochs.
     - Down: ≥620/680 for 2 epochs gives -1.
     - Clip: ≥950 at idx ≥7 gives an immediate -2.
     - AUTO may go up to idx 13 (the "+4.9 dB boost").
   - The cycle: with no signal, idx 13 reads ≥950, drops to 11, reads <175, steps up to 12, reads <95, steps up to 13, and repeats. For this to happen, the reading must change by more than 950/175 = 5.4× (14.7 dB) across 11→13. That is inconsistent with the claimed table (2 + 4.9 dB), so the no-signal reading is not proportional to gain and/or stale readings are acted on (see finding 6).
   - Reference: djAI uses a 350..700 window with 7 up / 2 down, a 3-step clip drop, a one-decision settle after each change, and AUTO capped at stock (boost manual only). SDRangel gates gain changes on signal presence.
   - Verdict: bug (hunting).
   - Effect: a gain change every few epochs with no signal. Each change is an `s2_cmd` that breaks pipelining (finding 7). djAI reports that lower gain makes the 6 ms DMA seizes much more frequent (20-40/s vs 3-6/s just below clipping). A loop that parks low or cycles therefore increases holes, which feed the +1 field concealment cases.
   - Fix direction: freeze AGC (hold stock idx 12) while unlocked or with no FM presence; drop idx 13 from AUTO; add the settle skip; make thresholds satisfy `up_thr(i)·G(i→i+1) < dn_thr(i+1)` using measured step sizes.
   - References: [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c), [SDRangel agc.cpp](https://github.com/f4exb/sdrangel/blob/master/sdrbase/dsp/agc.cpp)

6. **AGC reads a pipelined, smoothed, stale level** (`s2_sdr_daemon.c:4781`, `cur_pk_iq = rsp.status>>16`; hook `sdr/s2_ap_hook.c:1782-1783`, `1340`, `1964-1991`).
   - What it does: the header value is `mean_abs` at stream start. It comes from the warm state of the previous stream and, in one path, an EMA `(cur*7+ma)>>3`. With the next request already queued, the first header after a change still reflects the old gain.
   - Reference: djAI's comment on the same mechanism: "the header after it still shows the old gain: skip that one decision (settle)".
   - Verdict: bug (control on stale data). It is minor for the 3-5-epoch up steps, but the immediate ≥950 clip drop and the 2-epoch down step can double-step.
   - Effect: overshoot (two-step drops) and more gain changes than needed.
   - Reference: [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)

7. **Every gain change drains the pipeline** (`s2_cmd` at `s2_sdr_daemon.c:605-618` calls `spec_consume()` when `g_spec_pending`; `apply_rf_gain_idx` at `1607-1626` uses `s2_cmd`; it is called from the AGC at `4826/4831/4837`).
   - What it does: the queued epoch is consumed, a separate command round trip is made, and the next `s2_cmd_stream_to_ring` (`2779-2795`) goes out unpipelined.
   - Reference: djAI piggybacks the gain on the next queued request (`a2` bit 31 and r25 << 16), so the request pair stays pipelined.
   - Verdict: weaker technique.
   - Effect: at each gain step the M7 starts the next epoch late (more start lag behind the DMA, i.e. latency) or with lost samples. Hypothesis: part of the m7lag_us 0.5-6.75 ms swing (and its ±5 ms glass-to-glass wander) comes from these restarts and from blitz restarts. Check by correlating `[sdr] HW RFIC gain` and `[div] 4ms blitz` log lines with `m7lag_us` in `[perf]`.
   - Reference: [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)

8. **RSSI estimate assumes 2 dB per step** (`s2_sdr_daemon.c:2995-3002`: `gain_atten_db = idx≥13 ? -5 : (12-idx)*2`).
   - Two different references disagree with it:
     - The user's own table comment calls it a "~44 dB span: -39 dB .. +4.9 dB" (`sdr/s2_ap_hook.c:413-420`). That is not 2 dB per step.
     - djAI measures the r25 values the user's table uses (0x08→0x0e) at 26→14 dB, a 12 dB jump between user idx 4 and 5, and 0x17 at +2 dB rather than +4.9.
   - Verdict: bug (reporting only).
   - Effect: the dBm on the OSD and the `dbm > -80` link flag can be off by about 10-15 dB at low indices. No effect on the picture.
   - Reference: [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)

9. **DUAL / MRC fallback** (`s2_sdr_daemon.c:1632-1641`; dup self-heal `4783-4813`; USB loss `4864-4870`).
   - What it does: DUAL (0x0c, 16 B/sample) is abandoned for the best single chain after a failed re-clock or a USB drop, and stays that way until the user changes the setting.
   - Reference: djAI reached the same conclusion ("only one chain fits the M7 budget") and does switch diversity instead.
   - Verdict: fine as a safety net. MRC remains impractical at this M7 budget.
   - Effect: correct. The fallback itself triggers a blitz (`g_ant_probe_rem = 1`), which inherits findings 1-3.
   - Reference: [djAI s2_ap_hook.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_ap_hook.c)

10. **Frame hold of 120 ms** (`s2_sdr_daemon.c:3674-3689`). While unlocked and within 120 ms of the last good field, nothing is rendered, so the panel keeps the last frame. After that it renders snow, paced at `sleep_ms(16)`.
    - Reference: djAI uses 600 ms. Analog goggles and Visor show snow and never blank.
    - Verdict: fine, and a reasonable trade-off. 120 ms means at most about 7 stale fields, a safety cost on fades. Partial-field concealment (`strip_field_present`, err 6/9 coasting at `3296-3330`) already shortens most outages.
    - Effect: none on steady-state latency. On a fade the pilot sees a freeze of up to 120 ms instead of noisy live video.
    - References: [djAI s2_sdr_daemon.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c), [Oscar Liang Visor review](https://oscarliang.com/dji-goggles-3-visor-analog-review/)

11. **Strip windows wait for data that holes delay** (`s2_sdr_daemon.c:3150-3200`).
    - What it does: each of the 4 strips waits in `bb_wait_for_wr(win_end)` until the ring passes the strip end (+2.5..4.5 lines). The field flips only after strip 3.
    - How holes add a field: gap-fill markers for a 6 ms seize are only written when the DMA resumes. A strip whose window ends inside a hole becomes available up to about 6 ms late. If that is strip 3, the flip can miss the panel vsync and add one refresh (+16.7 ms). This is consistent with the measured bimodal ~74 vs ~90 ms switch-to-black times on about 1/3 of events.
    - Reference: no direct open reference. Deadline-driven presentation is the general real-time-video technique (flip at a deadline with what you have, conceal the rest).
    - Verdict: weaker technique.
    - Effect: +1 refresh on fields whose tail falls in a hole. Fix direction: with display-hook vsync timestamps, flip with concealed rows when waiting for `win_end` would miss the next vsync. The rows are concealed anyway, because gap-fill blanks them.

12. **NTSC 1:1 at 59.940 Hz with no genlock** (`mods/mods/display-hook/display_hook.c:808-838`; `push_flip` `487-524`; std vote `906-940`).
    - What it does: one VOP mode-set per standard (NTSC 0x780 at 59.940 Hz 1:1, PAL 0x78d at 100 Hz 2:1). The documented reason: slewing between timings caused 20-110 ms panel blanks 2-3 times a second.
    - Reference: no public source documents genlock in commercial OLED goggles. Analog goggles with native panels have no frame buffer, which is why their glass-to-glass is about 20 ms.
    - Verdict: fine given the blanking constraint.
    - Effect:
      - A random 0-16.7 ms wait per field that drifts slowly with the VTX-versus-panel clock offset (a beat). When decode-completion jitter (m7lag swing, decode time) straddles vsync, frames alternate 0/+1 refresh, i.e. judder and latency jumps.
      - Lower-latency options cost tearing or judder: (a) beam-racing / front-buffer strip writes ahead of scanout, which needs the scanout line position; (b) 100 Hz for NTSC (mean wait 5 ms instead of 8.3 ms, but 5:3 cadence judder). Earlier notes say the user removed the 100 Hz user mode for latency reasons.
    - Reference: [Oscar Liang system latency](https://oscarliang.com/fpv-system-latency/)

13. **Presenter wake and flip** (`mods/mods/sdr-view/sdr_view.c:2005-2015` defer housekeeping when a frame is pending; `2419-2422` cross-process `FUTEX_WAIT` on `pub_seq`; `2150-2152` pre-scale strips 0..2 into the back buffer via `stage_back`; `2210-2211` `push_flip`).
    - Reference: same field-at-a-time, double-buffered model as above. There is no open reference implementation to compare against.
    - Verdict: fine. Wake-to-push is event-driven and already instrumented (latency histogram at `2312-2318`).
    - Effect: adds only scale and push time after strip 3.

14. **sdr_gain.h and analog_routes.c**.
    - `sdr_gain_parse` maps user level 1..10 to index `(level*13+5)/10` (1→1 … 10→13). So user level 10 selects the +boost index 13, and "max"/"boost" also map to 13. With the table's 12 dB hole between idx 4 and 5, user levels are not evenly spaced in dB.
    - `analog_routes.c` is only the antenna and route table (AUTO and MIMO both map to mask 0x0c).
    - Verdict: fine functionally; level spacing is a weaker design (`sdr/sdr_gain.h:27-41`, `sdr/analog_routes.c:24-30`).
    - Effect: the manual gain UI is uneven. No stream effect, except that each change also goes through the `s2_cmd` path in finding 7.

### Inferences
Priority order for stall and latency fixes:
1. Gate the blitz on FM presence, stop resetting its backoff on noise switches, and prefer an in-hook switch (djAI style) that keeps the DMA warm.
2. Freeze AGC when there is no signal, remove the boost index from AUTO, add the settle skip, and send gain with the queued request.
3. Make flips deadline-driven so a hole near the end of a field cannot add a refresh.
4. Correct the dB-per-index table for RSSI.

Items 1-2 remove recurring full stream restarts. Item 3 targets the +16.7 ms bimodality. The ±5 ms wander probably comes from both the m7lag swing (stream restarts and backlog) and the vsync-phase beat. Logging both shows which dominates.

### Gaps
- I could not confirm from logs here that gain and probe events line up with m7lag_us jumps or with the +1 field events. This needs the [perf], [div] and gain logs from a session.
- I did not measure the camera's own latency in the user's 55-80 ms result, so the pipeline's share is an estimate.
- I did not establish whether `duss_hal_display_push_frame` blocks until vsync, or whether the Goggles 3 display chain (VOP→DSI→iris6) adds a frame of buffering. Either would change how much of the latency is in the display path.
