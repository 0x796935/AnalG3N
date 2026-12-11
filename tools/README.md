# tools/ — Root, DUML & Safe Recovery Toolbox

Lean host-side utilities required for **ADB root**, **read-only status/recon**, **two-domain `/vendor` mod deployment**, and **multi-gated partition backup/recovery**.

---

## Layout

### `tools/duml/` — DUML v1 Client & N3 `fw 0900` Root Entry
- [`tools/duml/README.md`](duml/README.md) — package docs, frame layout, and read-only CLI (`identify`, `version`, `heartbeat`, `listen`, `selftest`).
- `tools/duml/duml/` — pure-stdlib DUML v1 codec (`frame.py`, `payload.py`) + PyUSB MI4 transport (`transport.py`, `client.py`).
- `tools/duml/tests/` — offline `unittest` suite (`python3 -m unittest discover -s tools/duml/tests -v`).
- `tools/duml/exp_blackbox_rce.py` — guarded N3 `fw 0900` `dji_blackbox` (`19/31`) root RCE client (`--probe` / `--marker` / `--cmd` / `--shell`, requires `--send --yes`).
- `tools/duml/perma_root_fast.py` — arms the 4-directory `sys_perf` hook chain for session/restart root retention on N3 `fw 0900` (requires `--yes`).

### `tools/root/` — ADB Enable, Auto-Root, Recon & `/vendor` Push
- `tools/root/adb_enable.py` — guarded DUML `0x1b` (`07/60..6f`) session ADB root enabler (verified on Goggles 3 `fw 1400`).
- `tools/root/n3_auto_root.sh` — Linux host loop watching USB `2ca3:0020` for unrooted N3 (`fw 0900`) and triggering `exp_blackbox_rce.py` + `/data/dji/boot-adb.sh`.
- `tools/root/n3_root_probe.sh` — read-only on-device surface capture over root ADB (`--list` to print commands).
- `tools/root/die_status.py` — read-only Sparrow2 die (`0x0e`) status reader (`00/01`, `09/45`, `09/a4`, `09/55 0002`, `09/2c`; `--selftest` works offline).
- `tools/root/vendor_push.py` — two-domain (`su` remount + `dji_services` write + MD5 check + `ro` remount) installer for flat `/vendor/*.so` mods.

### `tools/safe-restore/` — Partition Backup & BootROM Die Rescue
- [`tools/safe-restore/README.md`](safe-restore/README.md) — 9 safety gates and brick recovery matrix.
- `tools/safe-restore/safe_restore.py` — double-verified SHA-256 partition `backup`, `verify`, multi-gated `restore`, and offline `selftest`.
- `tools/safe-restore/rescue_die.py` — automated BootROM (`gpio0` → `2ca3:0040`) → `brload` → LK (`18d1:d00d`) rescue confirmation for Sparrow2.

### `tools/fw_offset_finder.py` - Automated Firmware Offset Finder & Bundle Collector
- Pure Python 3.9+ (zero external dependencies) utility for diagnosing MD5 / firmware mismatches on DJI Goggles 3 (`e3t_zv902`) and Goggles N3 (`e3t_zv300`) and recovering every AnalG3N UI and receive-only Sparrow2 offset automatically.
- **Users (read-only diagnosis & privacy-safe bundle):**
  ```bash
  python3 tools/fw_offset_finder.py collect --bundle g3_fw_bundle.tar.gz
  ```
  Checks device build props, all `/vendor/modem_firmware/sparrow2/` aircraft modem sets (including instant detection when `za530_lite/ap.img` already matches `01.00.1600` even if paired to O4 Pro / Avata 2 / O3 / Neo), and locally analyzes `libew_gls.so` + `gps.default.so`. Produces a small (~5 KiB) `report.json` bundle containing zero `/cali/` calibration data, zero serial numbers, and zero proprietary DJI binaries unless `--include-modem-imgs` is explicitly passed.
- **Maintainers (offline offset discovery & code generation):**
  ```bash
  python3 tools/fw_offset_finder.py analyze <bundle_or_dump_dir> --emit-code
  ```
  Automatically resolves offsets across `libew_gls.so` (Android `APS2` / `DT_RELA` GOT + VMT + AArch64 prologues), `gps.default.so`, `lk_bllk.bin`, `ap.bin`, `cp.bin` (including Thumb-2 `b.w` branch encoding), `l1c_bllk.bin`, `l1c2.bin`, and `IM*H` `.img` headers, comparing every entry against the `01.00.1600` baseline and emitting ready-to-paste C `#define`s and `s2_rf_switch.sh` lines.
- **Offline unit tests:** `python3 tools/test_fw_offset_finder.py`.

### `tools/latency_flash.html` + `tools/video_latency.py` - Glass-to-Glass Latency Test
- Open `latency_flash.html` full-screen on a PC. It flips between white with a green border and black with a magenta border at random 350-850 ms intervals.
- Point the drone camera at the PC screen, then film the PC screen and a goggle eyepiece together with a phone in slow motion (240 fps is best).
- Measure the clip:
  ```bash
  python3 tools/video_latency.py out.html full:~/Downloads/clip.mp4 --lens x0,x1,y0,y1 --pc-box x0,x1,y0,y1
  ```
  Boxes are in 270x480 portrait pixels: `--lens` frames the eyepiece, `--pc-box` the PC screen or its border. Slow-motion clips are scaled back to real time automatically, using the phone's `capture.fps` tag. Lower the phone's exposure so the eyepiece isn't blown out; a clipped eyepiece hides the switch from the `full` mode.
- The tool prints the median latency per switch direction plus a cross-correlation lag, and writes an HTML chart. v10 measured about 52 ms on the G3 (`docs/media/latency-240fps-slowmo.mp4`).
