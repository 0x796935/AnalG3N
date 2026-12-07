#!/usr/bin/env bash
# n3_auto_root.sh — Automatic host-side root ADB trigger for Goggles N3 (fw 01.00.0900).
#
# Background: The sys_perf hook chain in /blackbox/system/sys_perf does not survive
# cold reboots on its own because sys_perf_monitor rotates and clears the active
# directory at startup. When the goggles enumerate on USB without ADB, this script
# brings up the RNDIS route and triggers the blackbox RCE + /data/dji/boot-adb.sh.
#
# Run loop: polls every 4-8 seconds (can be wrapped in a systemd user service).
# Requires CAP_NET_ADMIN / passwordless sudo for `ip` to configure the RNDIS route.
#
# Safety: Only toggles USB composition via the goggles' own /data/dji/boot-adb.sh
# script; never flashes or writes partitions.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
PY="${PYTHON:-python3}"
RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp}/opendji"
LOG="$RUNTIME_DIR/n3-auto-root.log"
STAMP="$RUNTIME_DIR/n3-auto-root.last"
mkdir -p "$RUNTIME_DIR"

log() { echo "$(date '+%F %T') $*" | tee -a "$LOG"; }

rndis_route() {
    local iface
    iface=$(python3 - <<'PY'
from pathlib import Path
for n in Path("/sys/class/net").iterdir():
    try:
        dev = (n / "device").resolve()
        if (dev / "driver").resolve().name == "rndis_host" and (dev.parent / "idVendor").is_file():
            if (dev.parent / "idVendor").read_text().strip().lower() == "2ca3":
                prod = (dev.parent / "product").read_text().strip() if (dev.parent / "product").is_file() else ""
                if prod.startswith(("Goggles3", "O4", "ZV902", "ZA530")):
                    continue
                print(n.name); break
    except Exception:
        pass
PY
)
    [ -n "$iface" ] || return 1
    sudo -n sh -c \
        "ip -4 addr add 192.168.60.1/32 dev $iface noprefixroute 2>/dev/null; \
         ip -4 route add 192.168.60.2/32 dev $iface scope link src 192.168.60.1 2>/dev/null; true" \
        >/dev/null 2>&1 || return 1
    ping -c1 -W2 192.168.60.2 >/dev/null 2>&1
}

N3_SERIAL="${N3_ADB_SERIAL:-}"
[ -n "$N3_SERIAL" ] || { echo "Set N3_ADB_SERIAL (your N3 ADB device ID)" >&2; exit 1; }

adb_up() {
    # Match only the target goggles (ignore unrelated network ADB devices on LAN)
    adb devices 2>/dev/null | awk -v s="$N3_SERIAL" '$1 == s && $2 == "device" {found=1} END {exit !found}'
}

n3_usb_present() {
    # Read sysfs only (no libusb open) and ignore Goggles 3 / O4 Air Unit on 2ca3:0020.
    local d vid pid prod ser
    for d in /sys/bus/usb/devices/*; do
        [ -f "$d/idVendor" ] && [ -f "$d/idProduct" ] || continue
        vid=$(tr 'A-Z' 'a-z' < "$d/idVendor" 2>/dev/null)
        pid=$(tr 'A-Z' 'a-z' < "$d/idProduct" 2>/dev/null)
        [ "$vid" = "2ca3" ] && [ "$pid" = "0020" ] || continue
        prod=$(cat "$d/product" 2>/dev/null || true)
        ser=$(cat "$d/serial" 2>/dev/null || true)
        case "$prod" in
            Goggles3*|*ZV902*|O4*|*ZA530*) continue ;;
        esac
        if [ "$ser" = "$N3_SERIAL" ]; then
            return 0
        fi
        case "$prod" in
            *N3*|*ZV300*|*zv300*) return 0 ;;
        esac
    done
    return 1
}

while true; do
    if ! n3_usb_present; then
        sleep 4
        continue
    fi
    if adb_up; then
        sleep 8
        continue
    fi
    # Rate-limit attempts: at least 25 s between triggers
    if [ -f "$STAMP" ] && [ $(( $(date +%s) - $(stat -c %Y "$STAMP") )) -lt 25 ]; then
        sleep 5
        continue
    fi
    touch "$STAMP"
    log "N3 without ADB — running RCE chain"
    rndis_route || { log "RNDIS unreachable, waiting"; sleep 5; continue; }
    "$PY" "$REPO_ROOT/tools/duml/exp_blackbox_rce.py" --probe --send --yes >/dev/null 2>&1
    "$PY" "$REPO_ROOT/tools/duml/exp_blackbox_rce.py" --cmd \
        "foo;sh /data/dji/boot-adb.sh" --send --yes >/dev/null 2>&1
    sleep 8
    if adb_up; then
        log "ADB up: $(adb devices | grep "$N3_SERIAL" | head -1)"
    else
        log "ADB still down — will retry"
    fi
    sleep 4
done
