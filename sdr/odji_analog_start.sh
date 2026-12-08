#!/usr/bin/env bash
# odji_analog_start.sh — One-command launcher for N3 internal Sparrow2 SDR + ODJI Analog UI
#
# Brings up the volatile Sparrow2 AP hook (5470.5-5969.5 MHz Band 4 expansion,
# receive-only), deploys s2_sdr_daemon + ODJI UI mods (menu-inject, display-hook,
# analog-menu, sdr-view) to /data/local/tmp/odji/ (zero /vendor writes), and
# starts the live SDR <-> UI bridge daemon.
#
# Usage:
#   ./sdr/odji_analog_start.sh                  # Full bringup + deploy + start daemon
#   ./sdr/odji_analog_start.sh --skip-bringup   # Deploy + start daemon (Sparrow2 already live)
#   ./sdr/odji_analog_start.sh --status         # Show live Sparrow2 + daemon + UI status
#   ./sdr/odji_analog_start.sh --stop           # Stop daemon and restore stock DIGITAL 2ca3:1020
#
# Optional env:
#   ADB="adb -t <id>"   Select specific ADB transport
#   SKIP_SCAN=1         Do not run initial 47-channel scan on start
#   ODJI_ROUTE=host16   host16 | host8 | ap8 | raw
#   ODJI_ANT=auto       auto | ant2 | ant3 | rx0 | rx1 | mimo | div
#   ODJI_TARGET=n3      n3 | g3 (auto-detected from ro.product.device if unset)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
ADB="${ADB:-adb}"
MODE="start"
SKIP_BRINGUP=0

for arg in "$@"; do
    case "$arg" in
        --skip-bringup) SKIP_BRINGUP=1 ;;
        --status)       MODE="status" ;;
        --stop)         MODE="stop" ;;
        -h|--help)
            sed -n '2,18p' "$0"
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
    echo "=== Sparrow2 USB3 & AP Hook ==="
    adb_sh 'for d in /sys/bus/usb/devices/*/idVendor; do
        dir="$(dirname "$d")"
        v="$(cat "$d" 2>/dev/null || true)"
        p="$(cat "$dir/idProduct" 2>/dev/null || true)"
        s="$(cat "$dir/speed" 2>/dev/null || true)"
        case "$v:$p" in
            2ca3:*|18d1:d00d) echo "$(basename "$dir"): $v:$p speed=${s}M" ;;
        esac
    done'
    echo "=== s2_sdr_daemon ==="
    adb_sh "ps -A 2>/dev/null | grep '[s]2_sdr_daemon' || echo 'daemon not running'"
    echo "=== /data/local/tmp/odji/analog.status ==="
    adb_sh "cat /data/local/tmp/odji/analog.status 2>/dev/null || echo '(missing)'"
    echo "=== Deployed ODJI mods ==="
    adb_sh "ls -la /data/local/tmp/odji/mods 2>/dev/null || echo '(missing)'"
    exit 0
fi

