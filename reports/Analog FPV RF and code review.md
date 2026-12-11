# Stream stalls and stale fills drive the latency

OpenDJI-Analog's demodulator uses the right technique. The live CP path forms the conjugate product `z[n]·conj(z[n−1])`, sums it over both antennas (Brennan differential MRC) and converts it with a normalised atan2 LUT. That is the same estimator ld-decode and PySDR use, and better than SDRangel's legacy FM1/FM2. The DC tracker, the sync detectors, the line and subcarrier constants and the 263/262 NTSC field stepping all match the standards or the best reference, and **no correctness bug turned up in the live discriminator or MRC algebra**.

What a pilot sees is decided by the code around the demodulator, in three places:

1. **Two control loops stop or drain the live stream and fire on pure noise.** These are the diversity "blitz" probe and the AUTO RF AGC.
2. **Concealment always fills 6 ms DMA holes with temporal data.** It takes the previous field, or the same-parity field two back, and has no scene-cut test. A black-row guard can also re-conceal genuine bright-to-black rows for up to three fields.
3. **Flips are whole-field, into a 59.94 Hz panel with no genlock.** A field whose tail falls in a hole can miss vsync by one refresh.

The 2026-12-11 phone-camera measurement fits this picture. On full-screen switches the median is **55 ms to white and 80 ms to black**. **13 of 37 to-black switches sit in a separate 86–98 ms cluster**, about one 16.7 ms refresh above the 70–83 ms main group. Part of the 25 ms white/black gap is a phone-exposure bias that the measurement tool itself flags. Even so, the total is roughly 30–50 ms above the ~20 ms that Visor achieves on the same goggle family, and above the ~25 ms of classic analog chains. The radio link adds only about 1 ms, so that excess is in the pipeline.

Fix order:

1. **Latency:** add a scene-cut test with a spatial or boundary-matched fill, narrow the black-row guard, and make flips deadline-driven.
2. **Stalls:** gate the blitz and the AGC on FM presence.
3. **Picture quality (cheap fixes):** clamp the discriminator output, use median porch levels, reject per-line edge outliers, port djAI's `prime_only`, add an audio notch, and fix the PAL 2.333 ratio.

All visible effects below are analytic predictions from code plus reference behaviour. None has been validated on a VTX capture.

## Analog FPV runs on loose de-facto standards, and the code mostly matches them

The 5.8 GHz channel plan exists only as firmware tables. Bands A, B, E, F and R (Raceband) are identical in OpenVTx, rx5808-pro-diversity and the user's code (`sdr/s2_sdr_daemon.c:360-372`, `mods/mods/analog-menu/analog_menu.c:243-247`) ([OpenVTx common.c](https://github.com/OpenVTx/OpenVTx/blob/master/src/src/common.c), [rx5808 channels.cpp](https://github.com/sheaivey/rx5808-pro-diversity/blob/master/src/rx5808-pro-diversity/channels.cpp)). "LowRace" is ambiguous:

