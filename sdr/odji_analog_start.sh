#!/usr/bin/env bash
# odji_analog_start.sh — Standalone Volatile Analog Source Launcher for DJI Goggles 3 & N3
#
# Deploys the 100% volatile Analog Source stack to /data/local/tmp/odji/ (ZERO /vendor or
# /system writes — rebooting the goggles always restores 100% stock DJI O4 firmware):
#   - s2_rf_switch.sh        (on-device standalone volatile RF setup & stock HW-reset revert)
#   - s2_ap_hook_g3.bin / s2_ap_hook.bin (RX-only volatile Sparrow2 AP hook + Band 4)
#   - s2_usb3_ctl            (USB 3.0 bulk10 control & ping tool)
#   - s2_sdr_daemon          (standalone live PAL/NTSC full-field FM-CVBS daemon)
#   - libodji_loader.so + mod_display_hook.so + mod_analog_menu.so + mod_sdr_view.so
#     (live 3x full-screen 4:3/16:9 overlay + SETUP/REVERT modal popup + BACK controls)
#
# Usage:
#   ./sdr/odji_analog_start.sh                  # Deploy + start daemon + reload UI with mods
#   ./sdr/odji_analog_start.sh --no-ui          # Deploy + start daemon only (leave stock UI)
#   ./sdr/odji_analog_start.sh --status         # Show live Sparrow2 + daemon + UI status
#   ./sdr/odji_analog_start.sh --stop           # Revert RF to stock O4 + restore stock UI
#
# Optional env:
#   ADB="adb -t <id>"   Select specific ADB transport

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
ADB="${ADB:-adb}"
MODE="start"
WITH_UI=1

for arg in "$@"; do
    case "$arg" in
        --no-ui)        WITH_UI=0 ;;
        --skip-bringup) ;; # backward-compat no-op (bringup is now on-demand on-device!)
        --status)       MODE="status" ;;
        --stop)         MODE="stop" ;;
        -h|--help)
            sed -n '2,22p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

adb_sh() {
    $ADB shell "$@"
}

if [ "$MODE" = "status" ]; then
    echo "=== Device & Sparrow2 RF State ==="
    adb_sh 'echo "product=$(getprop ro.product.device)"; /system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh status 2>/dev/null || echo "rf_switch not deployed"'
    echo "=== s2_sdr_daemon & dji_glasses ==="
    adb_sh "ps -A 2>/dev/null | grep -E '[s]2_sdr_daemon|[d]ji_glasses' || true"
    echo "=== /data/local/tmp/odji/analog.status ==="
    adb_sh "cat /data/local/tmp/odji/analog.status 2>/dev/null || echo '(missing)'"
    echo "=== Deployed ODJI mods ==="
    adb_sh "ls -la /data/local/tmp/odji/mods 2>/dev/null || echo '(missing)'"
    exit 0
fi

if [ "$MODE" = "stop" ]; then
    echo "[1/3] Stopping s2_sdr_daemon and clearing volatile UI state..."
    adb_sh "pkill -x s2_sdr_daemon 2>/dev/null || killall s2_sdr_daemon 2>/dev/null || true; rm -f /data/local/tmp/odji/analog-on /tmp/odji-sdr-canvas.bin /tmp/odji-rf-popup.txt"
    echo "[2/3] Reverting Sparrow2 to stock DJI O4 digital RF (HW reset wipes RAM)..."
    adb_sh 'if [ -x /data/local/tmp/odji/s2_rf_switch.sh ]; then
        /system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh revert
    else
        setprop dji.sdrs_agent_service 0
        echo 0 > /sys/class/gpio/gpio0/value 2>/dev/null || true
        sleep 0.3
        echo 1 > /sys/class/gpio/gpio0/value 2>/dev/null || true
        sleep 0.5
        setprop dji.sdrs_agent_service 1
    fi'
    echo "[3/3] Restoring stock dji_glasses UI..."
    adb_sh 'pkill -x dji_glasses 2>/dev/null || true; setprop dji.glasses_service 0; sleep 0.5; setprop dji.glasses_service 1'
    echo "Done. Restored 100% stock DJI O4 digital RF and stock UI (zero persistent changes)."
    exit 0
fi

# --- MODE: start ---
PROD="$(adb_sh 'getprop ro.product.device' | tr -d '\r\n')"
echo "[1/4] Detected goggles: ${PROD:-unknown}. Checking local builds..."
for req in "$SCRIPT_DIR/s2_ap_hook_g3.bin" "$SCRIPT_DIR/s2_ap_hook.bin" "$SCRIPT_DIR/s2_usb3_ctl" "$SCRIPT_DIR/s2_sdr_daemon" "$SCRIPT_DIR/s2_rf_switch.sh"; do
    if [ ! -f "$req" ]; then
        echo "ERROR: Missing $req (compile SDR binaries first)" >&2
        exit 1
    fi
done