if [ "$MODE" = "stop" ]; then
    echo "[1/3] Stopping s2_sdr_daemon and removing UI flags..."
    adb_sh "pkill -x s2_sdr_daemon 2>/dev/null || killall s2_sdr_daemon 2>/dev/null || true; rm -f /data/local/tmp/odji/analog-on /data/local/tmp/odji/sdr-canvas.bin"
    echo "[2/3] Resetting Sparrow2 to stock firmware (2ca3:1020)..."
    adb_sh '
        setprop dji.sdrs_agent_service 0
        echo 0 > /sys/class/gpio/gpio0/value 2>/dev/null || true
        sleep 0.3
        echo 1 > /sys/class/gpio/gpio0/value 2>/dev/null || true
        sleep 1
        setprop dji.sdrs_agent_service 1
        for i in 1 2 3 4 5 6 7 8; do
            for d in /sys/bus/usb/devices/*/idVendor; do
                dir="$(dirname "$d")"
                v="$(cat "$d" 2>/dev/null || true)"
                p="$(cat "$dir/idProduct" 2>/dev/null || true)"
                if [ "$v:$p" = "2ca3:1020" ]; then
                    echo "USB: $(basename "$dir") $v:$p speed=$(cat "$dir/speed" 2>/dev/null)M"
                    exit 0
                fi
            done
            sleep 1
        done
        echo "USB: still waiting for 2ca3:1020"
    '
    echo "[3/3] Done. N3 restored to stock Sparrow2 (zero persistent changes)."
    exit 0
fi

# --- MODE: start ---
echo "[1/5] Checking local builds..."
if [ ! -f "$SCRIPT_DIR/s2_ap_hook.bin" ] || [ ! -f "$SCRIPT_DIR/s2_ap_hook_g3.bin" ] || [ ! -f "$SCRIPT_DIR/s2_sdr_daemon" ]; then
    sh "$SCRIPT_DIR/build.sh"
fi
if [ ! -f "$REPO_ROOT/mods/build/mod_sdr_view.so" ]; then
    (cd "$REPO_ROOT/mods/mods/sdr-view" && ./build.sh)
fi

if [ "$SKIP_BRINGUP" -eq 0 ]; then
    echo "[2/5] Bringing up volatile Sparrow2 AP hook + Band 4 (5470.5-5969.5 MHz)..."
    python3 "$SCRIPT_DIR/s2_ap_bringup.py"
else
    echo "[2/5] Skipping Sparrow2 bringup (--skip-bringup); verifying hook..."
    adb_sh "/data/local/tmp/s2_usb3_ctl ping"
fi

echo "[3/5] Deploying s2_usb3_ctl + s2_sdr_daemon..."
$ADB push "$SCRIPT_DIR/s2_usb3_ctl" /data/local/tmp/s2_usb3_ctl >/dev/null
$ADB push "$SCRIPT_DIR/s2_sdr_daemon" /data/local/tmp/s2_sdr_daemon >/dev/null
adb_sh "chmod +x /data/local/tmp/s2_usb3_ctl /data/local/tmp/s2_sdr_daemon && mkdir -p /data/local/tmp/odji/mods /data/local/tmp/odji/themes"

echo "[4/5] Deploying ODJI UI mods to /data/local/tmp/odji/ (zero /vendor writes)..."
for f in libodji_loader.so; do
    if [ -f "$REPO_ROOT/mods/build/$f" ]; then
        $ADB push "$REPO_ROOT/mods/build/$f" "/data/local/tmp/odji/$f" >/dev/null
    fi
done
for mod in mod_display_hook.so mod_menu_inject.so mod_analog_menu.so mod_sdr_view.so \
           mod_sounds.so mod_background.so mod_input_guard.so; do
    if [ -f "$REPO_ROOT/mods/build/$mod" ]; then
        $ADB push "$REPO_ROOT/mods/build/$mod" "/data/local/tmp/odji/mods/$mod" >/dev/null
    else
        echo "  note: $mod not built yet (skipping)"
    fi
done
if [ -d "$REPO_ROOT/mods/mods/analog-menu/themes" ]; then
    for t in "$REPO_ROOT/mods/mods/analog-menu/themes/"*.theme; do
        [ -f "$t" ] && $ADB push "$t" "/data/local/tmp/odji/themes/$(basename "$t")" >/dev/null
    done
fi
# Enable native "ODJI" sidebar entry in mod_menu_inject.so
adb_sh "touch /data/local/tmp/odji/menu-inject-on"

echo "[5/5] Starting s2_sdr_daemon..."
TARGET="${ODJI_TARGET:-}"
if [ -z "$TARGET" ]; then
    if adb_sh 'getprop ro.product.device 2>/dev/null' | grep -qi 'zv902'; then
        TARGET=g3
    else
        TARGET=n3
    fi
fi
ROUTE="${ODJI_ROUTE:-host16}"
ANT="${ODJI_ANT:-auto}"
echo "       target=$TARGET route=$ROUTE antenna=$ANT"
adb_sh 'pkill -x s2_sdr_daemon 2>/dev/null || killall s2_sdr_daemon 2>/dev/null || true; sleep 0.2'
adb_sh "nohup /data/local/tmp/s2_sdr_daemon --daemon --route $ROUTE --ant $ANT --target $TARGET >/data/local/tmp/odji/sdr-daemon.log 2>&1 </dev/null &"
adb_sh 'sleep 1; cat /data/local/tmp/odji/sdr-daemon.log'

if [ "${SKIP_SCAN:-0}" -eq 0 ]; then
    echo "Triggering initial 47-channel 5.8 GHz hardware scan..."
    adb_sh 'echo "search common" >> /data/local/tmp/odji/analog.cmd'
    sleep 8
    adb_sh 'grep -E "^(scan_mask|temp_c|die|air_)" /data/local/tmp/odji/analog.status || true'
fi

UI_PRELOAD="/data/local/tmp/odji/libodji_loader.so"
for mod in mod_display_hook.so mod_sounds.so mod_background.so mod_input_guard.so; do
    [ -f "$REPO_ROOT/mods/build/$mod" ] && \
        UI_PRELOAD="$UI_PRELOAD:/data/local/tmp/odji/mods/$mod"
done

cat <<EOF

=== ODJI Internal Sparrow2 SDR Ready ===
Active IPC files on N3 (/data/local/tmp/odji/):
  menu.cmd        Write "analog" (from ODJI sidebar) or "close"
  analog.cmd      Append "set-mode analog band R ch 1 freq 5658", "set-mode digital",
                  "search common", "search all", "capture"
  analog.status   Live telemetry + 88-bit hardware scan_mask
  scan-results.txt Full channel RMS/dBm table
  sdr-canvas.bin  Live 640x360 ARGB FFT + waterfall + FM discriminator canvas

To load the UI mods inside dji_glasses (requires dji_services context, see
findings/mods-and-ui/display-compositor-and-ui.md):
  LD_PRELOAD=$UI_PRELOAD \
  ODJI_MODS_DIR=/data/local/tmp/odji/mods \
    setsid /system/bin/dji_glasses -g -f >/data/local/tmp/odji/ui.log 2>&1 &

Controls once UI is loaded:
  - Click "ODJI" in stock left sidebar (or hold BACK >1.2 s) -> opens Analog menu
  - Inside Analog menu: switch DIGITAL <-> ANALOG (<100 ms), BAND/CH, SEARCH, CAPTURE
  - Close menu while in ANALOG mode -> mod_sdr_view.so renders live RF spectrum/waterfall
  - Restore stock firmware anytime: ./sdr/odji_analog_start.sh --stop
EOF
