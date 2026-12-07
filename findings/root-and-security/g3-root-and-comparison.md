# Goggles 3 (`ZV902`) Root Path & Hardware Comparison vs N3

**Confirmed live (Goggles 3 `e3t_zv902`, fw `01.00.1400`, build `32055`, `userdebug/test-keys`):**
1. **Session ADB root (`adb_enable.py` / toolya scan):** Sending DUML `target 0x1b`, `cmd_set 0x07`, payload `0x01` scanning `cmd_id 0x60..0x6f` succeeded at `0x60–0x64`, disconnecting on `0x65` (the success signal) and re-enumerating ~5 s later with `adb shell id` → `uid=0(root) context=u:r:su:s0`.
2. **Shared Sparrow2 SDR die:** G3 uses the **exact same `2ca3:1020` ("C5") Sparrow2 die** on its internal USB bus (`11` `ff/43/01` interfaces, `5000M`; held `4/7/8/9`, free `0/1/2/3/5/6/10`), identical `s2_fastboot.json` 12-stage boot order, identical `/etc/commands.json` (23 sets), and identical unlinked/linked `09/45`, `09/a4`, `09/0d` gating.
3. **USB composition persistence difference on G3:** Enabling ADB puts G3 into the `acm,adb` composition (`MI_00` serial + `MI_02` ADB, dropping vendor-bulk `MI_04` / DUML until `persist.sys.usb.config` / factory state is cleared and the unit is power-cycled). Note: `setup_usb.sh` chooses `acm,adb` via `mp_state=production` + `/data/wifi_factory` rather than `persist.sys.usb.config`.
4. **Blackbox RCE & `sys_perf`:** G3 `fw 1400` includes `bb_misc_path_char_whitelist_check` in `dji_blackbox` (same sanitization as N3 `fw 1000`), closing `19/31`. Statically, `sys_perf_monitor` on G3 `1400` still retains the unquoted `busybox tar -zvcf ...` sink in `u:r:dji_services:s0` (untested live on G3).

---

## 1. Hardware & Firmware Differences (G3 `ZV902` vs N3 `ZV300`)

| Feature | Goggles N3 (`ZV300`) | Goggles 3 (`ZV902`) |
|---|---|---|
| Session ADB root (`fw 0900` / `1400`) | `exp_blackbox_rce.py` (`19/31`) | `adb_enable.py` (`0x1b`, `07/60..65`) |
| Sparrow2 die & `dji.json` | `2ca3:1020` C5, 11 interfaces, `wa520` | Identical `2ca3:1020` C5, 11 interfaces, `wa521` |
| Video transport (G3↔O4 Pro verified) | USB `2-1:1.0/1.3 → wl_prot_vdec → Hantro` | Same USB `wl_prot_vdec` path (not MIPI switch) |
| Pixelworks Iris6 (`irisdbgd`, `i2c-8`/`i2c-1 @ 0x26`) | Absent | Present (modes `1|2|4|6`) |
| CPLD (`2803`) + dual OLED panels | Absent | Present (`v22.11.11.52`) |
| `/etc/plugins.conf` (`dcam` passthrough camera) | Absent | Present (`49,580 B`) |
| `gui_input.json` key mapping (`158/28/108/103/106/105`) | 5 devices (`gpio/omc/wheel/ext_touch/ext_key`) | Identical 5 devices & key mappings (100% mod-compatible) |
| `dji_display` ioctls (`/dev/dji_display`) | Shared E3T display driver | 51 `'I'` ioctls verified in `libdji_display.so` |
| `dji_config_store` (`/system/bin/dji_config_store`) | Label `system_file` (no `_exec`) | Label `system_file` (no `_exec`) |
