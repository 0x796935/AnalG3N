# sdr/ — Internal Sparrow2 5.8 GHz SDR Stack (N3 / G3)

100% internal, **receive-only** software-defined radio stack running directly on the DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) and Goggles 3 (`e3t_zv902`, fw `01.00.1400`) Sparrow2 radio die (`2ca3:1020`, Cortex-M7 AP + L1C + `RXDFE`) and E3T Linux ARM64 host CPU. Zero external RF hardware required. Supports Linux and Windows (`libusb-win32` + WSL2) hosts.

See [`../findings/sdr/sparrow2-architecture.md`](../findings/sdr/sparrow2-architecture.md), [`../findings/sdr/rxdfe-and-iq-streaming.md`](../findings/sdr/rxdfe-and-iq-streaming.md), and [`../findings/sdr/analog-fm-cvbs-and-ui.md`](../findings/sdr/analog-fm-cvbs-and-ui.md) for the underlying reverse-engineering details.

---

## Components

| File | Target | Role |
|---|---|---|
| `s2_ap_hook.c` / `s2_ap_hook.ld` | Sparrow2 AP (Cortex-M7) | Volatile ITCM hook (`0x00051000`, builds `s2_ap_hook.bin` for N3 `0900` and `s2_ap_hook_g3.bin` via `-DTARGET_G3_1400` for G3 `1400`): opens `usb0bulk10` (`iface 10`), maps SHARERAM RW (`R12`), hard-blocks `TXDFE`, enforces `bw` in `{4, 5}` with a 35 ms post-lock RFIC settle delay, provides `CMD_TUNE_5G`, `CMD_SCAN_CH`, `CMD_IQ_CAPTURE`, `CMD_IQ_STREAM_I8`, `CMD_IQ_STREAM_RAW` (`25.52 MB/s` live on G3), `CMD_IQ_DEMOD_S8` (on-AP FM-S8), and target-agnostic `CMD_RESTORE_DIGITAL` (`cmd=14`). |
| `s2_sdr_agent.c` / `s2_sdr.ld` | Sparrow2 AP (bare-metal) | Standalone LK-chainable probe agent for raw register & `RXDFE` inspection. |
| `s2_sdr_daemon.c` | E3T Linux (ARM64) | Freestanding `-nostdlib` daemon (`131 KB`, links `fm_cvbs_demod.c` + `analog_routes.c`): drives `usb0bulk10`, runs the selected `host16`/`host8`/`ap8`/`raw` route and `auto`/`ant2`/`ant3`/`rx0`/`rx1`/`mimo`/`div` antenna mode, renders live decoded NTSC/PAL video into `sdr-canvas.bin` when H-sync locks (or FFT/waterfall/Raceband fallback), runs the 47/67-ch scanner, handles `<100 ms` `DIGITAL ↔ ANALOG` switches, and bridges IPC with `analog-menu` & `sdr-view`. |
| `fm_cvbs_demod.c` / `.h`, `test_fm_cvbs.c` | E3T Linux / Host | Freestanding NTSC/PAL FM-CVBS demodulator + synthetic 5.8 GHz FPV VTX host test suite (live-verified on real `5805 MHz` NTSC VTX); also hosts the `host8` int8 and `ap8` phase front-ends. |
| `fm_s8_ap.h` / `tools/gen_atan_lut.py` | Sparrow2 AP / Host | Clean-room fixed-point FM-S8 discriminator: 256-entry `atan` LUT, `127` codes ≈ π rad; generated table, host accuracy/antisymmetry test. |
| `analog_routes.c` / `.h`, `test_analog_routes.c` | E3T Linux / Host | Antenna/route mapping (AUTO/ANT2/ANT3/RX0/RX1/MIMO/DIV/MIMO01/COMBINE; HOST16/HOST16RAW/HOST8/AP8/RAW), N3/G3 chain scan masks, per-frame diversity selector, sign-aligned combiner. |
| `analog_offline.c` | Host PC | Offline decoder for `host16`/`host8`/`ap8` captures → PPM (companion to the RAW route and `s2_usb3_ctl`). |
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

## Analog routes & antenna toggles

Every live path is selectable at runtime. The same choices are exposed by the
daemon CLI, `analog.cmd`, `analog.status`, the analog-menu rows, and the
launcher environment.

| Toggle | Values | Effect |
|---|---|---|
| `--route` / `set-route` | `host16`, `host16raw`, `host8`, `ap8`, `raw` | where the FM discriminator runs |
| `--ant` / `set-antenna` | `auto`, `ant2`, `ant3`, `rx0`, `rx1`, `mimo`, `div`, `mimo01`, `combine` | which RXDFE chain(s) feed the dump engine |
| `--target` | `n3`, `g3` | 2-chain (N3) or 4-chain (G3) AUTO scan |
| `ant-scan` | action | probe the chains and update the AUTO choice |

