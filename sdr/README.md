# sdr/ — Internal Sparrow2 5.8 GHz SDR Stack (N3 / G3)

100% internal, **receive-only** software-defined radio stack running directly on the DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) and Goggles 3 (`e3t_zv902`, fw `01.00.1400`) Sparrow2 radio die (`2ca3:1020`, Cortex-M7 AP + L1C + `RXDFE`) and E3T Linux ARM64 host CPU. Zero external RF hardware required. Supports Linux and Windows (`libusb-win32` + WSL2) hosts.

See [`../findings/sdr/sparrow2-architecture.md`](../findings/sdr/sparrow2-architecture.md), [`../findings/sdr/rxdfe-and-iq-streaming.md`](../findings/sdr/rxdfe-and-iq-streaming.md), and [`../findings/sdr/analog-fm-cvbs-and-ui.md`](../findings/sdr/analog-fm-cvbs-and-ui.md) for the underlying reverse-engineering details.

---

## Components

| File | Target | Role |
|---|---|---|
| `s2_ap_hook.c` / `s2_ap_hook.ld` | Sparrow2 AP (Cortex-M7) | Volatile ITCM hook (`0x00051000`, builds `s2_ap_hook.bin` for N3 `0900` and `s2_ap_hook_g3.bin` via `-DTARGET_G3_1400` for G3 `1400`): opens `usb0bulk10` (`iface 10`), maps SHARERAM RW (`R12`), hard-blocks `TXDFE`, enforces `bw` in `{4, 5}` with a 35 ms post-lock RFIC settle delay, provides `CMD_TUNE_5G`, `CMD_SCAN_CH`, `CMD_IQ_CAPTURE`, `CMD_IQ_STREAM_I8`, `CMD_IQ_STREAM_RAW` (`25.52 MB/s` live on G3), and target-agnostic `CMD_RESTORE_DIGITAL` (`cmd=14`). |
| `s2_sdr_agent.c` / `s2_sdr.ld` | Sparrow2 AP (bare-metal) | Standalone LK-chainable probe agent for raw register & `RXDFE` inspection. |
| `s2_sdr_daemon.c` | E3T Linux (ARM64) | Freestanding `-nostdlib` daemon (`105 KB`, links `fm_cvbs_demod.c`): drives `usb0bulk10`, captures `16 ms` single-ant un-duplicated `15.36 MSPS` I/Q (`ant=0x04/0x08`), renders live decoded NTSC/PAL video into `sdr-canvas.bin` when H-sync locks (or FFT/waterfall/Raceband fallback), runs the 47/67-ch scanner, handles `<100 ms` `DIGITAL ↔ ANALOG` switches, and bridges IPC with `analog-menu` & `sdr-view`. |
| `fm_cvbs_demod.c` / `.h`, `test_fm_cvbs.c` | E3T Linux / Host | Freestanding NTSC/PAL FM-CVBS demodulator + synthetic 5.8 GHz FPV VTX host test suite (live-verified on real `5805 MHz` NTSC VTX). |
| `s2_usb3_ctl.c` | E3T Linux (ARM64) | Static `usbfs` CLI (`ping`, `tune`, `bw`, `scan`, `iq <outfile> [len] [cfg] [ant] [sfc]`, `stream`, `streamraw`, `restore`, `bench`, `r32`, `w32`). |
| `s2_ap_bringup.py` | Host PC | Auto-detects N3 (`e3t_zv300`) vs G3 (`e3t_zv902`), boots Sparrow2 to LK, patches Band 4 (`5470.5–5969.5 MHz`), injects the matching hook binary, and restarts `dji.sdrs_agent_service`. |
| `sparrow2_lk_dump.py` | Host PC | Cross-platform helper library + plaintext RAM dumper for Sparrow2 LK (`] `) UART console + fastboot (`e3t_zv300` & `e3t_zv902`). |
| `odji_analog_start.sh` | Host PC | One-command bringup, deployment to `/data/local/tmp/odji/`, daemon launch, `--status`, and `--stop` stock restore. |
| `iq_inspect.py` | Host PC | Offline spectrum / DC / PSD analyzer for captured `RXDFE` binary I/Q dumps. |
| `die-usb/` | E3T Linux (ARM64) | Freestanding `usbfs`-only BootROM (`2ca3:0040`) & LK (`18d1:d00d`) loader (`die_probe.c`) — no `libusb` required. |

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

# 2. Check live USB 3.0 + daemon + scan telemetry
./sdr/odji_analog_start.sh --status

# 3. Direct s2_usb3_ctl commands over adb
adb shell '/data/local/tmp/s2_usb3_ctl ping'
adb shell '/data/local/tmp/s2_usb3_ctl tune 0a3c'      # 5806.5 MHz (Raceband R5)
adb shell '/data/local/tmp/s2_usb3_ctl bw 4'             # 10 MHz BW (15.36 MSPS)
adb shell '/data/local/tmp/s2_usb3_ctl scan 0a3c'

# 4. Restore 100% stock Sparrow2 (or simply power-cycle the goggles)
./sdr/odji_analog_start.sh --stop
```
