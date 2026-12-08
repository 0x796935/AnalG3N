# Changelog

## Unreleased (Live Analog VTX Decode, Goggles 3 SDR Parity & Public Cleanup)

- **Multi-route analog RX with antenna diversity and combine:** `analog_routes.c/.h` select route and antenna per band, scan candidates and match them against the measured signal; the daemon uses the same table for its 5.8 GHz analog path. `fm_s8_ap.h` adds the FM-S8 phase LUT (max error 1.07 codes). Host tests: `analog_routes` and `FM-S8 AP` both pass; `analog_matrix.sh` measures the route/antenna matrix on hardware and writes the CSVs under `findings/sdr/`.
- **`odji-mods` control plane:** `mods/host/odji_ctl.py` and `odji_tui.py` drive a 21-mod manifest (`mods/manifest.toml`) with risk level, device applicability, dependencies and host helpers; commands cover list/status/doctor/enable/disable/install/uninstall/start/stop/apply/logs/adapters plus persistence install. 19 offline tests run against a fake adb device.
- **Firmware census:** `findings/sdr/sparrow2-firmware-map.md` (core image census, memory map, per-core module inventory, L1C band table, TXDFE register interface, `pwr.bin` decoding, IPC queues) and `findings/sdr/sparrow2-g3-live-surface-scan.md` (live G3 census: on-unit images vs offline corpus, `SDRH` blobs, host SoC and partitions, efuse window behaviour, LK console/fastboot surface).

- **Offline analysis of Goggles 3 Sparrow2 radio firmware containers (TBIE family):**
  - Documented the full `IM*H` v2 scheme end-to-end: per-file `scramble_key_encrypted` unwrap, payload AES-128-CTR (zero nonce, big-endian counter, single cipher across chunks), self-verification via `plain_cksum` + SHA-256 `payload_digest` — G3 `1400` radio set passes 5/5 images / 7 chunks.
  - Key hierarchy as visible in the headers: fourcc family tag, product-generation tag, per-file content key. G3 and N3 builds carry different generation tags for checksum-identical plaintext (controlled comparison on the `scp` image).
  - Plaintext inventory of the G3 `1400` radio firmware (`ap`, `cp`+`CP2`, `dsp`, `l1c`+`L1C2`, `scp`) — including the first Sparrow2 SCP firmware image — enabling G3↔N3 radio diffs and offline analysis of future G3 releases (RX-side, static).
  - Release lineage inventory (`01.00.0029`–`1300`): 236 unique radio images across 7 releases, including per-release radio `bootloader` (LK stage); each vendor image retains up to ~10 radio-firmware generations.
  - No key material is in the repository; see [`findings/sdr/sparrow2-container-encryption.md`](findings/sdr/sparrow2-container-encryption.md) for the container format.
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
