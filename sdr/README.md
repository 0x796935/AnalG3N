# sdr/ — Internal Sparrow2 5.8 GHz SDR Stack (N3 / G3)

100% internal, **receive-only** software-defined radio stack running directly on the DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) and Goggles 3 (`e3t_zv902`, fw `01.00.1400`) Sparrow2 radio die (`2ca3:1020`, Cortex-M7 AP + L1C + `RXDFE`) and E3T Linux ARM64 host CPU. Zero external RF hardware required. Supports Linux and Windows (`libusb-win32` + WSL2) hosts.

See [`../findings/sdr/sparrow2-architecture.md`](../findings/sdr/sparrow2-architecture.md), [`../findings/sdr/rxdfe-and-iq-streaming.md`](../findings/sdr/rxdfe-and-iq-streaming.md), and [`../findings/sdr/analog-fm-cvbs-and-ui.md`](../findings/sdr/analog-fm-cvbs-and-ui.md) for the underlying reverse-engineering details.

---

## Components

| File | Target | Role |
|---|---|---|
| `s2_ap_hook.c` / `s2_ap_hook.ld` | Sparrow2 AP (Cortex-M7) | Volatile ITCM hook (`0x00051000`, builds `s2_ap_hook.bin` for N3 `0900` and `s2_ap_hook_g3.bin` via `-DTARGET_G3_1400` for G3 `1400`): opens `usb0bulk10` (`iface 10`), maps SHARERAM RW (`R12`), hard-blocks `TXDFE`, enforces `bw` in `{4, 5}` with a 35 ms post-lock RFIC settle delay, provides `CMD_TUNE_5G`, `CMD_SCAN_CH`, `CMD_IQ_CAPTURE`, `CMD_IQ_STREAM_I8`, `CMD_IQ_STREAM_RAW` (`25.52 MB/s` live on G3), `CMD_IQ_DEMOD_S8` (on-AP FM-S8), and target-agnostic `CMD_RESTORE_DIGITAL` (`cmd=14`). |
| `s2_sdr_agent.c` / `s2_sdr.ld` | Sparrow2 AP (bare-metal) | Standalone LK-chainable probe agent for raw register & `RXDFE` inspection. |
| `s2_sdr_daemon.c` | E3T Linux (ARM64) | Freestanding `-nostdlib` daemon (links `cvbs/`). It drives `usb0bulk10` and receives the radio's int8 FM baseband (24 KiB USB transfers) into a lock-free ring, filling the radio's 6 ms RX gaps (`set-gapfill`). It runs the v10 decoder over 3 threads (fp16 NEON on the G3's A55) and publishes native-resolution frames to SHM3 for `sdr-view`. It also runs the channel scanner and antenna diversity, handles `DIGITAL ↔ ANALOG` switches, records the DVR, and reports `[perf]` timing (`dec_us`, `arr2buf_us`, `q_us`, `fp16=`). |
| `cvbs/` | E3T Linux / Host | **v10 CVBS decoder** (replaces v9's `fm_cvbs_demod`). The files: `cvbs.c` (strip/field state machine over the ring), `cvbs_sync.c` (levels, sub-sample H edges, grid fit, V sync/parity), `cvbs_line.c` (click removal, Lanczos-4 resampler, burst; fp16 load path), `cvbs_render.inc` (comb, chroma, TNR, YUV→ARGB, built for float and `_Float16`), `cvbs_field.c` (concealment, deinterlace, rotating field buffers), `cvbs_yuv.c` (HYBRID preset: YUV rows, temporal grain filter, held-row concealment, YUV deinterlace), `test_cvbs.c` (signal generator + tests), `cvbs_replay.c` (offline decode of `.bbd` captures). |
| `fm_s8_ap.h` / `tools/gen_atan_lut.py` | Sparrow2 AP / Host | Clean-room fixed-point FM-S8 discriminator: 256-entry `atan` LUT, `127` codes ≈ π rad; generated table, host accuracy/antisymmetry test. |
| `analog_routes.c` / `.h`, `test_analog_routes.c` | E3T Linux / Host | Antenna/route mapping (AUTO/ANT2/ANT3/RX0/RX1/MIMO/DIV/MIMO01/COMBINE; HOST16/HOST16RAW/HOST8/AP8/RAW), N3/G3 chain scan masks, per-frame diversity selector, sign-aligned combiner. |
| `analog_matrix.sh` | Host PC | Live route × antenna matrix runner: writes `analog.cmd`, reads `analog.status`, and emits a CSV for N3/G3. |
| `analog_ctl.sh` | Host PC | One-line toggle helper: `route`, `antenna`, `scan`, `mode`, `status`, `matrix`. |
| `s2_usb3_ctl.c` | E3T Linux (ARM64) | Static `usbfs` CLI (`ping`, `tune`, `bw`, `scan`, `iq <outfile> [len] [cfg] [ant] [sfc]`, `stream`, `streamraw`, `demods8`, `ant`, `restore`, `bench`, `r32`, `w32`). |
| `s2_ap_bringup.py` | Host PC | Auto-detects N3 (`e3t_zv300`) vs G3 (`e3t_zv902`), boots Sparrow2 to LK, patches Band 4 (`5470.5–5969.5 MHz`), injects the matching hook binary, and restarts `dji.sdrs_agent_service`. |
| `sparrow2_lk_dump.py` | Host PC | Cross-platform helper library + plaintext RAM dumper for Sparrow2 LK (`] `) UART console + fastboot (`e3t_zv300` & `e3t_zv902`). |
| `odji_analog_start.sh` | Host PC | One-command bringup, deployment to `/data/local/tmp/odji/`, daemon launch, `--status`, and `--stop` stock restore. |
| `iq_inspect.py` | Host PC | Offline spectrum / DC / PSD analyzer for captured `RXDFE` binary I/Q dumps. |
| `odji_boot.c` / `odji_boot.sh` / `odji_uninstall.sh` / `test_dlopen_gps.c` | E3T Linux (ARM64) | Reboot-persistent `/vendor/odji/` boot trigger (`b.so`, `4,048 B`, `-nostdlib` raw syscalls, 0 `DT_NEEDED`), native `dji_services` self-healing watchdog launcher, clean factory-stock uninstaller, and live `dlopen()` + HMI pre-flight verifier. |
| `atan2_6x6_itcm.h` | Sparrow2 AP (Cortex-M7) | Zero-wait-state 6×6 ITCM atan2 lookup table used by the `v8.0` zero-spill Thumb-2 `m7_fm_loop4_asm` FM discriminator. |
| `s2_rf_switch.sh` | E3T Linux (ARM64) | Standalone on-device volatile RF setup/revert script (`setup` / `revert` / `status`) with live modal popup progress (`/tmp/odji-rf-popup.txt`) and `/vendor/odji` + `/data/local/tmp` path resolution. |
| `die-usb/` | E3T Linux (ARM64) | Freestanding `usbfs`-only BootROM (`2ca3:0040`) & LK (`18d1:d00d`) loader (`die_probe.c`) — no `libusb` required. |

---

## Live path & runtime commands

v10 has a single live path. The Sparrow2 hook (G3: the 624 MHz CP core at 15.36 MSPS; N3: the AP at 10.24 MSPS) turns each antenna chain's I/Q into int8 FM baseband. That baseband streams over USB 3.0 in 24 KiB transfers into the daemon's ring. `cvbs/` decodes it in 4 strips per field, and `sdr-view` presents each finished field on the OLED. The v9 `host16`/`host8`/`ap8`/`raw` routes and their decoder entry points are gone.

Runtime commands are lines appended to `/data/local/tmp/odji/analog.cmd`; the menu writes the same ones.

| Command | Values | Effect |
|---|---|---|
| `set-mode analog band B ch N freq MHz` / `set-mode digital` | | enter analog on a channel / return to stock O4 |
| `set-antenna` | `auto`, `ant2`, `ant3`, `rx0`, `rx1`, `dual` | antenna chain(s); `dual` = coherent ANT2+ANT3 combining |
| `set-vmode` | `quality`, `fast` | colour at 15.36 / 10.24 MSPS, or B/W at 7.68 MSPS |
| `set-standard` | `0` auto, `1` NTSC, `2` PAL | force the standard |
| `set-deinterlace` | `bob`, `ela`, `weave`, `adaptive` | deinterlacer |
| `set-preset` | `0` QUALITY, `1` HYBRID (default) | decoder preset: QUALITY = v10 ARGB fields; HYBRID = YUV fields (BT.709), motion-adaptive temporal grain filter, burst-agreement colour hold, same-parity concealment held <= 2 fields, shown on the G3 hardware video plane as NV12 (`preset=` in analog.cfg) |
| `set-tnr` | `0`, `1` | temporal filter on/off (QUALITY luma TNR / HYBRID grain filter; `temporal_filter=` in analog.cfg) |
| `set-sat` | `0..200` (% of the standard level, default 60) | colour saturation |
| `set-fp16` | `0`, `1` | half-precision decode on CPUs that have it (A/B testing) |
| `set-gapfill` | `0`, `1` | fill the radio's 6 ms RX pauses |
| `bbdump` | `1..64` (MiB) | record raw FM baseband to `bbdump.bin` for offline replay |

The daemon's `[perf]` line in `sdr-daemon.log` reports, once per 64 fields:
- `fps`
- `dec_us`: decode time per field
- `arr2buf_us`: last sample of a field → frame ready
- `q_us`: video waiting for the decoder
- `conc%`, `holes`, `ovr`: concealment, radio gaps, overruns
- `fp16`

`sdr-view.log` adds `[lat] buf2flip_us` (frame ready → OLED flip).

### Route × antenna matrix (v9 scripts)

`analog_matrix.sh` and `analog_ctl.sh` predate v10. They still send `set-route`, which the v10 daemon ignores; their antenna toggles still work.

`analog_matrix.sh` automates the live comparison. It assumes the daemon is
already running and writes one CSV row per route/antenna pair:

```sh
./sdr/analog_matrix.sh                    # N3: 4 routes x 6 antennas
ODJI_TARGET=g3 ./sdr/analog_matrix.sh     # G3: 4 routes x 9 antennas
ODJI_ROUTES="host16 host16raw host8 raw ap8" ./sdr/analog_matrix.sh  # +AP8
ODJI_FREQ=5658 ODJI_SECS=6 ./sdr/analog_matrix.sh
```

Each row records `route`, `antenna`, the daemon-reported `route_status`,
`ant_mode`, `ant_mask`, `ant_word`, `signal_db`, `frames`, `hsync`, `cvbs`,
the per-chain `ant_scan` RMS list (`0x04:123;0x08:98`) and a `match` flag that
confirms the daemon actually applied the requested route/antenna.

Live evidence from 2026-12-08:

- [`findings/sdr/analog-matrix-g3.csv`](../findings/sdr/analog-matrix-g3.csv):
  `36/36` G3 stable-route cells `match=yes` (`host16`/`host16raw`/`host8`/
  `raw` × `9` antennas, with `hsync`/`cvbs`).
- [`findings/sdr/analog-matrix-g3-ap8.csv`](../findings/sdr/analog-matrix-g3-ap8.csv):
  `45/45` G3 cells including AP8 (`5` routes × `9` antennas).
- [`findings/sdr/analog-matrix-n3.csv`](../findings/sdr/analog-matrix-n3.csv):
  `30/30` N3 cells `match=yes` (`5` routes × `6` antennas; no VTX on `5805`).
- AP8 completed both matrices; a follow-up `10x` AP8 run at the reduced
  `256 KiB` request size left the hook unresponsive to a fresh daemon,
  requiring re-bringup. (The CLI `CLAIMINTERFACE(10)` while the daemon runs is
  expected: the daemon owns interface 10.) Treat AP8 as experimental; use
  `host16`/`host16raw` for stable video.

Quick toggles without opening the menu:

```sh
./sdr/analog_ctl.sh route ap8
./sdr/analog_ctl.sh antenna div
./sdr/analog_ctl.sh scan
./sdr/analog_ctl.sh status
```

Antenna modes: `AUTO` probes each chain and picks the strongest; `ANT2`/`ANT3`
are the N3/G3 2×2 pair; `RX0`/`RX1` are the extra G3 chains; `MIMO` captures
`0x0c` both lanes; `MIMO01` captures `0x03` (RX0+1); `DIV` selects the stronger
lane per frame (`odji_div_choose`); `COMBINE` phase-aligns the two lanes by a
0/180° sign and sums them (equal-gain, not full calibrated MRC).
The AP8 and HOST8 routes use a short pair probe first so DIV works there too.

The goggle antennas are integrated LHCP. Software diversity cannot recover a
cross-polarized link: use a linear or LHCP antenna on the analog VTX for bench
work (RHCP cloverleaf vs LHCP goggles costs 20–30 dB), then let `AUTO`/`DIV`
handle multipath and fading.

Host verification is part of `./build.sh`:

```
cvbs: ALL PASS
analog_routes host test: ALL PASS
FM-S8 phase LUT: max error 1.070 codes (got -68, ref -69)
FM-S8 AP host test: ALL PASS
1920x1080 canvas: 640-column NTSC/PAL, aspect, bounds, parity and staged updates PASS
SDR GUI gain contract: PASS
```

Offline decode of a recorded baseband capture (`bbdump`, stored in `sdr/cvbs/captures/*.bbd`, gitignored):

```sh
cd sdr/cvbs
cc -O3 -o cvbs_replay cvbs_replay.c cvbs.c cvbs_sync.c cvbs_line.c cvbs_field.c cvbs_yuv.c -lm
mkdir -p out && ./cvbs_replay captures/r5_pan_1.bbd out -D   # -H: fp16 render (AArch64 with FP16 only)
```

---

## Build

Requires `arm-none-eabi-gcc` (for Cortex-M7 hooks), `clang` (with `--target=aarch64-linux-gnu` for static E3T binaries), and a host C compiler (to run the `cvbs` and other host tests):

```sh
./sdr/build.sh
```

To build `die_probe` standalone:

```sh
./sdr/die-usb/build.sh
```

---

## Run & Restore

```sh
# 1. Full volatile bringup + deploy + 47-ch scan + start s2_sdr_daemon
./sdr/odji_analog_start.sh

# 1b. When both N3 and G3 are connected, select the bringup target explicitly
ODJI_PRODUCT=e3t_zv300 python3 ./sdr/s2_ap_bringup.py
ODJI_PRODUCT=e3t_zv902 python3 ./sdr/s2_ap_bringup.py

# 2. Check live USB 3.0 + daemon + scan telemetry
./sdr/odji_analog_start.sh --status

# 3. Direct s2_usb3_ctl commands over adb
adb shell '/data/local/tmp/s2_usb3_ctl ping'
adb shell '/data/local/tmp/s2_usb3_ctl tune 0a3c'      # 5806.5 MHz (Raceband R5)
adb shell '/data/local/tmp/s2_usb3_ctl bw 4'             # 10 MHz BW (15.36 MSPS)
adb shell '/data/local/tmp/s2_usb3_ctl scan 0a3c'
adb shell '/data/local/tmp/s2_usb3_ctl ant 0a3b g3'      # probe RXDFE0..3, pick strongest
adb shell '/data/local/tmp/s2_usb3_ctl demods8 0x40000 0x04 0 /data/local/tmp/odji/phase.s8'
adb shell '/data/local/tmp/s2_usb3_ctl streamraw 0x800000 0x04 0 1 /data/local/tmp/odji/iq.bin'

# Route / antenna toggles on the daemon
ODJI_ROUTE=ap8 ODJI_ANT=div ./sdr/odji_analog_start.sh
ODJI_ROUTE=host8 ODJI_ANT=auto ./sdr/odji_analog_start.sh

# 4. Restore 100% stock Sparrow2 (or simply power-cycle the goggles)
./sdr/odji_analog_start.sh --stop
```