- OpenVTx and the rx5808 "D/5.3" band use 5362…5621 MHz.
- One Betaflight VTX-table example uses 5333…5613 MHz ([Betaflight VTX Tables](https://betaflight.com/docs/wiki/guides/current/VTX-Tables)).
- The user's code labels the 5333 set "L" and the 5362 set "D" (`s2_sdr_daemon.c:366-367`, `analog_menu.c:248`). An OpenVTx pilot who picks "L1" lands **29 MHz off**.

The Sparrow2 tuning windows (5130–5249 and 5470–5969 MHz) leave 18 of the 88 table entries unreachable, but all 40 A/B/E/F/R channels are reachable. The NF formula (`s2_sdr_daemon.c:375-379`, `s2_ap_hook.c:387-388`) tunes every channel **+0.5 MHz high**. That is harmless: stock RX5808s already sit ±1 MHz off because of their 2 MHz LO steps ([rx5808 channels.cpp](https://github.com/sheaivey/rx5808-pro-diversity/blob/master/src/rx5808-pro-diversity/channels.cpp)).

No primary source specifies FPV video deviation. The RTC6705 VTX chip only takes 1 Vpp / 75 Ω video into its VCO tune pin, and its datasheet has **no video pre-emphasis**. It does define **FM audio subcarriers at 6.0 and 6.5 MHz, 25–30 dB below the video carrier** ([RTC6705 datasheet](https://der-frickler.net/_media/modellbau/fpv/sky-rf/rtc6705-dst-001.pdf)). The RX5808 is specified at −90 dBm typical sensitivity, 0–8 MHz video bandwidth, and no de-emphasis ([RX5808 spec](https://mikrocontroller.net/attachment/172723/RX5808-Spec-V1.pdf)).

Estimates of occupied bandwidth disagree widely:

| Source | Estimate |
|---|---|
| PySDR NTSC capture | about 6 MHz |
| fpv-fm-emulator | 11.5–17 MHz |
| djAI | about 18 MHz |
| C5VRX model | 6.7 MHz p-p sync-to-white deviation |

Sources: [PySDR](https://pysdr.org/content/fpv_video.html), [fpv-fm-emulator](https://github.com/Zapadenec1982/fpv-fm-emulator), [djAI daemon](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c), [C5VRX sim.py](https://github.com/Twotoz/C5VRX/blob/main/research/sim.py).

The code's choice of **no de-emphasis is therefore correct**. Its gain is normalised from measured sync height (`fm_cvbs_demod.c:449-467, 2965-2973`), so deviation differences between VTXs change SNR and wrap headroom, not brightness.

The composite constants also check out: line rates, fsc, the 312/262 field modulo (which handles both interlaced and 240p/288p cameras), the ≥2 µs H-sync and ≥13 µs broad-pulse detectors, and the NTSC burst window (`fm_cvbs_demod.c:255-295, 495-583, 1023-1024, 2859-2864`). All agree with the BT.470/SMPTE values in hacktv's encoder tables ([hacktv video.c](https://codeberg.org/fsphil/hacktv/src/branch/master/src/video.c)). Three standards-level differences remain.

**PAL span bug.** The video span is `sync_h × 2.5` for both standards (`fm_cvbs_demod.c:2971`, also `:452, :467`). That ratio is NTSC's 100/40. PAL is 700/300 = **2.333**, as ld-decode and SDRangel's colour decoder use ([ld-decode params.py](https://github.com/happycube/ld-decode/blob/main/lddecode/params.py), [SDRangel atvcolourdecoder.cpp](https://github.com/f4exb/sdrangel/blob/master/plugins/channelrx/demodatv/atvcolourdecoder.cpp)). PAL luma and chroma therefore come out **about 6.7 % low**, and white maps to about 238/255. NTSC-only tests hide this.

**PAL burst window.** The window is 5.3–7.8 µs for both standards (`:2863-2864`). The PAL burst starts at 5.6 ± 0.1 µs, so the window catches the burst rise, and the measured PAL burst reads 10–12 % low.

**No NTSC 7.5 IRE setup.** If a camera emits setup, blacks render near 19/255.

Two related ACC points are recorded but not counted as bugs. The ACC target of 0.15 of the span (`:796-802`) is a documented empirical trim. NTSC has no ACC at all (`:3126`), so NTSC saturation follows IF rolloff and tuning offset.

## The discriminator is sound; the weaknesses sit before and after it

### Discriminator paths

On the live G3 path, `s2_cp_hook.c:403-446` applies a DC subtract, a [1,1]/2 complex IF filter, `smuad`/`smusdx` products and MRC over branches A and B. `CP_STEP64` (`:347-363`) then normalises by CLZ and indexes a 64×64 atan2 LUT with about 0.57 LSB RMS error. That error sits below the int8 output's own quantisation floor, so **the LUT is not the limiting factor**. The CP's 7.68 MSPS mode sums conjugate products before one atan (`s2_cp_hook.c:475-515`). That beats djAI's post-atan [1,1,1,1]/4 boxcar, because averaging before the angle weights strong samples and suppresses near-threshold noise ([djAI s2_ap_hook.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_ap_hook.c)).

Two small faults remain:

- **LUT midpoint bias.** The LUT bakes in a +0.5 midpoint correction meant for floored inputs. When no shift happens (|dot|\|\|cross| < 32), the inputs are exact, so exact (20,0) returns 1 code and (0,0) returns **+32 codes (≈ +1.9 MHz)** (`s2_cp_hook.c:353-355`). Forcing a minimum shift of 1 (`orr r14, r14, #32`) fixes it.
- **10.24 MSPS AP fallback.** This path stores absolute-angle byte differences from `g_atan2_6x6`, a LUT that spans only 254 codes per turn, so every ±π crossing adds a **2-code impulse** (`s2_ap_hook.c:1005-1029`). Its 3:2 resampler alternates raw samples with 2-tap averages and has no anti-alias filter (`:905-937`). The result is a 5.12 MHz noise ripple, and 6.0/6.5 MHz audio content aliases to 4.24/3.74 MHz, inside the chroma band. A binary-angle LUT (128 codes = π) makes the modulo-256 wrap exact.

### Clicks and dropouts

The references do three things the user's code does not:

- **ld-decode clamps the raw discriminator output** to a physically plausible band before any video filtering, "to reduce speckling impact". It reuses that bound to flag dropouts, which it pads and hands to a separate corrector ([ld-decode rfdecode.py](https://github.com/happycube/ld-decode/blob/main/lddecode/rfdecode.py), [field.py](https://github.com/happycube/ld-decode/blob/main/lddecode/field.py)).
- **vhs-decode replaces a −8/+30-sample window** around each spike from an alternate demod, and builds a dropout map where the envelope falls below 18 % of the field mean ([vhs-decode process.py](https://github.com/oyvindln/vhs-decode/blob/main/vhsdecode/process.py), [doc.py](https://github.com/oyvindln/vhs-decode/blob/main/vhsdecode/doc.py)).
- **C5VRX, the only other embedded analog-FPV receiver found, limits per-sample phase steps** to the asymmetric window a composite carrier can physically make ([C5VRX nl_tracker.py](https://github.com/Twotoz/C5VRX/blob/main/research/nl_tracker.py)).

The user has a good first stage: an envelope-gated sample-and-hold on the CP (`s2_cp_hook.c:347-363, 549-556`) that blanks below about −12 dB of mean power. Its renderer then runs a 1-sample outlier replacer at 52 codes plus a 2-sample guard (`fm_cvbs_demod.c:1896-1984`) before the 5-tap LPF and the sinc resampler. Two gaps follow:

- **The renderer only half-removes 2-sample clicks.** Each sample of a doublet is only about half-height above its neighbours' mean, so the LPF and sinc smear what survives into 2–4 px sparkles.
- **The per-line sync-tip and back-porch levels are plain means of raw `bb[]`** (`:2757-2768`), and the line clamp uses them at 0.75 weight (`:1884`). One ±127-code click in the 52-sample porch window shifts a line's black level by about 5 codes, which shows as a **whole-line brightness streak** on weak signals.

FM clicks are ±π-scale, beyond the roughly 111-code video span, so a clamp to [sync tip − 0.3·sync_h, white + 0.3·sync_h] using the strip's measured levels removes most of their energy without touching real video. A median or clipped porch mean, as vhs-decode uses ([field.py](https://github.com/oyvindln/vhs-decode/blob/main/vhsdecode/field.py)), stops the line flicker. The CP could also emit the never-produced code −127 as an erasure flag at zero bandwidth cost, giving the A55 an exact dropout map.

### Filtering

Three filtering choices are trade-offs rather than bugs:

- **Fixed [1,1]/2 IF pre-filter.** It costs −3.3 dB at a 4 MHz carrier offset and −8.1 dB at 5.7 MHz (`s2_cp_hook.c:408-415`). That helps a centred, nominal VTX but penalises wide or detuned ones exactly at sync tips and peak whites.
- **10 MHz RX bandwidth** (bw=4, `s2_sdr_daemon.c:1973`, `s2_ap_hook.c:680-681`). djAI defaults instead to 20 MHz with a lag-2 discriminator because "the 10 MHz filter cuts the FM chroma sidebands" ([djAI daemon](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)). Only a hardware A/B can settle this.
- **No audio-subcarrier notch.** The 5-tap luma LPF leaves 6.0/6.5 MHz only 6.5–7.5 dB down (`fm_cvbs_demod.c:3235-3250`). djAI's 9-tap Hamming-sinc reaches −9/−12.5 dB with about 1 dB less chroma loss ([djAI fm_cvbs_demod.c](https://github.com/SkinyShark/djAI/blob/main/sdr/fm_cvbs_demod.c)). The expected effect is faint moiré that moves with sound on VTXs with a microphone.

There is also **no AFC** (`s2_sdr_daemon.c:2257-2262`: "no carrier tracking yet"). C5VRX measures carrier offset only inside the sync-tip and porch windows, and observed a real VTX porch at −1248 kHz ([C5VRX afc.h](https://github.com/Twotoz/C5VRX/blob/main/main/afc.h)). The user's measured blank level in codes, at 60.5 kHz per code, already gives this offset estimate for free.

## Sync, TBC and colour: robust locking, weaker line placement and comb

### Line placement

All the reference decoders slice H-sync at a threshold and then validate the result; none uses a matched filter. ld-decode does two things the user's code does not:

- It **re-finds each edge at the 50 % point between that line's own tip and porch**.
- It **replaces outlier line positions by interpolation**. A line counts as an outlier when its second difference exceeds 4 samples (`compute_deriv_error`/`fix_badlines`) or its burst-phase adjustment is more than 2 samples from the median ([ld-decode field.py](https://github.com/happycube/ld-decode/blob/main/lddecode/field.py), [dsp.py](https://github.com/happycube/ld-decode/blob/main/lddecode/dsp.py)).

The user's slicer is comparable: a box-filtered crossing within ±0.9 µs, a sync-height lock test, and an OLS fit per strip (`fm_cvbs_demod.c:2703-2796, 2946-2962`). The difference is that **it renders each line at its own noisy edge** (`:1883`), and the fit only updates `tbc_L_exact` and `v_rel`. A noise crossing can move one line by up to ±14 samples, which is a single-line tear. FPV cameras are crystal-timed, so it is cheap to replace `t_edge[m]` with the fit whenever |residual| > 2 samples. That costs one subtraction per line and no latency.

### Resampling and chroma

At 15.36 MSPS the composite is resampled to 640 px by **2-tap linear interpolation** before the comb (`:2183-2199`). At about 4.3 samples per 3.58 MHz cycle, the chroma gain swings between 1.0 and about 0.75 with fractional phase, which predicts faint vertical chroma stripes. ld-decode uses a 16-tap Kaiser sinc ([dsp.py](https://github.com/happycube/ld-decode/blob/main/lddecode/dsp.py)), and the user's own Lanczos kernels already exist for 10.24 MSPS (`:2107-2180`).

Burst lock is a strength. One reference per strip, with outlier rejection and a line-frequency drift term, plus an LO tied to absolute sample position (`:2985-3137, 2042-2084`), is more noise-robust than SDRangel's per-line 0.3 EMA ([atvcolourdecoder.cpp](https://github.com/f4exb/sdrangel/blob/master/plugins/channelrx/demodatv/atvcolourdecoder.cpp)).

The comb is weaker. It combs raw composite against the **previous line only** (`:2209-2330`). decode-orc's `split2D` instead combs band-passed 1D chroma against **both** neighbours with similarity weights ([decode-orc comb.cpp](https://github.com/simoninns/decode-orc/blob/main/orc/plugins/stages/sinks/common/decoders/comb.cpp)). The one-sided comb predicts cross-colour on fine luma, hanging dots at horizontal colour edges, and a half-line chroma offset. Because the strip already renders 2 overlap rows (`:4953-4956`), a 3-line comb costs only 64 µs of look-ahead.

**Seam row after a hole.** The first row after a hole has no comb partner, so it decodes 1D-only (`:2093-2098`). djAI's `prime_only` decodes that row only to prime the comb and leaves it to concealment, because otherwise it "shows as a coloured dashed line" ([djAI fm_cvbs_demod.c](https://github.com/SkinyShark/djAI/blob/main/sdr/fm_cvbs_demod.c)). This has not been ported.

### Field parity and deinterlacing

**NTSC parity** rests on the half-line duty of one broad-pulse line, with no NTSC fallback (`:1670-1699`). ld-decode votes two-of-three across neighbouring V-blanks, and djAI votes H-phase over lines 7–14 ([ld-decode field.py](https://github.com/happycube/ld-decode/blob/main/lddecode/field.py), [djAI](https://github.com/SkinyShark/djAI/blob/main/sdr/fm_cvbs_demod.c)). A confidently wrong measurement causes a one-field half-line jump.

**Deinterlacing** is done right for FPV. yadif and bwdif need the *next* field, which adds a field of delay ([FFmpeg vf_yadif.c](https://github.com/FFmpeg/FFmpeg/blob/master/libavfilter/vf_yadif.c)). The user's ADAPTIVE mode is causal and uses only past fields, so it adds 0 ms (`:5789-5795`). The default BOB places each field at its true height in the live SHM3 path (`mods/mods/sdr-view/sdr_scale.h:9-11, 152-161`). The legacy 640×360 blit ignores parity (`fm_cvbs_demod.c:6077-6093`) and so bounces by half a line, as djAI measured ([djAI daemon](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)). bwdif's 4-tap `[−981, 5077, 5077, −981]/8192` kernel is a free sharpness upgrade for interpolated lines ([bwdifdsp.c](https://github.com/FFmpeg/FFmpeg/blob/master/libavfilter/bwdifdsp.c)).

## The 55–80 ms measurement traces to concealment, holes and vsync

### What the clips show

`findings/sdr/latency-video-2026-12-11.json` holds 74 matched full-screen switches and 33 bars swaps, timed from 120 fps phone video.

**Full-screen switches.** The 50 % median is **55 ms to white (51–66 ms)** and **80 ms to black (73–98 ms)**. The to-black times split into **70–83 ms (24 switches)** and **86–98 ms (13 switches, 35 %)**, about one 16.7 ms refresh apart. To-white also has a smaller tail: 9 of 37 at 59–66 ms.

**Bars swaps.** These hold overall brightness constant and are measured by principal component. One direction is a tight 57–59 ms, while the other has a median of 72 ms and spreads over 61–91 ms.

**Measurement bias.** The tool's own notes say the phone clips the white eyepiece at 253/255. As a result, transitions to white cross the thresholds early and transitions to black cross them late, and "the true 50 % figure lies between the two colours". Some of the 25 ms white/black gap is therefore measurement, and the true full-screen median is likely in the mid-to-high 60s.

The bimodal +1-refresh cluster and the direction-dependent spread in the bars test cannot be explained by exposure bias. They point to content-dependent and hole-dependent logic in the pipeline.

### How far the result is from the reference

Classic analog chains measure about 25 ms glass to glass, and the VTX plus VRX add only about 1 ms ([Oscar Liang VTX/VRX latency](https://oscarliang.com/vtx-vrx-latency-analog/)). Typical analog cameras average 13–28 ms on their own ([Oscar Liang camera latency](https://oscarliang.com/fpv-camera-latency)). Visor, an analog plugin on DJI Goggles 3, averaged **about 20 ms**, with "occasional latency spikes" as the signal weakens ([Oscar Liang Visor review](https://oscarliang.com/dji-goggles-3-visor-analog-review/)). The methods differ (an LED versus a PC screen whose body lags its header by up to one refresh), but the user's goggle pipeline still adds roughly 30–50 ms more than a native analog chain.

The structural budget accounts for most of that excess, as an estimate rather than a measurement:

| Contributor | Estimated cost |
|---|---|
| Whole-field flip: the top of the picture waits until strip 3 completes | about one field, 16.7 ms |
| Non-genlocked 59.94 Hz panel (`display_hook.c:808-838`) | 0–16.7 ms uniform vsync wait, mean about 8.3 ms |
| M7 start lag (`m7lag_us`) | 0.5–6.75 ms swing |
| Decode, scale and push time | not separated |

The display choice itself is justified: slewing panel timing caused 20–110 ms blanks. Its cost is that fields whose completion jitters across vsync alternate between +0 and +1 refresh.

### Mechanisms behind the +1-field spikes

**Strip 3 waits for hole data.** Each of the four strips waits in `bb_wait_for_wr(win_end)` until the ring passes the strip end, and the flip happens only after strip 3 (`s2_sdr_daemon.c:3150-3200`). Gap-fill markers for a 6 ms seize are written only when the DMA resumes. If strip 3's window ends inside a hole, the flip can **miss vsync by one refresh**, even though those rows are concealed anyway. That fits the 13/37 to-black cluster and the smaller to-white tail.

**Concealment is always temporal.** `fm_cvbs_conceal_field` (`fm_cvbs_demod.c:5350-5490`) fills bad rows from the last shown field using a global motion vector. It has **no scene-change test**. A 6 ms hole removes about 94 lines, about 40 % of an NTSC field. On a white-to-black cut the motion search finds no match, falls back to dx = dy = 0, and **copies stale white rows**.

**Interlaced modes conceal from an older field.** On interlaced WEAVE/ADAPTIVE streams the code deliberately prefers the same-parity field two back (`:5368-5377`), which makes the stale band **33 ms old instead of 16.7 ms**. The half-row motion search (`dy2`) could absorb the parity offset of the newest field instead.

**The black-row guard can hold back real cuts.** The guard (`:5207-5238`) re-conceals at least 3 consecutive black rows when the previous shown row was bright, provided they are at most half the strip and have been concealed fewer than 3 times. A real bright-to-black cut that lands mid-strip looks exactly like the blanking bar the guard targets. That part of the transition is then **delayed by one to three fields with no hole involved**. This is the most direct candidate for the direction-dependent spread in both clips.

The test suite does not cover this case. TEST24 (`test_fm_cvbs.c:2764-2813`) checks motion-compensated fill on a moving texture only.

### Fixes

The reference fix comes from codec error concealment. FFmpeg's `is_intra_more_likely` compares the temporal difference against the picture's own spatial self-difference on undamaged areas, and switches to spatial fill when the temporal difference is larger ([FFmpeg error_resilience.c](https://github.com/FFmpeg/FFmpeg/blob/master/libavcodec/error_resilience.c)). decode-orc fills short dropouts by interpolating between the nearest clean lines and never uses the previous frame ([decode-orc dropout_correct_stage.h](https://github.com/simoninns/decode-orc/blob/main/orc/plugins/stages/dropout_correct/dropout_correct_stage.h)).

Applied here, that means three steps:

1. **Detect the cut.** On the valid rows, compute T = mean|rc − rp| against S = mean|rc[y] − rc[y+1]| using the existing row profiles (`:5383-5386`), and treat T > 2S as a cut.
2. **On a cut, fill spatially.** Interpolate between the last valid row above and the first valid row below the hole.
3. **Otherwise, keep temporal fill with a boundary offset.** Keep the motion-compensated fill, but add a per-column offset that matches the hole's top and bottom boundaries. This proposal is not from a primary source.

All three are zero-latency and low-CPU. Two further fixes are deadline-driven presentation (flip with concealed rows when waiting for `win_end` would miss the next vsync) and restricting the black-row guard to runs adjacent to a hole or `tail_break`. Together these should collapse both the bimodality and the black/white asymmetry that is not caused by measurement.

## Two control loops stall the stream on noise

Classic analog diversity runs two receivers continuously and switches a video mux on an RSSI difference. rx5808-pro-diversity requires a 2 % RSSI difference held for 5 ms, and nothing aligns the switch to blanking ([rx5808 receiver.cpp](https://github.com/sheaivey/rx5808-pro-diversity/blob/develop/src/rx5808-pro-diversity/receiver.cpp)). djAI, on the same Sparrow2 radio, rewrites the chain mask while the DMA runs: "the sample timeline is not broken, a switch costs one phase step". It enforces a 30 ms rest after each switch, ratio hysteresis, and optional periodic looks that back off from 2 s to 32 s, because each look costs "a visible noise band" ([djAI s2_ap_hook.c](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_ap_hook.c)). **No open design pauses the video to look at other antennas.**

The user's "4 ms blitz" does exactly that:

- **It stops the stream.** It drains the queued epoch, parks the worker (polling up to 400 × 1 ms), and sends `CMD_SCAN_CH`, which stops the warm DMA and takes two 1.5 ms captures before a cold re-arm (`s2_sdr_daemon.c:4657-4712`, `2605-2616`; `s2_ap_hook.c:2951-2972`).
- **It ranks chains by power.** The score is `min(rms, 80000)/25` plus a constant-modulus bonus only above 1130, and +80 for the current chain (`s2_sdr_daemon.c:4669-4684`). With no VTX, the noisiest chain therefore wins.
- **Its triggers never settle.** The trigger compares decode qscore against a probe score on an unrelated scale. Its `15 ≤ cur_pk < 850` window is met by pure noise (`:3393-3412, 3658-3669`). Any switch resets the backoff to 2.5 s (`:4686-4687`). A legacy sweep (`:1696-1733`) feeds the same branch.

Together these explain the observed refire every 2.5–10 s with all chains scoring 320–400. Each refire costs at least probe time, a USB round trip, a cold arm and a TBC relock, which shows as a frozen frame or a relock of one to three fields.

### AUTO AGC hunts on noise

FM ignores amplitude, so the AGC only has to keep the ADC out of clipping and above quantisation. Good loops use a dead band wider than one gain step, rise slowly, and freeze when no signal is present. SDRangel's `MagAGC` closes below its threshold instead of chasing noise ([SDRangel agc.cpp](https://github.com/f4exb/sdrangel/blob/master/sdrbase/dsp/agc.cpp)). djAI applies this policy to the same radio ([djAI daemon](https://github.com/SkinyShark/djAI/blob/main/sdr/s2_sdr_daemon.c)):

- It holds mean |IQ| between 350 and 700.
- It drops 3 steps at ≥ 950.
- It never exceeds stock gain in AUTO.
- It skips one decision after each change, because "the header after it still shows the old gain".
- It records that the radio's 6 ms DMA pauses occur **20–40 times per second at low gain against 3–6 just below clipping**.

The user's loop (`s2_sdr_daemon.c:4816-4845`, confirmed) differs in four ways:

- Its up-thresholds are 85–175 (95 at idx 12).
- It has no lock gate.
- It has no settle skip.
- It lets AUTO reach idx 13 (r25 0x17). That value is outside the factory 0x16..0x06 table (`s2_ap_hook.c:405-420`), and djAI measured it at only +2 dB, not +4.9 dB.

The no-signal 11→12→13→11 cycle needs a reading swing larger than 5.4× across about 2 steps. That is inconsistent with a linear noise floor, so it implicates stale pipelined readings (`cur_pk_iq = rsp.status>>16`, documented as `mean_abs` and smoothed in the hook) and/or a DC or LO-leakage change at 0x17.

Every step also goes through `s2_cmd` (`:605-618`, `1607-1626`). That drains the pipelined epoch and sends the next request unpipelined. djAI instead piggybacks the gain on the next queued request. The probable effects are part of the 0.5–6.75 ms `m7lag_us` swing, and, by djAI's data, **more 6 ms holes whenever the loop parks low**. More holes feed the concealment and vsync-miss paths described above.

`gain_atten_db = (12−idx)·2` (`:2995-3002`) also misreports dBm by 10–15 dB at low indices, because djAI measured a 12 dB jump between the user's idx 4 and 5. This affects the reading only.

### Paths that are fine

- The DUAL/MRC fallback to the best single chain (`:1632-1641, 4783-4813`) is a sound safety net. djAI independently concluded that "only one chain fits the M7 budget".
- The 120 ms frame hold (`:3674-3689`) is a reasonable trade-off against djAI's 600 ms.
- The event-driven presenter in sdr-view (`sdr_view.c:2005-2015, 2150-2152, 2419-2422`) adds only scale and push time.

## Prioritised fix list

| # | Fix | Location | Type | Expected visible effect | Cost |
|---|---|---|---|---|---|
| 1 | Scene-cut test (T vs S on row profiles); spatial fill on a cut, boundary-offset temporal fill otherwise; add a white→black TEST24 variant | `sdr/fm_cvbs_demod.c:5350-5490`, `sdr/test_fm_cvbs.c:2764-2813` | Weaker technique / test gap | Removes stale white bands; collapses part of the to-black +1-field cluster | ~60 lines, 0 latency |
| 2 | Limit the black-row guard to runs next to a hole or `tail_break`, or bounded by non-black rows in the current field | `fm_cvbs_demod.c:5207-5238` | Bug-risk | Bright→black cuts no longer delayed 1–3 fields without a hole | Small |
| 3 | Conceal from the newest field (dy2 ± 1 for parity) instead of the same-parity field 2 back | `fm_cvbs_demod.c:5368-5377` | Weaker (latency) | Concealed band 16.7 ms old instead of 33 ms | Small |
| 4 | Deadline-driven flip: present with concealed rows if waiting for `win_end` would miss the next vsync | `sdr/s2_sdr_daemon.c:3150-3200` (+ display-hook vsync stamps) | Weaker technique | Removes the hole-induced +1-refresh mode | Medium |
| 5 | Gate the blitz on FM presence (`cm` or H-sync); no backoff reset on noise switches; cap backoff at 30–60 s; move to djAI-style in-hook switching | `s2_sdr_daemon.c:4657-4712, 3393-3412, 3658-3669, 4686-4687, 1696-1733`; `sdr/s2_ap_hook.c:2951-2972` | Bug | Ends periodic freezes/relocks with no VTX and spurious probes with one | Small (gate) to large (in-hook) |
| 6 | AGC: cap AUTO at idx 12, freeze when unlocked, settle-skip after each change, raise window toward 350–700, send gain with the queued request | `s2_sdr_daemon.c:4816-4845, 605-618, 1607-1626` | Bug | No gain hunting; fewer 6 ms holes per djAI data; less m7lag wander | Small to medium |
| 7 | Clamp `bb` to [tip − 0.3·sync_h, white + 0.3·sync_h] before despike/LPF; median or clipped porch and sync-tip means | `fm_cvbs_demod.c:1896-1984, 2757-2768, 1884` | Weaker technique | Fewer sparkles; no whole-line streaks on weak signal | Small |
| 8 | Replace `t_edge[m]` with the OLS fit when the residual is > 2 samples | `fm_cvbs_demod.c:2729-2766, 1883` | Weaker technique | Fewer single-line tears in noise | ~10 lines |
| 9 | Port djAI `prime_only` for the first row after a gap | `fm_cvbs_demod.c:2093-2098` | Missing fix | Removes the dashed seam row under each hole | Small |
| 10 | PAL span `is_pal ? 2.3333f : 2.5f`; PAL burst window about 5.7–7.7 µs | `fm_cvbs_demod.c:2971, 452, 467, 2863-2864` | Bug (minor) | PAL whites +7 %; correct PAL ACC | One-liners |
| 11 | 6.0/6.5 MHz notch or djAI 9-tap luma FIR | `fm_cvbs_demod.c:3235-3250` | Missing filter | No audio-correlated moiré | Small |
| 12 | Reuse the Lanczos kernels at 15.36 MSPS; 3-line adaptive comb on 1D chroma | `fm_cvbs_demod.c:2183-2199, 2209-2330` | Weaker technique | Less chroma ripple, cross-colour and hanging dots | Medium (CPU) |
| 13 | NTSC parity: H-phase vote fallback (djAI) or two-of-three | `fm_cvbs_demod.c:1670-1699` | Weaker technique | No one-field half-line jumps | Small |
| 14 | AFC from the measured blank level; switchable or adaptive [1,1]/2 IF filter; A/B test bw=4 vs bw=5 | `s2_sdr_daemon.c:2257-2262`; `sdr/s2_cp_hook.c:408-415` | Missing feature / trade-off | Fewer sync-tip or white clicks on detuned or wide VTXs | Medium |
| 15 | Minor correctness: LUT64 min shift (`orr #32`); binary-angle `g_atan2_6x6`; legacy blit parity offset; dB-per-index table; `s2_dcf.h` int32 `di*di` overflow; label "L" vs "D" LowRace with MHz | `s2_cp_hook.c:353-355`; `s2_ap_hook.c:1005-1029`; `fm_cvbs_demod.c:6077-6093`; `s2_sdr_daemon.c:2995-3002, 366`; `sdr/s2_dcf.h:114,177`; `analog_menu.c:248` | Bugs (minor) | Rare dots at low gain; fallback-path pattern; legacy-path bounce; correct OSD dBm; correct LowRace channel | One-liners |

Three measurements would turn several of these predictions into facts:

- A phone run with lowered exposure to remove the white-clip bias. Correlating its switch times with `[perf] m7lag_us`, `[div]` and gain-change log lines would separate vsync beat from stream restarts.
- One raw 15.36 MSPS I/Q capture of a real VTX, giving deviation, carrier offset and click statistics.
- A DVR clip of a static horizontal edge to confirm the `field_parity` sign in `sdr_scale.h`.

## Conclusion

The intuitive place to look for analog quality, the FM discriminator, is the part of this codebase that least needs work. Two choices in it are already ahead of the open references: the vector-averaged MRC and the circle-fit DC tracker. The latency and stability problems come from system behaviour that tape and disc decoders never face: periodic 6 ms DMA seizes, a stream that must stay pipelined, and a panel that cannot be genlocked. The most effective fixes therefore borrow from real-time video and codecs rather than from ld-decode: deadline presentation, intra/inter concealment decisions, and signal-gated control loops.

The 6 ms seizes are the common thread. A low-parked AGC makes them more frequent, a field tail inside one costs a refresh, and a scene cut inside one shows stale content. Raising and stabilising gain (fix 6) therefore does more than its line count suggests, because it shrinks the input to fixes 1–4. The 55–80 ms result is not a floor. The camera and a non-genlocked panel together explain only about 25–40 ms of it, so removing hole-induced vsync misses and stale fills should bring the pipeline toward one field plus vsync wait. That is still above Visor's ~20 ms; matching it would require scanning out strips before the field completes, which is a display-architecture change that none of the fixes above covers.
