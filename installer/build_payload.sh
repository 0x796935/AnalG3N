#!/usr/bin/env bash
# Reproducibly rebuilds all open-source binaries in installer/payload/ from sdr/ and mods/
# and optionally packages a standalone release ZIP (zero proprietary DJI files).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PAY="$ROOT/installer/payload"

echo "[1/3] Building sdr/ Cortex-M7 hooks, ARM64 daemon, usb3 ctl, die_probe, and libodji_boot.so..."
(cd "$ROOT/sdr" && ./build.sh)

echo "[2/3] Building mods/ via Android NDK (or Docker)..."
if ! command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    NDK_BIN="$(ls -d "$HOME"/Library/Android/sdk/ndk/*/toolchains/llvm/prebuilt/*/bin 2>/dev/null | tail -n 1 || true)"
    [ -n "$NDK_BIN" ] && export PATH="$NDK_BIN:$PATH"
fi
if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    make -C "$ROOT/mods" CC=aarch64-linux-android28-clang all
else
    make -C "$ROOT/mods" docker
fi

echo "[3/3] Staging fresh open-source binaries into installer/payload/..."
mkdir -p "$PAY/mods" "$PAY/themes" "$PAY/bg"
# Release version (single source: mods/analg3n_version.h); installed as /vendor/odji/VERSION.
VER="$(sed -n 's/^#define ANALG3N_VERSION "\([^"]*\)".*/\1/p' "$ROOT/mods/analg3n_version.h" | tr -d '\r')"
[ -n "$VER" ] || { echo "ERROR: ANALG3N_VERSION not found in mods/analg3n_version.h" >&2; exit 1; }
printf '%s\n' "$VER" > "$PAY/VERSION"
cp "$ROOT/sdr/s2_ap_hook_g3.bin" "$PAY/"
cp "$ROOT/sdr/s2_cp_hook_g3.bin" "$PAY/"
cp "$ROOT/sdr/s2_ap_hook.bin" "$PAY/"
cp "$ROOT/sdr/s2_sdr_daemon" "$PAY/"
cp "$ROOT/sdr/s2_usb3_ctl" "$PAY/"
cp "$ROOT/sdr/s2_tg_radio" "$PAY/"
cp "$ROOT/sdr/tg_radio_hook.bin" "$PAY/"
cp "$ROOT/sdr/die-usb/die_probe" "$PAY/"
cp "$ROOT/sdr/libodji_boot.so" "$PAY/b.so"
cp "$ROOT/sdr/s2_rf_switch.sh" "$PAY/"
cp "$ROOT/sdr/odji_boot.sh" "$PAY/"
cp "$ROOT/sdr/odji_uninstall.sh" "$PAY/uninstall.sh"
cp "$ROOT/mods/build/libodji_loader.so" "$PAY/"
for m in mod_display_hook.so mod_input_guard.so mod_sdr_view.so mod_analog_menu.so mod_switch_aircraft.so mod_sounds.so mod_background.so mod_cal_hide.so; do
    cp "$ROOT/mods/build/$m" "$PAY/mods/$m"
done
cp -r "$ROOT/mods/mods/analog-menu/themes/"* "$PAY/themes/"
rm -f "$PAY/bg/"*.jpg
cp "$ROOT/mods/mods/analog-menu/wallpapers/"*.jpg "$PAY/bg/" 2>/dev/null || true
python3 "$ROOT/installer/installer.py" --selftest
echo "OK: installer/payload/ (AnalG3N v$VER) refreshed and verified!"
