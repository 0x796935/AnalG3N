# Analog 5.8 GHz FPV RF/signal standards vs. OpenDJI-Analog code constants

Scope: real-world parameters of analog FPV links (VTX/VRX as built), then every place in the local repo (`/Users/mg/Downloads/OpenDJI-Analog`, read-only, working tree of 2026-12-11) where they are used. Reference source trees were read (not built) from shallow clones in `/private/tmp/claude-501/s/009525546031/scratchpad/refsrc/` (OpenVTx @20dee4e, rx5808-pro-diversity @2e64276, hacktv codeberg @c19b323, sdrangel @adc8836).

## 1. 5.8 GHz channel tables (centre frequencies, MHz)

### Takeaway
Bands A, B, E, F, R are identical in every primary source and in the user's code. "L / LowRace" is ambiguous: two different sets circulate (5362…5621 and 5333…5613). OpenVTx and rx5808-pro-diversity use 5362…5621. The user's code labels the 5333 set "L" and the 5362 set "D". U/O/H/X have no primary source here. The Sparrow2 tuner cannot reach 18 of the 88 table entries.

### Cited Findings
- OpenVTx firmware table (`src/src/common.c:28-33`): A 5865 5845 5825 5805 5785 5765 5745 5725; B 5733 5752 5771 5790 5809 5828 5847 5866; E 5705 5685 5665 5645 5885 5905 5925 5945; F 5740 5760 5780 5800 5820 5840 5860 5880; R 5658 5695 5732 5769 5806 5843 5880 5917; "LowRace" 5362 5399 5436 5473 5510 5547 5584 5621. The same A–R rows ship as Betaflight `vtxtable band … CUSTOM` lines in its Eachine TX526/TX801 targets. — [OpenVTx common.c](https://github.com/OpenVTx/OpenVTx/blob/master/src/src/common.c), [OpenVTx Eachine_TX526.h](https://github.com/OpenVTx/OpenVTx/blob/master/src/src/targets/Eachine_TX526/Eachine_TX526.h)
- rx5808-pro-diversity has the same A/B/E/F rows plus "C / Immersion Raceband" 5658…5917. Under `USE_LBAND` it adds "D / 5.3" 5362 5399 5436 5473 5510 5547 5584 5621. — [rx5808-pro-diversity channels.cpp](https://github.com/sheaivey/rx5808-pro-diversity/blob/master/src/rx5808-pro-diversity/channels.cpp)
- RX5808 tuning: `_CHANNEL_REG_FLO(f) ((f - 479) / 2)`. The LO sits 479 MHz below the RF (IF = 479 MHz) and has 2 MHz steps, so odd-offset channels land ±1 MHz from nominal in stock RX5808 receivers. — [rx5808-pro-diversity channels.cpp](https://github.com/sheaivey/rx5808-pro-diversity/blob/master/src/rx5808-pro-diversity/channels.cpp)
- Betaflight: with FACTORY the FC sends band/channel and the VTX uses its own table. With CUSTOM the FC sends the frequency. IRC Tramp and RTC6705 VTXs support only CUSTOM. Band letters are not standardised across VTXs. — [Betaflight VTX Tables](https://betaflight.com/docs/wiki/guides/current/VTX-Tables), [Oscar Liang SmartAudio/Tramp vtxtables](https://oscarliang.com/smartaudio-tramp-vtx-control-vtxtables)
- LowRace conflict: one Betaflight VTX-table example defines band 6 "LowRace" L as 5333 5373 5413 5453 5493 5533 5573 5613 (FACTORY). Oscar Liang's Speedybee TX1600 example and an IntoFPV "corrected LowRace" thread use 5362…5621. This comes from search-result snippets; I did not fetch the pages themselves. — [Betaflight VTX Tables](https://betaflight.com/docs/wiki/guides/current/VTX-Tables), [Oscar Liang TX1600 review](https://oscarliang.com/speedybee-tx1600-ultra-vtx/), [IntoFPV thread](https://intofpv.com/archive/index.php/thread-24827.html)
- RX5808 module spec sheet: receive range 5705–5945 MHz, with the 8-channel E-band list printed (5705 5685 5665 5645 5885 5905 5925 5945). — [RX5808 Spec V1 (PDF)](https://mikrocontroller.net/attachment/172723/RX5808-Spec-V1.pdf)
- RTC6705 TX synthesiser: 8 MHz crystal, R=400 gives a 20 kHz reference, F_RF = 2·(N·64+A)·20 kHz, so 40 kHz resolution. Specified range 5725–5865 MHz, default 5865 MHz. — [RTC6705 datasheet (PDF)](https://der-frickler.net/_media/modellbau/fpv/sky-rf/rtc6705-dst-001.pdf)
- OpenVTx RTC6705 driver accepts 5000–5999 MHz (`MIN_FREQ 5000`, `MAX_FREQ 5999`, `src/src/rtc6705.h`). — [OpenVTx rtc6705.h](https://github.com/OpenVTx/OpenVTx/blob/master/src/src/rtc6705.h)
- Real carriers deviate from nominal: one simulation-only SDR project notes that "the mean frequency can be off by about a MHz" (hearsay/simulation). — [snokvist/wsdr-studio PR #30](https://github.com/snokvist/wsdr-studio/pull/30)

### Code check (channel tables)
| Location | Code value | Reference | Verdict / effect |
|---|---|---|---|
| `sdr/s2_sdr_daemon.c:360-372` `BAND_FREQ` rows A,B,E,F,R; `mods/mods/analog-menu/analog_menu.c:243-247` `AM_BAND_FREQ` rows 0-4 | A/B/E/F/R exactly as OpenVTx/rx5808 | OpenVTx common.c, rx5808 channels.cpp | **Matches.** The two tables are identical to each other. |
| `s2_sdr_daemon.c:366` / `analog_menu.c:248` band "L" (index 5) | 5333 5373 5413 5453 5493 5533 5573 5613 | OpenVTx "LowRace" and rx5808 "D/5.3" = 5362…5621. One Betaflight example uses 5333…5613 as L. | **Differs (naming).** A pilot whose VTX runs OpenVTx (or a Betaflight vtxtable using the 5362 set) and who picks "L1" gets 5333 instead of 5362, 29 MHz off: no picture, or a weak adjacent image. The 5362 set exists in the code as "D" (index 6). Suggest renaming or labelling it "D (= LowRace on OpenVTx/RX5808)". |
| `s2_sdr_daemon.c:367` "D" (index 6) | 5362…5621 | = OpenVTx LowRace / rx5808 D | Matches values. Only the label differs. |
| `s2_sdr_daemon.c:368-371` U, O, H, X | U 5325…5486 (23 MHz step), O 5474…5600 (18 MHz step), H 5653…6003 (50 MHz step), X 4990…5200 (30 MHz step) | No primary source found | **Unverified.** |
| `s2_sdr_daemon.c:375-379` `mhz_to_nf` and `sdr/s2_ap_hook.c:387-388` | NF = 2284 + (MHz−5470). The AP hook comment says NF 0x08ec = 5470.5 MHz. `sdr/README.md:198`: `tune 0a3c # 5806.5 MHz (Raceband R5)` | Nominal channel centre | **Differs by +0.5 MHz.** Every channel is tuned 0.5 MHz high. That is harmless: stock RX5808s are ±1 MHz (2 MHz LO steps), VTX error is about ±1 MHz, and it is about 1–2 % of the deviation. The result is a small DC offset in the discriminator output, which the DC tracker and sync clamp remove. |
| Tunable windows 5130–5249 and 5470–5969 (`s2_sdr_daemon.c:377-378`, `analog_menu.c:255-259` `am_tunable`) | — | Table entries | **Missing coverage:** L1–L4 (5333–5453), D1–D3 (5362–5436), U1–U7 (5325–5463), H8 (6003) and X1–X5 (4990–5110) cannot be tuned, 18 of 88 entries. The menu greys these out correctly. All 40 A/B/E/F/R channels are reachable. |

### Inferences
- LowRace users are the ones a band-letter mismatch would affect. Showing the MHz next to the letter in the menu removes the ambiguity cheaply.

### Gaps
- No primary source for the U/O/H/X rows. I could not confirm which VTX vendors (Rush, TBS, Foxeer) put what under those letters.

## 2. FM video modulation: deviation, bandwidth, pre-emphasis, receiver chip

### Takeaway
No published primary spec gives FPV video deviation. On the RTC6705 it is set by the external VT_Mod network into the VCO, and the datasheet only specifies 1 Vpp / 75 Ω video in. The figures in circulation (about 4–8 MHz p-p, 11.5–17 MHz occupied bandwidth) are simulations or single-tool estimates. Neither chip datasheet specifies any video pre-emphasis; only the audio subcarriers have pre-emphasis (12 kHz corner). The RX5808 outputs 1.0 ±0.1 Vpp video over 0–8 MHz bandwidth and has −90 dBm typical sensitivity.

### Cited Findings
- RTC6705 (the standard VTX chip): video input 75 Ω, 1 Vpp (reference design). Video enters on pin 10 "VT_Mod, modulation input for Video". There is no deviation spec and no video pre-emphasis row. PA output is +13 dBm (PAOUT2) or +2 dBm (PAOUT1). Phase noise is −90 dBc/Hz at 100 kHz and −115 dBc/Hz at 1 MHz. — [RTC6705 datasheet (PDF)](https://der-frickler.net/_media/modellbau/fpv/sky-rf/rtc6705-dst-001.pdf)
- OpenVTx (open VTX firmware) defines the RTC6705 registers (0x06 `AudioModulatorControlRegister`, 0x07 PA). Its source has no deviation or pre-emphasis setting, so video deviation stays at the hardware/default value. — [OpenVTx rtc6705.h](https://github.com/OpenVTx/OpenVTx/blob/master/src/src/rtc6705.h)
- RX5808 spec sheet: "Wideband FM", NTSC/PAL; sensitivity −88 min / −90 typ dBm; video bandwidth 0–8.0 MHz; video out 0.9 / 1.0 / 1.1 Vp-p into 75 Ω; audio carrier 6.5 MHz; RF input 50 Ω. No de-emphasis listed. — [RX5808 Spec V1 (PDF)](https://mikrocontroller.net/attachment/172723/RX5808-Spec-V1.pdf)
- RTC6715 (RX5808 chip): single-chip CMOS FM receiver with LNA, mixer, IF amp, FM demodulator, audio demodulators (6 / 6.5 MHz), AGC. Advertised sensitivity −85 dBm, 24 pin-selectable channels, 5725–5865 MHz (Scribd copy of RTC6715-DST-001 V0.2, Sep 2007; third-party upload, truncated). — [RTC6715 datasheet (Scribd)](https://www.scribd.com/document/370537412/rt)
- RX5808 module listings give RSSI output 0.7–2.2 V over −30 to −90 dBm. One listing reuses an MM238R datasheet and says "video polarity negative" (reseller data, treat as typical). — [RaceDayQuads RX5808 listing](https://www.racedayquads.com/products/5-8ghz-rx5808-90dbm-wireless-audio-video-receiver-module), [flymod MM238R](https://flymod.net/en/item/receiver_skyzone_mm238r_58g)
- Deviation estimates (simulation / hearsay): wsdr-studio labels a simulated NTSC FPV signal "deviation 8 MHz p-p", and notes "deviation, pre-emphasis and the sound subcarrier are assumptions until measured. With pre-emphasis the deviation reads about half." Its author tested this on simulated signals only. — [snokvist/wsdr-studio PR #30](https://github.com/snokvist/wsdr-studio/pull/30)
- fpv-fm-emulator (Pluto/HackRF generator checked against a real FPV detector): a realistic VTX profile is colour bars with 4.43 MHz subcarrier plus wide FM, occupied bandwidth about 17 MHz. Another note in the same project gives about 11.5 MHz at −30 dB. — [Zapadenec1982/fpv-fm-emulator](https://github.com/Zapadenec1982/fpv-fm-emulator)
- For comparison, hacktv's satellite PAL-FM mode uses 16 MHz/V (±8 MHz for 1 V) with a 6.5 MHz FM mono subcarrier at 50 µs audio pre-emphasis, and no video pre-emphasis in that config (`src/video.c` `vid_config_pal_fm`). — [hacktv video.c](https://codeberg.org/fsphil/hacktv/src/branch/master/src/video.c)
- SDRangel ATV demod: FM deviation is set as a percentage of channel bandwidth and is accurate only with the atan2-differentiator ("FM3") algorithm. There is no audio-subcarrier demod. — [SDRangel demodatv readme](https://github.com/f4exb/sdrangel/blob/master/plugins/channelrx/demodatv/readme.md)

### Code check (FM front end, discriminator, de-emphasis)
| Location | Code value | Reference | Verdict / effect |
|---|---|---|---|
| `sdr/s2_ap_hook.c:680-681` radio bw | L1C bw=4 → "10 MHz / 15.36 MSPS" (bw=5 = 20 MHz / 30.72 MSPS) | Occupied BW about 11.5–17 MHz (estimates above); RX5808 video BW 8 MHz | **Differs (narrower).** A 10 MHz channel cuts the outer FM sidebands of a wide-deviation VTX. Expected effects: some luma/chroma nonlinearity (differential gain/phase, saturation shift on bright colours) and an earlier FM threshold (clicks) on hot VTXs. The upside is that most of the 6.0/6.5 MHz audio-subcarrier sidebands are cut. Unmeasured: it needs a real-VTX A/B against bw=5. |
| `sdr/fm_s8_ap.h:1-7`, `s2_cp_hook.c:3,12` discriminator scale | 127 codes = π rad/sample, so full scale ±fs/2: ±7.68 MHz @15.36 MSPS (60.5 kHz/code), ±5.12 MHz @10.24 M, ±3.84 MHz @7.68 M FAST B/W | Deviation about ±2–4 MHz peak (estimates) | **Matches at 15.36/10.24 MSPS.** At 15.36 M, video uses about 70–130 codes (6–7 bits). **Risk at 7.68 MSPS FAST B/W** (`s2_ap_hook.c:1123`): a hot VTX (±4 MHz) plus carrier error can exceed ±3.84 MHz. The phase then wraps and highlights flip to black (inverted "comet" pixels). |
| `sdr/test_fm_cvbs.c:211,2083,2401-2405` synthetic test deviation | ±2.2 MHz (4.4 MHz p-p); scenarios 2.6 MHz/unit and "hot VTX" 4 MHz/unit + 1.5 MHz offset | Estimates 4–8 MHz p-p | **Plausible.** The tests span the published estimates. Gain is auto-normalised from sync height (below), so the absolute deviation is not hard-coded anywhere. |
| De-emphasis (grep `emphas`, `deemph` across `sdr/`, `mods/`) | None | No video pre-emphasis in RTC6705 / RX5808 specs | **Matches** (absent on both sides). If some VTX did pre-emphasise (wsdr note, unverified), the picture would show over-sharpened edges and ringing. |
| `sdr/fm_cvbs_demod.c:1986` (FAST B/W) | M7 4-tap [1,1,1,1]/4 boxcar before 2:1 decimation | — | Nulls at fs/4 and fs/2 of 15.36 M. About −6.8 dB at 5 MHz offset on the complex signal; a design choice with no reference. |

### Inferences
- `fm_cvbs_demod.c` derives levels from measured sync height, not from a deviation constant (`fm_cvbs_demod.c:449-467`, `2965-2973`). So deviation differences between VTXs affect only SNR and wrap headroom, not brightness.

### Gaps
- No primary measured FPV video deviation found (no datasheet value, no OpenVTx setting). A single capture of a real VTX with the user's own 15.36 MSPS I/Q (sync tip to white in kHz) would settle it.
- RTC6715 IF bandwidth, de-emphasis and IF frequency in the datasheet itself were not readable (the ozdisan PDF returned HTTP 400). IF = 479 MHz is inferred from rx5808 firmware.

## 3. Audio subcarriers

### Takeaway
FPV VTXs based on the RTC6705 put FM audio subcarriers at 6.0 MHz (L) and 6.5 MHz (R / mono), 25–30 dB below the video carrier, with ±25 kHz test deviation and 12 kHz pre-emphasis corner. Receivers (RX5808) output 6.5 MHz audio. In the demodulated baseband they appear as 6.0/6.5 MHz tones above the luma/chroma band. The user's code has no 6.0/6.5 MHz trap.

### Cited Findings
- RTC6705: "two modulated audio subcarriers at 6MHz and 6.5MHz"; video-to-audio carrier ratio −30 to −25 dBc (no video/audio in); THD 1 % at 1 kHz with ±25 kHz deviation; pre-emphasis 3 dB corner 12 kHz; audio SNR 56 dB with pre-/de-emphasis. — [RTC6705 datasheet (PDF)](https://der-frickler.net/_media/modellbau/fpv/sky-rf/rtc6705-dst-001.pdf)
- RX5808: audio carrier 6.5 MHz; audio out 0.5–2.0 Vp-p. — [RX5808 Spec V1 (PDF)](https://mikrocontroller.net/attachment/172723/RX5808-Spec-V1.pdf)
- RTC6715 has two audio subcarrier demodulators (6 / 6.5 MHz). Its audio test condition is a 1 kHz tone at ±25 kHz. — [RTC6715 datasheet (Scribd)](https://www.scribd.com/document/370537412/rt)

### Code check
| Location | Code value | Reference | Verdict / effect |
|---|---|---|---|
| Whole `sdr/` tree (grep `6.5`, `6500000`, `subcarr`, `notch`, `audio`) | No 6.0/6.5 MHz notch | Subcarriers −25..−30 dBc at 6.0/6.5 MHz | **Missing (low priority).** At 15.36 MSPS baseband (Nyquist 7.68 MHz) a surviving 6.5 MHz tone sits above chroma. The 3/5-tap luma LPF (`fm_cvbs_demod.c:1945-1979`) only partly suppresses it. Likely visible effect on VTXs with audio enabled: a faint fine vertical stripe or moiré that shimmers with sound. Mitigating factor: the 10 MHz radio filter (bw=4) already attenuates the subcarrier's RF sidebands at ±6 MHz. **Check:** on the 10.24 MSPS 3:2 path (`s2_ap_hook.c:869`, Nyquist 5.12 MHz), residual 6.0/6.5 MHz content would alias to about 4.24/3.74 MHz. That lands in the PAL/NTSC chroma band and would show as cross-colour. Whether the 3:2 interpolator band-limits first is not documented in the code. |

### Gaps
- Not checked: which commercial VTXs leave the audio subcarrier on with no microphone fitted.

## 4. Composite video as FPV cameras output it (NTSC-M / PAL-B/G)

### Takeaway
The code's line rates, subcarrier frequencies, field lengths, sync/V-sync detectors and NTSC burst window match the standards. Two systematic differences: (a) the video span is always 2.5 × sync height (the NTSC 100/40 ratio); PAL is 700/300 = 2.333, so PAL luma comes out about 6.7 % low. (b) The ACC burst target is 0.15 of the span, against a standard 0.20 (NTSC 20 IRE half-amplitude; PAL 150 mV / 750 mV-equivalent). The PAL burst window and burst centre are 0.3 µs / 0.175 µs early.

### Cited Findings (standards, via hacktv's encoder tables, which state the BT.470/SMPTE tolerances)
- PAL (625/50): hsync 4.70 ±0.20 µs; equalising 2.35 ±0.10 µs; broad 27.30 ±0.10 µs; burst starts 5.6 ±0.1 µs after sync leading edge, width 2.25 ±0.23 µs (10 cycles), burst level 3/7 of white−blanking (300 mV p-p); active 51.95 µs starting 10.40 µs; 576 active lines; fsc 4,433,618.75 Hz; levels sync 1.00, blank 0.76, white 0.20 (so blanking is 0.30 of sync→white). — [hacktv video.c `vid_config_pal_i`](https://codeberg.org/fsphil/hacktv/src/branch/master/src/video.c)
- NTSC-M (525/59.94): hsync 4.70 µs; equalising 2.30 ±0.10 µs; broad 27.10 µs; burst starts 5.3 ±0.1 µs, width 2.5 ±0.28 µs (9 cycles), burst level 4/10 of white−blank (40 IRE p-p); active 52.90 µs starting 9.20 µs; 480 active lines; fsc 39.375/11 MHz = 3,579,545.45 Hz; frame rate 30000/1001; levels sync 1.0, blank 0.75, black 0.703125 (7.5 IRE setup), white 0.125 (so blanking is 0.2857 of span). — [hacktv video.c `vid_config_ntsc_m`](https://codeberg.org/fsphil/hacktv/src/branch/master/src/video.c)
- Burst phase: NTSC 180°; PAL alternates 135°/225° line by line (±45° about −U, flagging V-switch). — [Wikipedia: Colorburst](https://en.wikipedia.org/wiki/Colorburst)
- FPV cameras: Caddx Infra V2 is specified as CVBS PAL, 50 fps. The Caddx Gazer is listed at 720×576 output. RunCam listings say "4:3 PAL/NTSC" (switchable). Vendor/retailer data. — [Caddx Infra](https://caddxfpv.com/products/caddxfpv-infra-camera), [GetFPV Caddx Gazer](https://www.getfpv.com/caddx-gazer-analog-fpv-camera.html)
- Oscar Liang tested PAL vs NTSC on RunCam Eagle and Eagle 2 and found no consistent latency advantage. He kept PAL. — [Oscar Liang camera latency](https://oscarliang.com/fpv-camera-latency)

### Code check (timing & levels)
| Location | Code value | Reference | Verdict / effect |
|---|---|---|---|
| `fm_cvbs_demod.c:255,288,295,551-555,2951,3856-3857` line rates | 15625.0 Hz; 15734.2657 / 15734.265734 Hz (6.83 samples/line gap @15.36 M) | 15625; 4.5 MHz/286 = 15734.2657 | **Matches.** |
| `fm_cvbs_demod.c:495-496,583,2844` fsc | 3579545.454545; 4433618.75 | 315/88 MHz; 4,433,618.75 | **Matches.** |
| `fm_cvbs_demod.c:1189,2823,3907,4711` field lines | wrap at 313/263; field_lines 312/262 with re-anchoring at each V-sync | 312.5 / 262.5 interlaced; 312 / 262 for "240p/288p" progressive cameras | **Matches.** Both interlaced and progressive line counts lock. |
| `fm_cvbs_demod.c:578-579,2824-2825` active area | first active 23 (PAL) / 20 (NTSC), 0-based; 288 / 240 lines | PAL 287.5 active per field from line 23.5; NTSC 242.5 from line 21 (480 in DVD convention) | **Matches** (240 is the usual digitised crop; 2.5 lines dropped). |
| `fm_cvbs_demod.c:1023` H-sync min width | ≥2.0 µs | Hsync 4.7 µs; equalising 2.30/2.35 µs | **Matches.** Equalising pulses also pass, but the 0.80-line phase gate (`:1032`) rejects half-line pulses. |
| `fm_cvbs_demod.c:1024` V-sync broad | ≥13.0 µs | Broad 27.1 / 27.3 µs | **Matches** (2× margin). |
| `fm_cvbs_demod.c:2859-2860` sync-tip window | 0.9–3.8 µs | Inside the 4.7 µs sync | **Matches.** |
| `fm_cvbs_demod.c:2861-2862` blanking window | 5.2–8.6 µs | Back porch ends at 9.2 µs (NTSC) / 10.4 µs (PAL), but the burst occupies 5.3–7.8 / 5.6–7.85 µs | **Matches (minor).** The window spans about 12 (NTSC) / 15 (PAL) subcarrier cycles, so the burst mostly averages out. Residual DC bias is below about 1 % of burst amplitude. |
| `fm_cvbs_demod.c:590-591,2863-2864` burst window | 5.3–7.8 µs for both standards | NTSC 5.3 + 2.5 = 7.8 µs; PAL 5.6 + 2.25 = 7.85 µs | **NTSC matches exactly. PAL differs:** it starts 0.3 µs early, on the burst rise, so about 1.3 of 11 cycles are blank. Measured burst amplitude reads about 10–12 % low and phase is unbiased. Through the PAL ACC, saturation comes out slightly high. |
| `fm_cvbs_demod.c:804,3211` `cb_mid` | 6.55 µs | NTSC burst centre 6.55 µs; PAL 6.725 µs | NTSC matches. PAL is 0.175 µs early; only the frequency-drift phase correction uses it, so the effect is negligible. |
| `fm_cvbs_demod.c:445,447,1005,2965,4224` blanking fraction | 0.286 / 0.2857 of sync→white (fallback init) | NTSC 40/140 = 0.2857; PAL 300/1000 = 0.30 | NTSC matches. PAL differs, but this is only a fallback when no sync height has been measured. |
| `fm_cvbs_demod.c:452,467,2971` video span | `video_span = sync_h × 2.5` for both standards | NTSC 100/40 = 2.5; **PAL 700/300 = 2.333** | **Differs for PAL** (production TBC path `:2971`). PAL white maps to 255 × 2.333/2.5 ≈ 238. Luma and chroma (`c_scale`, `y_scale`, `:3213-3214`) are both about 6.7 % low, so PAL pictures look slightly dim or grey-white unless a later contrast stage compensates. Fix: `is_pal ? 2.3333f : 2.5f`. |
| NTSC black setup (grep `setup`, `7.5`) | Black = blanking (0 IRE) | NTSC-M has 7.5 IRE setup (hacktv black 0.703 vs blank 0.75); NTSC-J and many CMOS cameras use 0 | **Missing / unverified.** If a camera outputs 7.5 IRE setup, black renders at about 19/255 (raised blacks, washed-out contrast). |
| `fm_cvbs_demod.c:796-802,3126` ACC target | 0.15 of the 100-IRE span, PAL only (`is_pal ? acc_mul : 1`) | Burst half-amplitude = 20 IRE = 0.20 of span (NTSC). PAL 150 mV ≈ 0.20 of the code's 2.5×sync span | **Differs (documented as deliberate rolloff compensation).** With a nominal burst, `acc_mul` = 0.75 and the 0.85 clamp applies, so `c_gain` 2.15/2.35 is an empirical saturation trim. **NTSC has no ACC**, so NTSC saturation follows RF/IF rolloff at 3.58 MHz and changes with tuning offset and filter bandwidth. |
| `fm_cvbs_demod.c:613-702,625` PAL V-switch | 2-line instant acquire assuming consecutive bursts differ by ±90° | 135° vs 225° (90° apart) | **Matches.** |
| `fm_cvbs_demod.c:149,813,2077` NTSC V sign | `fmcvbs_ntsc_vflip = 1` → `v_sign_f = +1` | NTSC V axis convention | Empirical sign (project memory says the test encoder was wrong). No standard conflict found. |
| `fm_cvbs_demod.h:28` `CVBS_LINE_BUF_N 2400` | Up to 30.72 MSPS PAL (1966 samples/line) | — | Matches. |

### Inferences
- The PAL 2.5 vs 2.333 ratio is the clearest standards bug. NTSC calibration (and the synthetic NTSC tests at `test_fm_cvbs.c:2083`) would hide it, because NTSC is exactly 2.5.

### Gaps
- No primary source found for which FPV cameras output true 240p/288p progressive (non-interlaced) video or non-standard sync. The 312/262 modulo handles both, so this affects field-parity/deinterlace logic only. Also not found: whether FPV CMOS cameras use the 7.5 IRE setup in NTSC.
- OSD chips (AT7456E/MAX7456) were not researched. They insert text in active video only and do not alter sync timing.

## 5. Signal levels, sensitivity and FM threshold

### Takeaway
The RTC6705 itself outputs +13 dBm (20 mW). Commercial VTXs add PAs for 25–1600 mW in steps such as 25/100/200. The RX5808 is specified at −90 dBm typical (−88 min). FM video shows a threshold: sparkles appear below a C/N threshold, and PLL/tracking demodulators extend it by several dB. The code's dBm readouts are uncalibrated heuristics.

### Cited Findings
- RTC6705 PA: +13 dBm max (PAOUT2) or +2 dBm (PAOUT1). — [RTC6705 datasheet (PDF)](https://der-frickler.net/_media/modellbau/fpv/sky-rf/rtc6705-dst-001.pdf)
- OpenVTx targets ship power tables `vtxtable powervalues 1 25 100 200` and `1 25 200` (mW). — [OpenVTx targets](https://github.com/OpenVTx/OpenVTx/tree/master/src/src/targets)
- The Speedybee TX1600 is a 1.6 W analog VTX. — [Oscar Liang TX1600 review](https://oscarliang.com/speedybee-tx1600-ultra-vtx/)
- RX5808 sensitivity −88 min / −90 typ dBm. — [RX5808 Spec V1 (PDF)](https://mikrocontroller.net/attachment/172723/RX5808-Spec-V1.pdf); RTC6715 listing says −85 dBm — [Scribd](https://www.scribd.com/document/370537412/rt)
- FM video threshold: a discriminator-type demod shows "sparklies" once C/N falls below threshold. Threshold-extension (carrier-tracking / PLL) demodulators work several dB lower. One patent reports an optimal PLL demod still gives a faint picture about 8.5 dB below the C/N where sparklies first appear. — [US4918532A](https://patents.google.com/patent/US4918532), [US4698598A](https://patents.google.com/patent/US4698598)

### Code check
| Location | Code value | Reference | Verdict / effect |
|---|---|---|---|
| `s2_sdr_daemon.c:1753,1922,2008,2998` dBm estimate | `-112 + 20log10(rms) − 10 (+gain_atten)`, clamp −115…−20 | RX5808 −90 dBm sensitivity; RSSI 0.7–2.2 V over −90…−30 dBm | **No reference calibration** (comment `:1921` says rms 3 is about −102 dBm). Only labels are affected. Reading "−95 dBm" with a clean picture would not contradict RX5808 specs, because the Sparrow2 front end differs. |
| `s2_sdr_daemon.c:1781` quick-scan detect | best ≥ 2×median + 450 (rms×100) | — | Heuristic; no standard applies. |
| Threshold handling: click blanker (`fm_cvbs_demod.h:10`), envelope-gated, MRC dual-antenna (`s2_ap_hook.c:1123`), flywheels | — | Threshold extension literature | **Consistent with practice.** Click blanking and 2-antenna MRC (about +3 dB) are recognised threshold-extension measures. |

### Gaps
- No independent measured RX5808 sensitivity beyond vendor sheets. No primary source on the C/N at which analog FPV goggles show sparkles.

## 6. Glass-to-glass latency of analog FPV

### Takeaway
The analog RF link adds about 1 ms. Total glass-to-glass is dominated by camera (about 5–37 ms) and display. Measured analog totals are about 15–35 ms.

### Cited Findings
- Oscar Liang (2017), Eagle 2 camera into display directly: avg 24.6 ms (min 15.2, max 33.8). Via VTX03 + Uno/True-D VRX: avg about 25.2–25.3 ms. "analog VTX and VRX add roughly 1ms of delay". — [Oscar Liang VTX/VRX latency](https://oscarliang.com/vtx-vrx-latency-analog/)
- Oscar Liang (2021) camera latency, LED + photo-transistor at 10 kHz, 500 samples: best analog minimum 5 ms (RunCam Nano 4, Foxeer Monster Pro Mini/Micro); best analog average 13 ms (RunCam Nano 4); typical averages 14–28 ms; worst 37 ms (Caddx SDR1, RunCam Eagle 3). Eagle NTSC 17/32/45 vs PAL 27/36/46 ms; Eagle 2 NTSC 17/26/33 vs PAL 15/25/34 ms. — [Oscar Liang camera latency](https://oscarliang.com/fpv-camera-latency)
- A 240 fps action-camera test (±4 ms) gave analog 17 ms vs DJI O4 33 ms at 100 fps (secondary report via search snippet). — [Oscar Liang BetaFPV Artlynk review](https://oscarliang.com/betafpv-artlynk/)
- Claims of sub-1 to 2 ms analog totals ([uavmodel blog](https://blog.uavmodel.com/analog-vs-hdzero-vs-walksnail-avatar-in-2026-the-ultimate-latency-test/), [ameblo](https://ameblo.jp/dsfsdfdsfdrfdsfdsf/)) give no method and contradict the measurements above. Treat them as unreliable.

### Inferences
- An analog-link goggle matches a classic analog receiver if it adds about one field (16.7/20 ms) or less on top of the camera. A software pipeline that buffers a whole field before scan-out (TBC strip, deinterlace) costs at least one field of extra latency compared with an RX5808 + CRT/LCD chain.

### Gaps
- No Chris Rosser or Joshua Bardwell primary latency tables were fetched.
