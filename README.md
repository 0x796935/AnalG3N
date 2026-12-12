<div align="center">

<img src="docs/media/banner-v10.png" alt="AnalG3N v10: analog 5.8 GHz FPV on DJI Goggles 3, about 52 ms glass-to-glass, 8 ms decode per field" width="100%">

<br><br>

<p>
  <a href="https://codeberg.org/yi5/AnalG3N"><img src="https://img.shields.io/badge/Primary%20Repo-Codeberg-2185D0?style=flat-square&logo=codeberg&logoColor=white&labelColor=1B2430" alt="Primary Repo: Codeberg"></a>
  <a href="https://codeberg.org/yi5/AnalG3N/src/branch/main/CHANGELOG.md"><img src="https://img.shields.io/badge/Release-v10%20preview%20%C2%B7%20new%20decoder%2C%2052%20ms%20glass--to--glass-00A89B?style=flat-square&labelColor=1B2430" alt="Release v10 preview: new decoder, 52 ms glass-to-glass"></a>
  <a href="#supported-hardware"><img src="https://img.shields.io/badge/Goggles-DJI%20G3%20%7C%20N3-0284C7?style=flat-square&labelColor=1B2430" alt="DJI Goggles 3 and N3"></a>
  <a href="https://codeberg.org/yi5/AnalG3N/src/branch/main/SECURITY.md"><img src="https://img.shields.io/badge/RF%20Mode-100%25%20RX--Only-16A34A?style=flat-square&labelColor=1B2430" alt="100% RX-Only"></a>
  <a href="https://codeberg.org/yi5/AnalG3N/src/branch/main/LICENSE"><img src="https://img.shields.io/badge/License-GPL--3.0-D97706?style=flat-square&labelColor=1B2430" alt="GPL-3.0 License"></a>
  <a href="https://github.com/LAP87/OpenDJI"><img src="https://img.shields.io/badge/Fork%20of-LAP87%2FOpenDJI-6366F1?style=flat-square&logo=github&logoColor=white&labelColor=1B2430" alt="Fork of LAP87/OpenDJI"></a>
</p>

