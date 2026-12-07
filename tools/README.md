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
