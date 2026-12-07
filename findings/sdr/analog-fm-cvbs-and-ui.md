# Internal Analog SDR Daemon, FM-CVBS Demodulator & UI Bridge

**Confirmed live (N3 fw `01.00.0900` & G3 fw `01.00.1400` + E3T Linux):**
1. **`s2_sdr_daemon` ([`sdr/s2_sdr_daemon.c`](../../sdr/s2_sdr_daemon.c)):** Freestanding static ARM64 daemon (`-nostdlib`, zero libc dependencies) running on the goggles' E3T CPU over `usb0bulk10` (`2ca3:1020`).
   - **47-channel 5.8 GHz hardware scanner:** Sweeps Raceband R1–R8, Band A/B/E/F/H (`5645–5953 MHz`) in ~7 s, writing `scan-results.txt` and updating the 88-bit `scan_mask` in `analog.status` (verified live on N3 and G3, `-91` to `-51 dBm` on G3).
   - **`<100 ms` `DIGITAL ↔ ANALOG` switch:** `set-mode analog` locks the requested 5.8 GHz channel; `set-mode digital` issues target-agnostic `CMD_RESTORE_DIGITAL` (`cmd=14`) to instantly restore stock O4 scan registers (N3 `0x7125331c..28` / G3 `0x71286ab0..c8`), immediately resuming live hopping on both N3 and G3.
   - **Live RF canvas (`sdr-canvas.bin`, `OSDR` header `640×360` ARGB):** Renders 256-point FFT + 120-row rolling waterfall + FM discriminator baseband + R1–R8 bar graph.
2. **UI mod bridge ([`mods/mods/sdr-view/`](../../mods/mods/sdr-view/README.md) + `analog-menu` v0.3.0 + `menu-inject` + `display-hook`):**
   - `odji_analog_start.sh` deploys everything to `/data/local/tmp/odji/` (zero `/vendor` writes) and starts the full IPC pipeline (`menu.cmd`, `analog.cmd`, `analog-on`, `analog.status`, `sdr-canvas.bin`).
3. **Real-time NTSC/PAL FM-CVBS demodulator ([`sdr/fm_cvbs_demod.c`](../../sdr/fm_cvbs_demod.c), integrated & live-verified on G3 over-the-air):**
   - Freestanding C (`8,928 B` aarch64 object, zero `libm` dependencies, linked directly into `s2_sdr_daemon` `105,768 B`) with amplitude-independent `fast_atan2f` FM discriminator, 450 kHz LM1881-style sync separator + leaky integrator, flywheel PLL phase acquisition (`hsync_locked`/`missed_hsync`) + plateau midpoint slicing (`0.5 * (sync_avg + blank_avg)`), fractional `±½` subcarrier comb-notch filter, quadrature chroma demodulator, and valid-window burst color killer (`0.014 < amp2 < 0.16`).
   - **Live over-the-air G3 (`e3t_zv902`, fw `01.00.1400`) analog FPV video decode:** Located a live `5805 MHz` (Band A4, `-38 dBm`) NTSC VTX (`15,737.70 Hz` H-sync, `corr=0.913` @ `15.36 MSPS` `ant=0x04`); `s2_sdr_daemon --analog 5805 --frames 4` decoded live over-the-air video frames (`ANALOG RX OK freq=5805MHz nf=0x0a3b frames=4 sig=-38dBm hsync=70..154 vsync=1..2 cvbs=1`) directly on the E3T ARM64 CPU into `640×360` ARGB `sdr-canvas.bin`.
   - Host benchmarks against synthetic 5.8 GHz VTX signals (`sdr/test_fm_cvbs.c`):
     - `15.36 MSPS`, 25 dB SNR + color + ±35% multipath fade + +180 kHz LO offset: **`25.02 dB` PSNR**, `4.13 ms/field` (`242.0 fps`), `hsync=776`, `vsync=3`, `color=1`.
     - `15.36 MSPS`, 10 dB snowy long-range FPV: **`21.76 dB` PSNR**, `hsync=772`, `vsync=3`.
     - `7.68 MSPS` (`bw_code=3`), 22 dB luma: **`23.80 dB` PSNR**, `1.72 ms/field` (`581.2 fps`).

**Untested (scoped):**
- Visual on-device presentation of `mod_sdr_view.so` + `mod_analog_menu.so` inside `dji_glasses` running in the `dji_services` SELinux domain.

---

## 1. Visual Evidence

### Live N3 `RXDFE2/3` 15.36 MSPS Spectrum & Waterfall (`5752 MHz`)
![Live Sparrow2 SDR 15.36 MSPS spectrum, waterfall, FM baseband, and R1-R8 bars on N3](assets/n3-sdr-live-spectrum-preview.png)

Rendered directly by `s2_sdr_daemon` on the N3 E3T CPU from live `RXDFE2/3` I/Q samples (`5752 MHz` 802.11 OFDM signal, showing flat-top spectrum, 120-row waterfall bursts, FM discriminator trace, and R1/R6 hardware scan hits).

### Offline FM-CVBS Demodulator Verification (`test_fm_cvbs.c`)
![4-panel FM-CVBS demodulator verification](assets/n3-fm-cvbs-demod-synth-verify.png)

*(Top-left: reference; top-right: 15.36 MSPS 25 dB color + fade + 180 kHz LO offset; bottom-left: 15.36 MSPS 10 dB snowy FPV; bottom-right: 7.68 MSPS `bw=3` luma.)*

---

## 2. IPC Contract (`/data/local/tmp/odji/`)

| File | Producer / Consumer | Purpose |
|---|---|---|
| `menu.cmd` | `mod_menu_inject` → `s2_sdr_daemon` | `"analog"` / `"close"` toggles `analog-on` |
| `analog.cmd` | `mod_analog_menu` → `s2_sdr_daemon` | `set-mode analog band R ch 1 freq 5658`, `set-mode digital`, `search common`, `search all`, `capture` |
| `analog-on` | `s2_sdr_daemon` / `mod_sdr_view` | Presence opens `analog-menu` and pauses `sdr-view`; holding `BACK >1.2 s` toggles it |
| `analog.status` | `s2_sdr_daemon` → `mod_analog_menu` | `link`, `armed`, `signal_db`, `temp_c`, `frames`, `uptime_s`, `die`, `air_*`, 88-bit `scan_mask` |
| `scan-results.txt` | `s2_sdr_daemon` | Full 47/67-channel RMS and estimated dBm scan table |
| `sdr-canvas.bin` | `s2_sdr_daemon` → `mod_sdr_view` | `OSDR` header + `640×360` ARGB frame (scaled 2× to `1280×720` in `dji_glasses` dmabuf) |

---

## 3. Polarization Hypothesis (LHCP vs RHCP — Untested Note for Live VTX Bench)

When testing against a physical 5.8 GHz analog VTX, keep antenna polarization in mind:
- DJI O3/O4 goggles antennas are **LHCP** (integrated on N3 and G3, not externally swappable without opening the shell).
- Most analog FPV cloverleaf/pagoda antennas are **RHCP**, causing **-20 to -30 dB** cross-polarization attenuation.
- **Cheapest bench check:** Fit a **linear whip** (~3 dB loss regardless of circular sense) or an **LHCP** antenna onto the analog VTX before diagnosing RF sensitivity issues.