**[Live Showcase](#see-it-running-inside-stock-goggles)** &nbsp;·&nbsp; **[What It Does](#everything-analg3n-unlocks)** &nbsp;·&nbsp; **[Cascade UI &amp; QoL](#cascade-ui-themes-audio--oled-wallpapers)** &nbsp;·&nbsp; **[USB Mirror &amp; OBS](#1080p-usb-c-screen-mirror--obs-bridge)** &nbsp;·&nbsp; **[Quick Start](#quick-start)** &nbsp;·&nbsp; **[Under the Hood](#under-the-hood)** &nbsp;·&nbsp; **[Safety &amp; Uninstall](#safety-kill-switch--uninstall)**

</div>

---

> [!CAUTION]
> ## ⚠️ Deprecated — no longer maintained
>
> **AnalG3N is no longer actively developed by its author.** I'm now contributing my work upstream to **[Tinkerglass](https://discord.gg/5CBWYjtEAq)** instead, so that there's one well-organised project that mods both the **DJI Goggles 3** *and* the **N3**. Tinkerglass is already a bit further along on G3 analog; it does **not** support the N3 yet, and they're specifically looking for people with **N3 hardware** who can help bring support over.
>
> **This repository stays up as an archive.** Anyone is welcome to **fork it and take it over** — just open it up and run with it. All code here may be **freely copied, reused and relicensed-forward under its existing terms** (GPL-3.0 for the project; the radio port under `sdr/tg/` is AGPL-3.0 — keep those headers). No permission needed beyond honouring those licenses.
>
> 👉 **Come help build the combined G3 + N3 project:** https://discord.gg/5CBWYjtEAq

> [!TIP]
> **Yes, we know what you just read.** Relax: it stands for **Anal**og + **G3** + **N**3.
> We strictly keep `nal` lowercase so your eyes lock onto *Analog* (5.8 GHz CVBS FPV) and not an HR complaint. Your goggles are finally getting native dual-antenna analog video without strapping a brick to the front, so **please don't make it weird.**

> [!NOTE]
> **Primary Repository & Attribution:** **AnalG3N** is maintained on **[Codeberg (`codeberg.org/yi5/AnalG3N`)](https://codeberg.org/yi5/AnalG3N)** and automatically mirrored to **[GitHub](https://github.com/0x796935/AnalG3N)**.
> It is an independent GPL-3.0-licensed fork of **[LAP87/OpenDJI](https://github.com/LAP87/OpenDJI)**. All original upstream Sparrow2 die research, DUML/root tooling, and the `odji-mods` loader architecture belong to **[LAP87](https://github.com/LAP87/OpenDJI)**.

---

## See It Running Inside Stock Goggles

No analog bay, no AV-in dongle, no soldering, and no permanent radio flash. **AnalG3N** runs a volatile Cortex-M7 FM/MRC demodulator directly inside your goggles' built-in **Sparrow2** 5.8 GHz radio and presents smooth, tear-free analog video natively on the micro-OLED, while switching back to 100% stock DJI O4 in one button press.

> [!IMPORTANT]
> **Latest Analog FPV Upgrade (`v10` preview, branch `v10-rebuild`):**
> - **Rebuilt CVBS decoder (`sdr/cvbs/`):** line timing comes from a least-squares fit through the recent sync edges (outliers rejected), and every line is resampled onto a 640-px grid at the same offset from its sync, using a windowed-sinc filter. Colour comes from a 3-line adaptive comb with burst-referenced saturation and soft chroma coring. Still areas get temporal noise reduction, and concealment knows about scene cuts. Compared with v9.2 on the same recorded signal (one NTSC capture): no black line glitches, a sharper picture, half the noise on static walls and about a third of the weave combing.
> - **Faster on the goggles:** the renderer and the line resampler now run in half precision (fp16) on the G3's Cortex-A55, so each NEON instruction handles 8 pixels instead of 4. The work per field is split across 3 threads, and finished frames rotate through buffers instead of being copied. Live decode time is now **8.0 ms per field**, against about 11.4 ms for v9.2. The first v10 build took 16.2 ms, almost the whole 16.7 ms field budget, so its video queued up about one field behind the radio.
> - **Lower glass-to-glass latency: about 70 ms (v9.2) down to 52 ms (v10)**, measured with a phone camera filming a flashing PC screen and the goggle eyepiece ([method below](#before--after-v92--v10)). v10 was filmed at 240 fps on a single antenna; v9.2 was filmed at 120 fps with a faster-flashing test page, so treat the comparison as approximate.
> - **24 KiB USB transfers from the radio:** on a radio boot where `DUAL` (coherent ANT2+ANT3 combining) comes up cleanly, larger USB requests let it keep up in real time: concealed rows went from 23 % to 0, and overruns from 2-3 per second to 0. On roughly 2 of 3 radio boots DUAL still comes up in a slower sample layout (`dup=1`); after one re-clock attempt the daemon then falls back to the best single antenna.
> - **OLED refresh follows the video standard:** 59.94 Hz 1:1 for NTSC (lowest, steadiest latency) and 100 Hz only on a locked PAL signal. The user-selectable 100 Hz modes are gone.
>
> `v9.2.0` brought the 624 MHz CP DSP offload, native-resolution SHM3 scaler, colour/concealment hardening and the 4-mode deinterlacer; see the [changelog](CHANGELOG.md).

<table>
<tr>
<td width="50%" valign="top">
<img src="docs/media/live-dual-color.jpg" alt="Real live DJI Goggles 3 capture: Dual-Antenna MRC Full Color (QUALITY CLR) from Mobula8" width="100%"><br>
<b>Full-Color Dual-Ant MRC (<code>QUALITY CLR · 45-49 FPS</code>)</b><br>
Real live G3 capture (Mobula8, R5 5806 MHz): 10.24 MSPS 3:2 full NTSC/PAL chroma, zero green halo on bright highlights, selectable 4-mode deinterlacing (<code>ADAPTIVE</code> YADIF-lite), crisp Betaflight OSD, and locked tear-free <code>SYNC4</code> flips.
</td>
<td width="50%" valign="top">
<img src="docs/media/live-dual-fast.jpg" alt="Real live DJI Goggles 3 capture: Ultra-Range Dual-Antenna Coherent MRC (FAST B/W 52 FPS)" width="100%"><br>
<b>Ultra-Range Coherent MRC (<code>FAST B/W · 52 FPS</code>)</b><br>
Real live G3 capture: 2-transition coherent dual-antenna MRC at 7.68 MSPS with <code>0 overruns</code>, locking down to <b>0.0 dB C/N</b> ultra-fringe and hot VTXs (±4.5 MHz).
</td>
</tr>
</table>

<p align="center">
  <img src="docs/media/cascade-live.jpg" alt="AnalG3N v9.1 3-column Cascade UI floating over live Dual-Antenna MRC Analog FPV video" width="100%"><br>
  <em>The native 3-column <strong>AnalG3N v9.1</strong> Cascade UI floating over live 5.8 GHz Dual-MRC video, showing G3-gated <code>100HZ GENLOCK</code> and <code>DUAL MRC (ANT2+3)</code> selection.</em>
</p>

### Before / After: v9.2 → v10

<p align="center">
  <img src="docs/media/v9-vs-v10.png" alt="The same recorded 5.8 GHz signal decoded by v9.2 (left) and v10 (right)" width="100%"><br>
  <em>The same recorded signal (Mobula8, R5 5806 MHz, NTSC) decoded by <strong>v9.2 (left)</strong> and <strong>v10 (right)</strong>: the v9.2 black line glitch is gone, edges and OSD text are sharper, and colour is cleaner.</em>
</p>

<p align="center">
  <img src="docs/media/v10-live-r5.png" alt="Live v10 frame from the goggles' display buffer" width="70%"><br>
  <em>Live v10 frame read straight from the goggles' display buffer (fp16 decoder, R5, strong signal).</em>
</p>

| Live on Goggles 3 (R5, strong signal) | v9.2 | first v10 build | v10 now |
|---|---|---|---|
| Decoder time per field (`dec_us`) | ~11.4 ms (4 strips × ~2.85 ms) | 16.2 ms of 16.7 ms | **8.0 ms** |
| Video waiting for the decoder (`q_us`) | not measured | 13-19 ms | **0.5 ms** |
| Last sample of a field → frame ready (`arr2buf_us`) | not measured | 20-26 ms | **2.6 ms** |
| Frame ready → OLED flip (`buf2flip_us`) | not measured | ~2.5 ms | ~2.0 ms |
| **Glass-to-glass** (PC screen → goggle eyepiece) | ~70 ms (120 fps clip) | ~79 ms (120 fps clip) | **~52 ms** (240 fps, 18 switches, 45-60 ms) |

<p align="center">
  <video src="https://codeberg.org/yi5/AnalG3N/raw/branch/main/docs/media/latency-240fps-slowmo.mp4" controls muted playsinline width="360"></video><br>
  <a href="docs/media/latency-240fps-slowmo.mp4"><strong>▶ 240 fps slow-motion latency test (full clip, 88 s at 8x slow, muted)</strong></a><br>
  <em>Uncut 240 fps phone recording (1 frame = 4.17 ms). Each time the PC screen flips between white and black, a counter starts (yellow) and stops when the goggle eyepiece shows the new colour (green). The result stays on screen until the next flip. Across all 18 flips it takes 11-14 frames, 46-58 ms, with a median of about 50 ms. Step through the frames to count them yourself. Measured with <code>tools/latency_flash.html</code> and <code>tools/video_latency.py</code>, which cross-correlates the PC screen against the eyepiece brightness and scales slow-motion clips back to real time.</em>
</p>

<details>
<summary><strong>Why v10 is faster</strong></summary>

- **Half-precision NEON (fp16):** the G3's Cortex-A55 has FP16 vector arithmetic. The row renderer (`sdr/cvbs/cvbs_render.inc`) is written once and compiled twice, once for float and once for `_Float16`. The daemon picks the fp16 version when the kernel reports `HWCAP_ASIMDHP`, so an A53 without it falls back to float. Each vector instruction then handles 8 pixels instead of 4. On one A55 core the renderer went from 15.0 to 9.1 ms per field and the resampler from 4.3 to 3.0 ms. Output stays within about 55 dB PSNR of the float path, with no brightness or colour shift.
- **3 threads per field:** the daemon thread plus 2 helpers split line measurement, resampling and rendering into independent slices. Only the colour-burst phase tracking stays sequential.
- **No frame copies:** finished fields rotate through a pool of buffers instead of being copied into the history.
- **The result:** the decoder now finishes in about half the 16.7 ms field time, so the video no longer queues up behind it. In the first v10 build that backlog was about 15 ms of the latency.
- A/B on a live stream: append `set-fp16 0` or `set-fp16 1` to `analog.cmd`; the `[perf]` log line shows `fp16=` and the timings.

</details>

### Live Bench Showcase Video

<p align="center">
  <a href="docs/media/analg3n_showcase.mp4">
    <img src="docs/media/showcase-video-poster.jpg" alt="Watch 48s Live Bench Demo: DJI Goggles 3 Running Analog FPV + PC Mirror (Earlier Pre-MRC Build)" width="100%">
  </a><br>
  <a href="docs/media/analg3n_showcase.mp4"><strong>▶ Open Showcase Video (48 s · 60 FPS · Muted MP4)</strong></a> &nbsp;·&nbsp; <a href="https://codeberg.org/yi5/AnalG3N/raw/branch/main/docs/media/analg3n_showcase.mp4">Direct Raw Stream</a>
</p>

> [!NOTE]
> **Earlier-build footage:** This bench demo clip was recorded on an **earlier build**, *before* the **AnalG3N** rebrand, the upgraded 10.24 MSPS Dual-Antenna MRC (`0x0c` `ANT2+ANT3`) pipeline, 4-mode deinterlacing, vertical-jump / black-bar fixes, tear-free `SYNC4` atomic double-buffering, zero-green-halo chroma protection, hideable top bar, and 4:3 side antenna visual. The two live captures at the top were taken on the `v9.1` pipeline; the before/after section shows the current `v10` decoder.

---

## Everything AnalG3N Unlocks

<table>
<tr>
<td width="50%" valign="top">
<img src="docs/media/icons/vrx.svg" width="32" alt=""><br>
<b>Built-In 5.8 GHz Analog VRX + Clean 4:3 HUD</b><br>
Uses your goggles' internal Sparrow2 radio across <b>11 bands / 88 channels</b> (4.99-6.00 GHz), with auto-scan, 11×8 channel grid, <code>4:3</code> / <code>16:9</code> / <code>ZOOM</code>, hideable <code>TOP DEBUG BAR</code>, and a customizable native 1080p <code>ANALOG HUD</code> (side <code>RIGHT</code> / <code>LEFT</code> / <code>OFF</code>, G3 bar or 4:3 side-middle layout, 4 fonts, 4 sizes, 8 colors) with battery, antenna, signal, channel and <code>REC</code> telemetry.
</td>
<td width="50%" valign="top">
<img src="docs/media/icons/mrc.svg" width="32" alt=""><br>
<b>True Dual-Antenna Coherent MRC (45-49 FPS Color) + 4CH Diversity</b><br>
Hardware-verified <code>0x0c</code> (<code>ANT2+ANT3</code>) 10.24 MSPS color &amp; 7.68 MSPS fast Maximal-Ratio Combining on Cortex-M7 (<b>+3 to +6 dB SNR</b>, automatic 16-byte DMA beat tracking, zero overruns) on G3 &amp; N3, plus <code>AUTO 4CH</code> 4 ms diversity blitz on G3.
</td>
</tr>
<tr>
<td width="50%" valign="top">
<img src="docs/media/icons/sync.svg" width="32" alt=""><br>
<b>4-Mode Deinterlacer, Tear-Free Flips &amp; Standard-Matched OLED Refresh</b><br>
True half-line interlace parity with selectable <code>BOB</code> / <code>ELA</code> / <code>WEAVE</code> / <code>ADAPTIVE</code> (YADIF-lite), locked V-sync anchoring (no jumps or lower-third black bars), and native-resolution 3-slot SHM3 frames pre-scaled into the off-screen 1080p back buffer (<code>SCALE</code>: <code>FULL 1080</code> / <code>NATIVE 2X</code>). The G3 OLED runs 59.94 Hz 1:1 on NTSC and switches to 100 Hz automatically only on a locked PAL signal.
</td>
<td width="50%" valign="top">
<img src="docs/media/icons/switch.svg" width="32" alt=""><br>
<b>Native O4 ↔ Analog Switching + Armed Interlock</b><br>
Launch directly from DJI's own <b>Status → Switch Aircraft → <code>Analog FPV</code></b>. Short-press BACK or reboot to revert to 100% stock DJI O4 digital. Refuses switching while armed.
</td>
</tr>
<tr>
<td width="50%" valign="top">
<img src="docs/media/icons/dvr.svg" width="32" alt=""><br>
<b>Built-In Analog SD-Card DVR (Zero Frame Drops)</b><br>
Non-blocking background MJPEG-in-AVI encoder writes straight to <code>/sdcard/DCIM/AnalG3N/</code> with a live <code>REC MM:SS</code> HUD counter and zero latency impact on live flight video.
</td>
<td width="50%" valign="top">
<img src="docs/media/icons/mirror.svg" width="32" alt=""><br>
<b>1080p USB-C Screen Mirror &amp; OBS Preview (~3-5 FPS)</b><br>
<code>tools/g3_mirror.py</code> mirrors the OLED output over USB-C to a desktop window + local OBS web view (<code>127.0.0.1:8765</code>) at ~3-5 FPS, keeps the OLED awake on your desk, and saves MP4 / PNG captures.
</td>
</tr>
<tr>
<td width="50%" valign="top">
<img src="docs/media/icons/qol.svg" width="32" alt=""><br>
<b>Everyday DJI O4 Quality-of-Life Suite (Always On)</b><br>
O4 camera-cal 15 s auto-hide · granular buzzer mute, <code>0–100%</code> PWM volume &amp; 6 sound packs · 7 themes + Night-Green stock UI tint · 7 OLED wallpapers · SD-safe internal <code>/blackbox</code> log cleaner.
</td>
<td width="50%" valign="top">
<img src="docs/media/icons/safe.svg" width="32" alt=""><br>
<b>100% RX-Only, Zero <code>/system</code> Writes &amp; Watchdog-Safe</b><br>
<code>TXDFE</code> registers are hard-blocked in the Sparrow2 hook, boots 100% stock O4 every time, self-healing black-screen watchdog restores stock UI automatically, plus instant kill switch &amp; 1-click uninstall.
</td>
</tr>
</table>

---

## Cascade UI, Themes, Audio & OLED Wallpapers

Hold the **5D stick UP** (`~0.6 s`) from anywhere (in Digital O4 or Analog FPV) to open the edge-anchored 3-column Cascade Menu. Simple 4-button navigation (`UP / DOWN / OK / BACK`), full stock-UI input isolation, and live theme previews across **7 built-in themes** (`DJI Dark`, `Ember`, `Ice`, `Kestrel`, `Mono`, `Night Green`, `Violet`).

<table>
<tr>
<td width="50%" valign="top">
<img src="docs/media/theme-night-audio.jpg" alt="AnalG3N Night Green theme showing Audio &amp; Beeps controls and hardware PWM volume slider" width="100%"><br>
<b>Night Green Theme + Granular Audio Policy</b><br>
Independently mute DJI menu beeps, warnings, or AnalG3N ticks · slide physical PWM buzzer volume <code>0–100%</code> · pick from 6 sound packs or hit 1-click <b>Silent Flight</b>. Optional phosphor Night-Green tint for stock DJI UI/OSD (never touches live video or red alerts).
</td>
<td width="50%" valign="top">
<img src="docs/media/theme-ember-oled.jpg" alt="AnalG3N Ember theme showing Goggles 3 OLED Refresh picker (60Hz Eco / 100Hz Low-Lat / 100Hz Genlock)" width="100%"><br>
<b>Ember Theme</b> <small>(screenshot from v9.1; the OLED refresh picker has since been removed)</small><br>
The G3 OLED refresh now follows the signal automatically: 59.94 Hz 1:1 on NTSC, 100 Hz on locked PAL. Goggles N3 never changes panel timing.
</td>
</tr>
</table>

<p align="center">
  <img src="docs/media/wallpapers-mosaic.jpg" alt="6 bundled 1920x1080 AnalG3N OLED wallpapers: Topo, Radar, Night Grid, Carbon, Horizon, Obsidian" width="100%"><br>
  <em>6 of the 7 bundled <code>1920×1080</code> custom Home &amp; Screensaver OLED wallpapers (plus clean Topo &amp; Stock DJI restore; drop your own JPEGs into <code>/data/local/tmp/odji/bg/</code>).</em>
</p>

---

## 1080p USB-C Screen Mirror & OBS Bridge

Plug in a single USB-C cable and run `tools/g3_mirror.py` to view, snapshot, or show your goggles' display in **OBS Studio**. It works in both **DJI O4 Digital** and **5.8 GHz Analog FPV**, automatically keeps the OLED awake while sitting on your desk, and adds zero overhead when disconnected.

Because it software-taps the full 1080p compositor over USB-C ADB, expect around **3–5 FPS** in practice (best for menu demos, bench testing, and screenshots; use the built-in SD-Card DVR for full-rate analog recording).

<p align="center">
  <img src="docs/media/mirror-showcase.svg" alt="AnalG3N USB-C Screen Mirror and OBS Bridge workflow" width="100%">
</p>

```sh
python3 tools/g3_mirror.py          # 1080p USB-C preview window + OBS web view (http://127.0.0.1:8765) + OLED keep-awake
python3 tools/g3_mirror.py --debug  # Overlay live FPS, Push Hz, Encode ms & Bitrate HUD
```

**Live hotkeys:** `R` start/stop H.264 MP4 recording · `S` save 1080p PNG snapshot · `D` toggle telemetry HUD · `M` switch 1080p ↔ 540p · `Q` quit cleanly.

---

## Supported Hardware

| Goggles | Board / Firmware | Analog RX & Display Features | Install Mode |
|---|---|---|---|
| **DJI Goggles 3** | `e3t_zv902` · fw `01.00.1600` (`10.00.67.17`) | `DUAL MRC (ANT2+3)`, `AUTO 4CH`, OLED refresh matched to NTSC / PAL | **One-Click Permanent Installer** + **RAM-Only** |
| **DJI Goggles N3** | `e3t_zv300` · fw `01.00.0900` | `DUAL MRC (ANT2+3)`, `AUTO 2CH` (60 Hz LCD; G3-only options auto-hidden) | **RAM-Only Volatile Mode** |

> Update Goggles 3 to firmware `01.00.1600` via *DJI Assistant 2* before running the permanent installer. This repository ships **zero** proprietary DJI firmware images or libraries.

---

## Quick Start

<table>
<tr>
<td width="50%" valign="top">
<b>Option A: One-Click Permanent Install (DJI Goggles 3)</b><br>
Boots natively with zero PC required. Checks firmware compatibility, enables session ADB root, backs up your stock <code>/vendor/lib64/gps.default.so</code>, verifies live before patching, and installs to <code>/vendor/odji/</code>. See <a href="https://codeberg.org/yi5/AnalG3N/src/branch/main/installer/README.txt"><code>installer/README.txt</code></a> for prerequisites (<code>adb</code>, <code>libusb</code>; auto-installable on first run, no <code>toolya</code> needed).
<pre><code># macOS / Linux (or Install_Analog_FPV.command / install.bat)
./installer/install.sh</code></pre>
</td>
<td width="50%" valign="top">
<b>Option B: Try in RAM Only (Goggles 3 &amp; N3)</b><br>
Makes <b>zero</b> writes to <code>/vendor</code> or <code>/system</code>. Deploys purely to volatile RAM (<code>/data/local/tmp/odji/</code>), so rebooting your goggles immediately restores 100% factory stock firmware.
<pre><code>./sdr/odji_analog_start.sh        # Launch live in RAM
./sdr/odji_analog_start.sh --stop # Revert RF &amp; UI immediately</code></pre>
</td>
</tr>
</table>

### In-Goggles Controls

No PC or phone needed after install; everything runs natively on the goggles:

| Action | Control |
|---|---|
| **Open AnalG3N Cascade Menu** | **Hold 5D Stick UP** (`~0.6 s`) anywhere, or press **5D OK** during Analog FPV |
| **Start 5.8 GHz Analog FPV** | Open DJI **Status → Switch Aircraft → `Analog FPV`** (or toggle inside the AnalG3N menu) |
| **Return to Stock DJI O4** | Short-press **BACK** in live Analog view, pick any DJI aircraft, or reboot |
| **Navigate Cascade Menu** | `UP / DOWN` move · `OK` open / toggle · `BACK` go up one level |
| **Adjust Sliders / Channel Grid** | `LEFT / RIGHT` on **Buzzer Volume** and inside the **11×8 Channel Grid** |

---

## Under the Hood

Instead of queuing whole fields in a blocking FIFO, **AnalG3N** demodulates dual-antenna MRC baseband on Sparrow2's Cortex-M7 cores, streams it over USB 3.0 into a 3-core AArch64 NEON CVBS decoder, and presents native-resolution frames through a staged, double-buffered micro-OLED compositor:

<p align="center">
  <img src="docs/media/pipeline.svg" alt="AnalG3N End-to-End Signal Pipeline" width="100%">
</p>

<details>
<summary><strong>Technical Breakdown: 15.36 MSPS CP Offload, Dual-Antenna MRC (<code>0x0c</code>), SHM3 Scaler, 4-Mode Deinterlacer &amp; On-Device Mods</strong></summary>

1. **Sparrow2 Cortex-M7 Hooks (`sdr/s2_ap_hook.c` `15,939 B` G3 / `15,165 B` N3, `sdr/s2_cp_hook.c` `6,545 B` G3):**
   - **624 MHz CP offload (G3):** the `[1,1]/2` complex IF prefilter and the 15.36 MSPS FM / dual-antenna MRC discriminator run on Sparrow2's otherwise idle CP core (`s2_cp_hook_g3.bin`, `<= 6,912 B` ITCM hole at `0x0006e500`), leaving the AP core free for USB 3.0 TX with zero overruns. N3 falls back to the AP 10.24 MSPS path.
   - **L1C2 patch (G3):** a 1-word L1C2 patch (`sdr/s2_rf_switch.sh`) removes the 6 ms RX DMA stalls when no signal is present. With a strong signal, the stock receiver still pauses RX for about 6 ms around 30 times a second; the daemon's gap fill (`set-gapfill`) and the decoder's concealment cover those gaps.
   - Hardware-verified continuous `0x0c` (`ANT2+ANT3`) dual-antenna Maximal-Ratio Combining via 32-byte aligned AXI INCR8 `ldmia` bursts: zero-spill 10.24 MSPS 3:2 complex-interpolated color MRC on the AP (`m7_fm_32_asm`, **`45-49 FPS` with `0 overruns`**) and 7.68 MSPS 2-transition coherent MRC (`m7_fm_dual_coh_decim2_asm`).
   - Automatic `detect_dual_dup2()` handling for half-updated 16 B/sample `RXDFE` DMA beats (`[A[k], B[k-1]]`, `[A[k], B[k]]`), eliminating vertical sync slips and dropped fields in `DUAL 2+3`.
   - `32 × 8 KiB` (`0.533 ms`/slot) async USB 3.0 TX ring with contiguous burst coalescing, zero-wait warm-DMA header emission, `+4.9 dB` extra RFIC gain step, and hard-blocked `TXDFE` registers.
2. **Freestanding ARM64 Daemon & v10 CVBS Decoder (`sdr/s2_sdr_daemon.c`, `sdr/cvbs/`):**
   - **Lock-free baseband ring** fed by the USB 3.0 stream (24 KiB transfers), with gap fill for the radio's 6 ms RX pauses and per-sample arrival timestamps for the `arr2buf_us` / `q_us` latency counters.
   - **Line-locked decoding in 4 strips per field:** each strip is decoded as soon as its lines (plus one line of comb look-ahead) are in the ring. H edges are measured to sub-sample precision with robust per-line levels and fitted to a line grid (no per-line tears), and V sync and field parity are voted. A deadline closes a field whose last strip is late rather than costing a whole refresh.
   - **Picture:** FM click removal, a windowed-sinc (Lanczos-4) resampler onto a 640-px line-locked grid, a 3-line adaptive chroma comb with a notched match test, burst-referenced colour with soft coring (`set-sat`), cross-colour suppression at sharp luma edges, and temporal noise reduction on still areas.
   - **Concealment and deinterlacing:** missing rows are filled from history with per-band motion checks and scene-cut awareness. `BOB` / `ELA` / `WEAVE` / `ADAPTIVE` deinterlacing runs on rotating field buffers.
   - **Speed:** fp16 NEON render and resample on the A55 (`cfg.fp16`, `set-fp16`), 3-thread slice parallelism, and no frame copies. About 8 ms per field live.
   - **Native-resolution SHM3:** full `640x480` NTSC / `640x576` PAL frames are published to a lock-free 3-slot shared buffer (`sdr_shm3.h`). Thermal reads and `/data` writes run on a low-priority worker, and the 4 ms antenna-diversity blitz is unchanged (`AUTO 4CH` on G3 / `AUTO 2CH` on N3).
   - **Host-tested:** `sdr/cvbs/test_cvbs.c` generates NTSC/PAL test signals (bars, ramps, OSD, noise, clicks, holes, cuts) and checks colour gain, hue, edge position, parity and concealment. `cvbs_replay` decodes recorded `.bbd` captures offline.
3. **8 Isolated `LD_PRELOAD` Mods (`mods/`):**
   - `mod_display_hook.so`: G3-only OLED refresh matched to the signal (59.94 Hz NTSC, 100 Hz on locked PAL), hardware double-buffered page flips with staged `FIELD` back-buffer pre-scaling and blank-free `GfxBeginUpdate`/`GfxEndUpdate` gating, and opt-in AG3N USB Screen Mirror (~3-5 FPS) + OLED keep-awake.
   - `mod_sdr_view.so`: Cross-process `SYS_futex` wakeup (`< 30 µs`), one-pass AArch64 NEON filtered scaler (`sdr_scale.h`, `FULL 1080` 2.25x or NTSC `NATIVE 2X`), native 1080p `ANALOG HUD` with live goggles battery telemetry, black-flash hardening, and volatile RF popups.
   - `mod_analog_menu.so`: 3-column Cascade UI (including `DEINTERLACE`, `SCALE`, and the `ANALOG HUD` customization page with live preview: side, layout, font, size, color, `TOP DEBUG BAR`), 7 hot-reloadable themes, Night-Green stock UI tint, SD-safe internal log cleaner, and SDR daemon version-mismatch warning.
   - `mod_input_guard.so` · `mod_sounds.so` · `mod_background.so` · `mod_cal_hide.so` · `mod_switch_aircraft.so`.

</details>

<details>
<summary><strong>Repository Layout &amp; Reproducible Build from Source</strong></summary>

| Directory | Contents |
|---|---|
| [`installer/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/installer/README.txt) | Cross-platform One-Click Installer, prebuilt open-source payload (mods, 7 themes, 7 wallpapers), `build_payload.sh`, and 4-tier recovery menu |
| [`sdr/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/sdr/README.md) | Sparrow2 Cortex-M7 AP + CP hooks (`s2_ap_hook.c`, `s2_cp_hook.c`), freestanding ARM64 `s2_sdr_daemon` + MJPEG DVR, the v10 `cvbs/` decoder with its host tests and capture replay |
| [`mods/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/mods/README.md) | `LD_PRELOAD` mod loader (`libodji_loader.so`), crash guard, and AnalG3N UI / QoL / Display mods |
| [`tools/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/tools/README.md) | `g3_mirror.py` (1080p USB Screen Mirror & OBS Preview), latency test (`latency_flash.html` + `video_latency.py`), DUML, ADB root, and 9-gate `safe-restore` |
| [`findings/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/findings/README.md) | Verified technical notes on Sparrow2 SDR DMA layouts, bootchain/SELinux, display compositor, and firmware matrices |
| [`docs/media/`](https://codeberg.org/yi5/AnalG3N/src/branch/main/docs/media) | v10 banner, live Goggles 3 captures, Cascade UI renders, SVG diagrams, icons, and muted bench showcase MP4 |

Rebuild every open-source binary in `installer/payload/` from source and run the host test suites + payload verification (requires `arm-none-eabi-gcc` + Android NDK or Docker):

```sh
./installer/build_payload.sh
```

</details>

---

## Safety, Kill Switch & Uninstall

- **Strictly own hardware & 100% RX-only:** Transmit register space (`TXDFE`) is hard-blocked in the Sparrow2 hook. See [`SECURITY.md`](https://codeberg.org/yi5/AnalG3N/src/branch/main/SECURITY.md).
- **Zero `/system` writes + self-healing watchdog:** If modded `dji_glasses` ever exits unexpectedly, stock DJI UI restarts immediately.
- **Instant kill switch (no `/vendor` write required):**
  ```sh
  adb shell 'touch /data/local/tmp/odji/DISABLED'
  ```
- **Uninstall, Reinstall, or 4-Tier Emergency Stock Restore:**
  ```sh
  ./installer/uninstall.sh   # Interactive menu: [1] Uninstall  [2] Reinstall  [3] 4-Tier Restore  [4] Status
  ```

---

## Contributors, License & Attribution

### Contributors & Community Forks

- **[LAP87 / OpenDJI](https://github.com/LAP87/OpenDJI):** Original upstream Sparrow2 die research, DUML/root tooling, and the `odji-mods` loader architecture.
- **[tchomes / HaloG3N](https://codeberg.org/tchomes/HaloG3N):** Major improvements adapted into AnalG3N `v9.2.0`, including the 3-slot native-resolution SHM v3 + one-pass AArch64 NEON filtered scaler (`sdr_shm3.h`, `sdr_scale.h`, `SCALE: FULL 1080 / NATIVE 2X`), staged FIELD back-buffer presentation, black-flash presenter hardening, burst outlier rejection + stateful color-killer hysteresis, motion-compensated gap concealment and blanking-line guard, background status-file worker offloading, unified `analg3n_version.h` versioning, Windows CRLF-safe script deployment, and extracted host test suites (`sdr_command_reader.h`, `sdr_gain.h`, canvas & installer tests).

### License

AnalG3N is licensed under the **GNU General Public License v3.0 or later** (see [`LICENSE`](https://codeberg.org/yi5/AnalG3N/src/branch/main/LICENSE)). This applies to all AnalG3N code and documentation and to the project as a whole.

**AnalG3N** ([`https://codeberg.org/yi5/AnalG3N`](https://codeberg.org/yi5/AnalG3N)) is derived from **[LAP87/OpenDJI](https://github.com/LAP87/OpenDJI)**. Code taken from OpenDJI remains `Copyright (c) 2026 LAP87` and was received under the MIT License; that notice is kept in [`LICENSE.MIT`](https://codeberg.org/yi5/AnalG3N/src/branch/main/LICENSE.MIT) and [`mods/LICENSE`](https://codeberg.org/yi5/AnalG3N/src/branch/main/mods/LICENSE), and files still marked `MIT` are unmodified OpenDJI code. Pattern attribution for the mod framework is in [`mods/NOTICE`](https://codeberg.org/yi5/AnalG3N/src/branch/main/mods/NOTICE). Releases before this change remain available under MIT.

<br>

<div align="center">
  <img src="docs/media/analg3n-logo.svg" width="132" alt="AnalG3N"><br>
  <sub>Built for FPV pilots · "DJI", "Goggles N3", and "Goggles 3" are trademarks of DJI. AnalG3N is an independent open-source project for personally owned hardware and is not affiliated with or endorsed by DJI.</sub>
</div>
