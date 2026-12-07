# Security, Safety Rules & Recovery Policy

OpenDJI operates strictly on **personally owned hardware** for interoperability, diagnostics, and repair. Follow these invariants whenever running or extending tools in this repository.

---

## 1. Hard Safety Rules

1. **Own hardware only.** Never run root, DUML, or flashing tools against equipment you do not own.
2. **Receive-only RF operation.** No transmit, jamming, or spoofing paths are implemented or permitted:
   - `sdr/s2_ap_hook.c` hard-blocks writes to `TXDFE` (`0x52080000..0x5209ffff`) and `CP/TX-release` (`0x50013150..0x5001315f`).
   - `CMD_TUNE_5G` restricts tuning strictly to valid 5 GHz receive bands.
3. **Never write `/system`.** `/system` is protected by `dm-verity` (`restart_on_corruption`), and there is no public AP recovery path if a boot-critical partition is corrupted.
4. **Never touch `mmcblk0rpmb` or OTP/efuses.** `safe_restore.py` unconditionally refuses `rpmb` (Gate G8).
5. **Never leave `/vendor` mounted `rw` over a reboot.** When deploying `/vendor/*.so` mods via [`tools/root/vendor_push.py`](tools/root/vendor_push.py), always verify MD5 and remount `ro` immediately.
6. **External analog routes rejected.** All analog SDR reception runs internally on the goggles' own Sparrow2 die + E3T SoC (see [`findings/sdr/rejected-external-routes.md`](findings/sdr/rejected-external-routes.md)).

---

## 2. Brick Vectors & Recovery Paths

The goggles have **no Android recovery partition**. Highest-risk partitions are `mmcblk0boot0`/`boot1` (LK + TOS, 4 MiB outside GPT) and `env` (`UNR0` A/B slot state).

- **Always back up first:** Run `python3 tools/safe-restore/safe_restore.py backup --out ~/goggles-backup` before experimenting with partitions or `/vendor`.
- **Multi-gated restore:** [`tools/safe-restore/safe_restore.py`](tools/safe-restore/safe_restore.py) enforces 9 gates (including active-slot protection, bootloader/env explicit flags, and mandatory read-back SHA-256 verification).
- **Sparrow2 die rescue:** Because the Sparrow2 AP hook (`sdr/s2_ap_hook.bin`) and Band 4 expansion live purely in volatile RAM, a power-cycle or `./sdr/odji_analog_start.sh --stop` restores 100% stock `2ca3:1020`. If the die fails to boot, [`tools/safe-restore/rescue_die.py`](tools/safe-restore/rescue_die.py) verifies the BootROM (`gpio0` → `2ca3:0040`) → `brload` → LK (`18d1:d00d`) rescue path.
- **UI mod kill switch:** `adb shell 'touch /data/local/tmp/odji/DISABLED'` disables `libodji_loader.so`, and the built-in `flock` crash guard auto-disables mods after 5 unclean starts within 120 s.

---

## 3. Repository Privacy & Hygiene

Before pushing changes or logs to a public fork, never commit:
- Device serial numbers, ADB IDs, personal MACs, private LAN IPs, or personal paths/usernames.
- Raw DJI flight logs (`flight_record/`, `*.DAT`, `DJIFlightRecord*`).
- Extracted DJI vendor binaries (`*.img`, `bootarea*`, firmware archives).