| Route | Path | Host test |
|---|---|---|
| **HOST16** | raw int16 I/Q snapshot → E3T `fm_cvbs_process_i16` | `25.02 dB` PSNR |
| **HOST16RAW** | continuous zero-copy int16 I/Q (`CMD_IQ_STREAM_RAW`) → E3T | same demod, no DMA freeze |
| **HOST8** | int8 I/Q (`CMD_IQ_STREAM_I8`, decim=2) → E3T `fm_cvbs_process_i8` | `23.83 dB` PSNR |
| **AP8** | on-AP FM-S8 phase (`CMD_IQ_DEMOD_S8`) → E3T `fm_cvbs_process_phase_i8` | `24.94 dB` PSNR, 4 KiB split-block identical |
| **RAW** | capture int16 I/Q to `/data/local/tmp/odji/capture_<MHz>MHz.iq` | decode offline with `analog_offline host16` |

AP8 is the lowest-USB route but is CPU/AXI-bandwidth sensitive on the AP: if the
DMA ring laps, the discriminator restarts and the E3T re-locks. Use `host16`
as the safe default and `ap8` when you want to offload the E3T or test the
on-die path. AP8 `signal_db` is derived from phase activity, not a calibrated
RF power measurement; use `ant`/`scan` for RF RMS. Repeated AP8 runs can leave
the volatile hook endpoint unresponsive; re-run `s2_ap_bringup.py` if a fresh
daemon reports `ping failed` after AP8.

### Choosing a route

| Situation | Route | Antenna |
|---|---|---|
| Default, best picture quality | `host16` | `auto` |
| Continuous raw I/Q, no DMA freeze | `host16raw` | `auto` |
| Weak/fading VTX, two good chains | `host16` | `div` |
| Two phase-coherent chains, +SNR | `host16`/`host16raw` | `combine` |
| Lowest E3T CPU / lowest USB | `ap8` | `div` |
| Lowest USB with E3T discriminator | `host8` | `div` |
| Record now, decode later | `raw` | fixed or `mimo` |
| 2×2 capture for analysis | `raw` | `mimo` |
| G3 RX0+1 pair for analysis | `raw` | `mimo01` |
| G3 extra chains (`RXDFE0/1`) | any | `rx0`/`rx1` |
| Cross-polarized VTX | fix the VTX antenna first | — |

### Live verification checklist

1. Bring up the hook: `./sdr/s2_ap_bringup.py` (or the full `./sdr/odji_analog_start.sh`).
2. Probe the chains: `adb shell '/data/local/tmp/s2_usb3_ctl ant 0a3b g3'` → prints per-chain RMS and `BEST mask`.
3. Capture the on-die route: `adb shell '/data/local/tmp/s2_usb3_ctl demods8 0x1e0000 0x04 0 /data/local/tmp/odji/phase.s8'`.
4. Pull and decode: `adb pull /data/local/tmp/odji/phase.s8` then
   `./sdr/analog_offline ap8 phase.s8 out.ppm`.
5. Toggle the daemon: `ODJI_ROUTE=ap8 ODJI_ANT=div ./sdr/odji_analog_start.sh`
   (or live: `./sdr/analog_ctl.sh route ap8; ./sdr/analog_ctl.sh antenna div`)
   and check `analog.status` for `route=`, `ant_mode=`, `ant_mask=`, `ant_rms=`.
6. Compare routes on the same VTX (`host16`, `host8`, `ap8`) and record
   `hsync`, `vsync` and `cvbs` for each.

### Route × antenna matrix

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
analog_routes host test: ALL PASS
FM-S8 phase LUT: max error 1.070 codes
TEST1 15.36M 25dB ... psnr=25.02dB
TEST4 15.36M AP8 LUT PHASE ... psnr=24.94dB
TEST5  7.68M HOST8 INT8 I/Q ... psnr=23.83dB
TEST6 AP8 SPLIT 4K BLOCKS ... same_fb=1
analog_offline ap8/host16 smoke: OK
```

Offline decode of any capture:

```sh
./sdr/analog_offline host16 capture_5805MHz.iq out.ppm
./sdr/analog_offline host8  capture.iq8 out.ppm 7680000
./sdr/analog_offline ap8    capture.s8  out.ppm 15360000
```

---

## Build

Requires `arm-none-eabi-gcc` (for Cortex-M7 hooks), `clang` (with `--target=aarch64-linux-gnu` for static E3T binaries), and optionally `gcc` (to run the offline `fm_cvbs_demod` host test):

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
