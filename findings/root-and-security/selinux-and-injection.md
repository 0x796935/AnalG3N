# SELinux Domains, `/vendor` Exec Surface, `unrd` Gating & Injection Paths

Covers the exact SELinux boundaries on N3 (`e3t_zv300`, Android 9 API 28, enforcing) verified against binary `precompiled_sepolicy` v30, the exact CIL triple (`plat_sepolicy.cil` + `mapping/28.0.cil` + `vendor_sepolicy.cil`), and live `kmsg` AVC denials.

---

## 1. Domain Comparison: `su:s0` vs `dji_services` vs `init`

| Capability | `u:r:su:s0` (ADB root) | `u:r:dji_services:s0` (`dji_blackbox`, `dji_sys`, `dji_glasses`, `sys_perf_monitor`) |
|---|---|---|
| Execute `/data/local/tmp/*` (`system_data_file`) | **Allowed** | **Denied** (no `execute`/`execmod` on any `*_data_file` or `tmpfs`) |
| `mmap` / `LD_PRELOAD` `.so` from `/data` | **Allowed** | **Denied** (`CANNOT LINK EXECUTABLE ... Permission denied`) |
| `LD_PRELOAD` `.so` from `/vendor` (`vendor_file`) | **Allowed** (`rx`) | **Allowed** (`vendor_file: execute`) |
| Create/overwrite flat `/vendor/*.so` files | **Denied** (`neverallow` on `vendor_file` write) | **Allowed** (cannot `mkdir /vendor/odji/` or write `/vendor/etc`) |
| `mount -o remount,rw /vendor` | **Allowed** | Denied |
| `block_device` `blk_file:write` (`unrd_flush` on `env`) | **Denied** (`avc: denied { write } on mmcblk0p2`, `-13`) | **Allowed** (`dji_domain` attribute includes `(dev_type sdcard_type)` → 80 types) |
| `/dev/unrd` ioctls (`device:chr_file`) | Unrestricted `ioctl` | `allowx` limited to `0x7581`, `0x7584..0x7587` (`0x7582` `unrd_delete` **denied**) |
| `dji_glasses` UI networking / DCS (`@/duss/mb/*`) | **Broken** ("Connection failed", 0 accessibility nodes) | **Stock behavior** (33 accessibility nodes, full DCS/MB connectivity) |
| `process:execmem` (`mprotect(PROT_EXEC)` on anon mem) | Allowed | Allowed (`vendor_sepolicy.cil:1397`) |

---

## 2. Two-Domain `/vendor` Push Procedure (`tools/root/vendor_push.py`)

Because `su` owns `remount` and `dji_services` owns `vendor_file` writes, installing mods into `/vendor/` (required if `dji_glasses` runs in `dji_services`) uses a strict 3-step two-domain procedure:
1. `su`: `mount -o remount,rw /vendor`
2. `dji_services` (via blackbox RCE `19/31`): write flat `/vendor/<file>.tmp` → `sync` → `rename` → `chmod 755`
3. `su`: verify `md5sum` against host, then `mount -o remount,ro /vendor` (never leave `/vendor` `rw` over reboot).

> **Note for `odji_analog_start.sh`:** For rapid SDR + UI development without touching `/vendor`, `/data/local/tmp/odji/` is used directly in `su` / root shell contexts (`mods/host/install_mods.py --dev-root /data/local/tmp/odji`).

---

## 3. Injection Paths & Closed/Scoped Leads

- **Boot-persistent `LD_PRELOAD` in `boot-adb.sh` (M2, disproven 2026-12-02):** Using `setprop dji.glasses_service 0` + launching `/system/bin/dji_glasses` from `/data` failed because `boot-adb.sh` runs in `dji_services` (cannot map `/data/*.so`), while stopping `init`'s `dji_glasses` killed the stock UI. Host-side `field_daemon.py` or RCE launch is used instead.
- **`dji_sys` stop/start (`setprop dji.system_service 0`) (negative 2026-12-06):** Stopping `dji_sys` tears down the USB gadget (`2ca3:0020` drops off the host bus), requiring a physical power-cycle to recover.
- **DCS (`dji_config_store`) path:**
  - `dji_config_store` subcmd `8` (`import_exist`, `0x50/0x10`) passes `tar -xf` with `./../../../` traversal in local toybox tests, and `/init.rc` shadows `djiconfigstore.rc` so `dcs_server` **does** run live (`cali_raw1` AGPS sync every 62 s). However, `/system/bin/dji_config_store` on N3/G3 is labeled `system_file` (lacks `_exec` / `file_contexts` entry) and `/data/export` remains empty.
- **Domain-preserving injection blockers (2026-12-03):** `ptrace` on `dji_services` is restricted to `crash_dump`; `wrap.*` properties, `mount --bind`, and `SWARM` (`0x54`) are blocked or dead code on retail N3.
- **Reflective ELF64 loader (`elf_loader.c`):** Proven offline on x86-64 + `qemu-aarch64` against N3's real `linker64` + `libc.so` for **16/17** mods (`PROT_READ` file mapping → anonymous `mprotect(RX)` via `process:execmem`, no file-backed `PROT_EXEC`). Only `resource-redirect` requires `LD_PRELOAD` for `dlsym(RTLD_NEXT)`. Live `dji_services` kernel `execmem` test remains pending.