echo "[2/4] Deploying standalone SDR engine + volatile RF switcher to /data/local/tmp/odji/..."
adb_sh "mkdir -p /data/local/tmp/odji/mods /data/local/tmp/odji/themes"
$ADB push "$SCRIPT_DIR/s2_usb3_ctl" /data/local/tmp/s2_usb3_ctl >/dev/null
$ADB push "$SCRIPT_DIR/s2_sdr_daemon" /data/local/tmp/s2_sdr_daemon >/dev/null
$ADB push "$SCRIPT_DIR/s2_rf_switch.sh" /data/local/tmp/odji/s2_rf_switch.sh >/dev/null
$ADB push "$SCRIPT_DIR/s2_ap_hook_g3.bin" /data/local/tmp/odji/s2_ap_hook_g3.bin >/dev/null
$ADB push "$SCRIPT_DIR/s2_ap_hook.bin" /data/local/tmp/odji/s2_ap_hook.bin >/dev/null
adb_sh "chmod +x /data/local/tmp/s2_usb3_ctl /data/local/tmp/s2_sdr_daemon /data/local/tmp/odji/s2_rf_switch.sh"

echo "[3/4] Deploying ODJI UI mods to /data/local/tmp/odji/ (zero /vendor writes)..."
if [ -f "$REPO_ROOT/mods/build/libodji_loader.so" ]; then
    $ADB push "$REPO_ROOT/mods/build/libodji_loader.so" /data/local/tmp/odji/libodji_loader.so >/dev/null
fi
for mod in mod_display_hook.so mod_input_guard.so mod_switch_aircraft.so mod_analog_menu.so mod_sdr_view.so; do
    if [ -f "$REPO_ROOT/mods/build/$mod" ]; then
        $ADB push "$REPO_ROOT/mods/build/$mod" "/data/local/tmp/odji/mods/$mod" >/dev/null
    else
        echo "  note: $mod not built yet (skipping)"
    fi
done
# mod_menu_inject.so uses N3 fw 01.00.0900 libew_gls offsets; only deploy on e3t_zv300
if [ "$PROD" = "e3t_zv300" ] && [ -f "$REPO_ROOT/mods/build/mod_menu_inject.so" ]; then
    $ADB push "$REPO_ROOT/mods/build/mod_menu_inject.so" /data/local/tmp/odji/mods/mod_menu_inject.so >/dev/null
    adb_sh "touch /data/local/tmp/odji/menu-inject-on"
else
    adb_sh "rm -f /data/local/tmp/odji/mods/mod_menu_inject.so /data/local/tmp/odji/menu-inject-on"
fi
if [ -d "$REPO_ROOT/mods/mods/analog-menu/themes" ]; then
    for t in "$REPO_ROOT/mods/mods/analog-menu/themes/"*; do
        [ -e "$t" ] && $ADB push "$t" "/data/local/tmp/odji/themes/" >/dev/null
    done
fi

echo "[4/4] Starting standalone s2_sdr_daemon (and volatile UI overlay if enabled)..."
adb_sh '
    pkill -x s2_sdr_daemon 2>/dev/null || killall s2_sdr_daemon 2>/dev/null || true
    rm -f /data/local/tmp/odji/DISABLED /tmp/odji-rf-popup.txt
    sleep 0.2
    nohup /data/local/tmp/s2_sdr_daemon --daemon >/data/local/tmp/odji/sdr-daemon.log 2>&1 </dev/null &
    sleep 0.8
    cat /data/local/tmp/odji/sdr-daemon.log
'

if [ "$WITH_UI" -eq 1 ]; then
    echo "      Launching volatile dji_glasses with Analog Source overlay + setup/revert popup..."
    adb_sh '
        setprop dji.glasses_service 0
        sleep 0.6
        pkill -x dji_glasses 2>/dev/null || true
        sleep 0.4
        LD_PRELOAD=/data/local/tmp/odji/mods/mod_display_hook.so:/data/local/tmp/odji/libodji_loader.so \
        ODJI_MODS_DIR=/data/local/tmp/odji/mods \
        ODJI_STATE_DIR=/data/local/tmp/odji \
        nohup /system/bin/dji_glasses -g -f >/data/local/tmp/odji/ui.log 2>&1 </dev/null &
        sleep 2
        ps -A | grep "[d]ji_glasses" || true
        tail -n 12 /data/local/tmp/odji/loader.log 2>/dev/null || true
    '
fi

cat <<'EOF'

=== ODJI Standalone Analog Source Ready (100% Volatile RAM-Only) ===
Controls directly on the goggles (no PC needed):
  - Status -> Switch Aircraft -> "Analog FPV"
      Native DJI Switch Aircraft entry! Loads volatile Analog RX image with
      "SETTING UP ANALOG RF..." popup and opens live full-screen Analog FPV.
      Selecting any DJI aircraft reverts automatically to stock DJI O4!
  - Hold Stick UP (~0.7 s)
      Opens the Analog Menu directly (matching Stick DOWN = DJI Quick Menu):
        UP / DOWN        : Move row (natural direction!)
        LEFT / RIGHT     : Change Band / Channel / Freq / 4:3-16:9 / Antenna directly
        OK (Press Stick) : Toggle DIGITAL <-> ANALOG / Auto Search / Back to Digital
        UP past top row  : Switch Tabs / Blades with LEFT / RIGHT
        BACK             : Close menu (stock DJI UI input is fully muted while open!)
  - Short-press BACK in live Analog view
      Cancels Analog source -> shows "REVERTING TO STOCK DIGITAL RF..." popup,
      hardware-resets Sparrow2 RAM, and restores stock DJI O4 digital RF.
  - Rebooting the goggles
      Automatically wipes everything & boots 100% stock DJI O4.
EOF
