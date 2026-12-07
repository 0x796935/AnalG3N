# `odji-mods` Framework, Bionic `LD_PRELOAD` Trap & Render Health

Technical architecture and live device constraints for [`mods/`](../../mods/README.md).

---

## 1. Framework Design & Live Verification

- **Loader (`mods/loader/loader.c`):** `LD_PRELOAD` constructor initializes an `flock`-backed crash guard on `<state>/main.lock`, scans `ODJI_MODS_DIR` (`*.so`), resolves `odji_mod_entry()`, and enforces API version checks.
  - **Why `flock` replaced PID/environ checks:** `dji_glasses` re-execs itself and double-forks short-lived workers (`ppid=1`), which falsely tripped naive startup counters (5 boots in 10 s → `DISABLED`). Using `flock` + `last_pid` ensures only the single `main` holder tracks boot health; watchdog marks boot clean after 30 s (`5` unclean boots in `120 s` writes `DISABLED`).
- **A/B CPU load impact (live N3):** Injected UI (5 loaded mods) measured load average **`9.05`** vs stock UI **`9.07`** 45 s later — zero measurable CPU overhead.
- **Runtime vs persistent flags:** Files matching `rt-*` under `/data/local/tmp/odji/` are cleared by the loader at init so stale overlay flags cannot cause reboot loops; persistent flags (`<mod-id>`) survive; per-mod filtering is supported via `/data/local/tmp/odji/enabled/<mod>.so` (`mods/host/mod_toggle.py`).

---

## 2. Critical Device Constraints (Bionic API 28, Live-Verified)

1. **Bionic `LD_PRELOAD` deadlock trap:** On Android 9 (bionic API 28), any `LD_PRELOAD`ed `.so` that references `stdio`, `pthread`, or `dirent` machinery deadlocks the host process at startup (`futex_wait`, single thread) — even if those code paths are never executed (same code runs fine on glibc).
   - **Rule:** Early byte-stream / preload hooks must be **100% syscall-based**.
   - **Compiler requirement:** Must compile with **Android NDK r27c API 28** (`bionic`). `aarch64-linux-gnu-gcc` (`glibc`) emits `DT_NEEDED "libc.so.6"` and `GLIBC_*` symbols, which Android's `linker64` rejects (`CANNOT LINK EXECUTABLE`).
2. **Interposition & path-dedup rules:**
   - A `dlopen`ed mod cannot rebind the host's libc PLT; interposing mods (e.g. `display-hook`) must be in `LD_PRELOAD` directly.
   - `bionic` deduplicates `dlopen` by exact file path; `LD_PRELOAD` and `ODJI_MODS_DIR` must reference the same path or the `.so` loads twice with separate private state.
3. **SELinux domain for UI mods:**
   - Relaunching `dji_glasses` directly in `u:r:su:s0` causes `"Connection failed"` and `0` accessibility nodes (vs `33` in `dji_services`).
   - `dji_services` cannot map `.so` files from `/data/` (`system_data_file`), only flat `/vendor/*.so` (`tools/root/vendor_push.py`).

---

## 3. Render Health Signal & Powersave

- **Render health (`api.h` + `display-hook` + `field_daemon.py`):** Because a live PID can still produce a black screen, `display-hook` calls `odji_health_frame()` on every `duss_hal_display_push_frame()`. The loader writes `<state>/frames` (`frames=<n> health=<0|1>`) once per second and refuses to mark boot clean while `health=1 && frames==0`.
- **Powersave / backlight (`aw99703-bl`):** `/sys/class/backlight/aw99703-bl/brightness` (max `2047`, default `1453`) can be set to `0` to darken the screens while ADB + UI stay active (`field_daemon.py --dim`). Because `dji_glasses`/`dji_sys` re-brighten on UI init, `--dim` must run *after* UI startup (watched by `field_daemon.py`). `/sys/class/power_supply` is empty on N3 (no battery telemetry).
- **Boot detection:** `sys.boot_completed` is empty on N3 `fw 0900`; use `/proc/sys/kernel/random/boot_id` instead (`field_daemon.py`).
