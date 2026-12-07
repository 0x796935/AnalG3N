# Goggles N3 Root Entry (`dji_blackbox` RCE) & Boot Persistence

**Confirmed live (N3 `e3t_zv300`, fw `01.00.0900`, build `29024`):**
1. **Session root (`dji_blackbox` RCE):** `dji_blackbox` runs as `uid=0` in `u:r:dji_services:s0`, which is allowed by SELinux to execute `/system/bin/sh`. Sending DUML frame `0x0a -> 0x5d`, `set 0x19`, `id 0x31`, `type 0x40` with payload `01 02 00 <len> <client string> 00` reaches `bb_event_cb_log_export_ext` (`0x5ff80`) → `bb_exp_ext_log_export_start` (`0x604f0`), which executes `"busybox df | grep <string>"` via unquoted `system()`.
2. **ADB root activation:** Running `/data/dji/boot-adb.sh` from that shell frees port 5037 (`/system/bin/adb kill-server`), sets `service.adb.root=1`, and toggles `sys.usb.config` to `rndis,mass_storage,bulk,acm,adb`, spawning `adbd --root_seclabel=u:r:su:s0`.
3. **Why `sys_perf` persistence fails cold reboots (live finding):** Although `sys_perf_monitor` executes unquoted filenames matching `ktop.log.*` inside `/blackbox/system/sys_perf/{0..3}`, it rotates the active directory `mod 4` on every boot and clears the new active directory before scanning. Therefore, cold reboots require a host-side trigger (`tools/root/n3_auto_root.sh`), while `sys_perf` hooks survive session/daemon cycles.
4. **Fw `01.00.1000` sanitization:** `dji_blackbox` added `bb_misc_path_char_whitelist_check` (`0x381f0`, 360 B), blocking shell metacharacters across all three export paths. `sys_perf_monitor` remained identical between `0900` and `1000`, and `/data` + `/blackbox` survive OTA updates.

---

## 1. Wire Protocol & Tools

- **Client:** [`tools/duml/exp_blackbox_rce.py`](../../tools/duml/exp_blackbox_rce.py) (dry-run by default; requires `--send --yes`).
- **Reply codes from `0x5d` (`19/31`):**
  - `0xe8`: handler alive, `df | grep` returned non-zero (shell ran).
  - `0x00`: `system()` returned `0` (injected command succeeded).
  - `0xd7`: exporter busy (`DAT_0018ca58 != 0`; clear with `--cancel` or `--stop`).
  - `0xe0`: handler missing or moved on this firmware build.
- **Arming `sys_perf` hooks:** [`tools/duml/perma_root_fast.py`](../../tools/duml/perma_root_fast.py) places 4 hook filenames (`ktop.log.9999901..04;x=${PATH:0:1};sh ${x}data${x}dji${x}boot-adb.sh`) into all 4 `/blackbox/system/sys_perf/{0..3}` directories (since the compressor's `[count-4, count-3)` window requires ≥4 files). Kill switch: `touch /data/dji/perma_off`.
- **Host auto-root daemon:** [`tools/root/n3_auto_root.sh`](../../tools/root/n3_auto_root.sh) monitors USB for `2ca3:0020` without ADB, configures the RNDIS route (`192.168.60.1/32` → `192.168.60.2`), and invokes `exp_blackbox_rce.py --cmd "foo;sh /data/dji/boot-adb.sh"`.

---

## 2. Hard Constraints on N3

| Surface | Policy / State | Consequence |
|---|---|---|
| `/system` | `dm-verity` mode 2 (`restart_on_corruption`) | **Never write `/system`.** |
| `boot` cmdline | `mp_state=production`, `secure_debug=0` | `setup_usb.sh` always boots without ADB until triggered post-boot. |
| `su:s0` vs `dji_services` | Enforcing SELinux | `su:s0` can execute from `/data/local/tmp/`, whereas `dji_services` can write flat `/vendor/*.so` files (via `tools/root/vendor_push.py`) and flush `/dev/unrd`. |
