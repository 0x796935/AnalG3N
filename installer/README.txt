========================================================================
  OpenDJI — DJI Goggles 3 Permanent Analog FPV Installer (v8.0)
========================================================================

BEFORE YOU START (Firmware Requirement):
  - Target device : DJI Goggles 3 (e3t_zv902), Firmware 01.00.1600 (10.00.67.17)
  - If your goggles are on an older firmware, update them FIRST via
    "DJI Assistant 2 (Consumer Drones Series)" to 01.00.1600. (This package
    intentionally includes ZERO proprietary DJI firmware images.)
  - The installer verifies firmware compatibility both before rooting (DUML)
    and over ADB, and aborts safely on mismatch.
  - Note on SELinux: Android 9 SELinux Enforcing blocks u:r:su:s0 from writing
    vendor_file even after /vendor is remounted rw. The installer runs a safe
    pre-flight write test first and immediately remounts /vendor ro if denied.
    Before permanent /vendor install/reinstall/uninstall on a fresh boot, put
    the goggles into SELinux Permissive mode (e.g. with toolya):
      adb kill-server && toolya selinux permissive --yes && adb start-server
    For session-only volatile Analog FPV without touching /vendor, use
    ../sdr/odji_analog_start.sh.

PREREQUISITES (one-time on PC/Mac):
  - macOS   : brew install android-platform-tools libusb
  - Linux   : sudo apt install android-tools-adb libusb-1.0-0 python3-venv
  - Windows : Python 3 + Android Platform-Tools (adb.exe) + libusb driver
  (The Python package 'pyusb' is auto-installed into .venv on first run.)

ONE-CLICK INSTALLATION:
  - macOS   : Double-click "Install_Analog_FPV.command"
              (or in Terminal: ./install.sh)
  - Linux   : ./install.sh
  - Windows : Double-click "install.bat"

WHAT HAPPENS AUTOMATICALLY:
  1. Waits for USB-C / OTG connection to DJI Goggles 3.
  2. Reads model & firmware version over DUML and checks compatibility.
  3. Enables session ADB root shell (DUML 0x1b / 07 / 60..6f) and waits
     for USB re-enumeration.
  4. Runs a /vendor write pre-flight check (never leaves /vendor mounted rw).
  5. Creates a verified backup of /vendor/lib64/gps.default.so (locally in
     backups/ and on-device).
  6. Installs the v8.0 stack into /vendor/odji/ (0 /system writes), runs a
     live dlopen() + HMI pre-flight check BEFORE patching gps.default.so,
     verifies all MD5s + SELinux labels, and launches the UI live.

IN-GOGGLES USAGE (no PC required):
  - On power-on, the goggles always boot 100% into stock DJI O4 digital mode.
  - Switch to Analog : Status -> Switch Aircraft -> "Analog FPV"
  - Open Quick HUD   : Press 5D Center (OK) in live Analog view
                       Tab 1 (TUNE & VIDEO): Band, Channel, QUALITY / FAST B/W /
                       RAW, 4:3 / 16:9 / ZOOM, Antenna, RX Gain, Auto Search
                       Tab 2 (DISPLAY & MORE): Live Theme switcher (6 themes),
                       PAL/NTSC, Fine Tune, 11x8 Channel Grid, Live Stats
  - Return to DJI O4 : Select any DJI aircraft or reboot the goggles.

PERFORMANCE (v8.0, measured live on DJI Goggles 3):
  - QUALITY COLOR : ~37 FPS PAL / ~44 FPS NTSC (2D comb, NEON demod, static TNR)
  - FAST B/W      : ~43-45 FPS PAL / ~52-55 FPS NTSC (4-tap anti-alias)
  - RAW CLR       : ~37 FPS PAL / ~44 FPS NTSC (unfiltered color)
  - 100% RX-only (TXDFE registers hard-blocked in the M7 hook).

MAINTENANCE, REINSTALL & EMERGENCY RECOVERY:
  Run "./uninstall.sh" (or double-click "Uninstall_Analog_FPV.command" /
  "uninstall.bat") to open the interactive 4-option maintenance menu:

    [1] Uninstall (Standard factory-stock removal)
        Removes /vendor/odji and restores stock /vendor/lib64/gps.default.so.
        Automatically falls back to option [3] if uninstall.sh is missing/fails.

    [2] Reinstall / Repair (./install.sh --reinstall)
        Rewrites all v8.0 files, permissions, SELinux labels, and boot hook,
        clears stale crash-guard/DISABLED files, and can repair a damaged
        gps.default.so from stock backup.

    [3] Emergency Backup Restore (./install.sh --restore-backup [PATH])
        Independent of /vendor/odji/uninstall.sh — 4 recovery tiers:
          Tier 1: Local backup under backups/<serial>_<date>/gps.default.so.stock
          Tier 2: On-device backup (/data/local/tmp/odji_backup/gps.default.so.stock)
          Tier 3: On-device /vendor/odji/gps.default.so.stock
          Tier 4: Bit-exact 18-byte inverse reconstruction from live gps.default.so
        Validates every restored ELF live via dlopen() + HMI before writing!

    [4] Status (./install.sh --status)
        Read-only check of firmware, RF state, /vendor mount, and render health.

SAFETY SWITCHES:
  - Instant kill switch (no /vendor write needed):
      adb shell 'touch /data/local/tmp/odji/DISABLED'
  - Self-healing watchdog: if modded dji_glasses ever exits unexpectedly,
    the goggles immediately restart stock DJI UI (zero black-screen risk).
  - Dry-run without touching /vendor:
      ./install.sh --dry-run  |  ./install.sh --reinstall --dry-run
      ./install.sh --restore-backup --dry-run
