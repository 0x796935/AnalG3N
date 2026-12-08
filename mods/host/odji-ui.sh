#!/system/bin/sh
# odji-ui.sh — start dji_glasses with the odji loader in the CORRECT SELinux
# domain (u:r:dji_services:s0). Run via `sh /data/dji/odji-ui.sh` from the
# blackbox RCE (session test) or from /data/dji/boot-adb.sh (persistent).
# A UI launched from the adb `su` domain loses DCS/O4 (see
# analysis/n3-domain-preserving-injection-2026-12-03.md §1).
#
# Preflight: never touch the stock UI unless every preload file exists.
# Kill switch: touch /data/dji/odji_off   (loader kill switch: /data/local/tmp/odji/DISABLED)
# Log:         /data/local/tmp/odji/odji-ui.log   (loader: loader.log in same dir)
# No /system writes, no flashing, no partition writes. MIT, original code.
STATEDIR=/data/local/tmp/odji
LOG=$STATEDIR/odji-ui.log
PRELOAD=/vendor/libodji_loader.so
MOD=/vendor/mod_sdr-status.so

[ -f /data/dji/odji_off ] && { echo "$(date) odji-ui: disabled by /data/dji/odji_off" >> "$LOG" 2>/dev/null; exit 0; }
mkdir -p "$STATEDIR" 2>/dev/null
echo "$(date) odji-ui: start uptime=$(cut -d. -f1 /proc/uptime 2>/dev/null)" >> "$LOG"

for f in "$PRELOAD" "$MOD"; do
    if [ ! -f "$f" ]; then
        echo "$(date) odji-ui: missing $f; stock UI untouched" >> "$LOG"
        exit 1
    fi
done

pid=$(pidof dji_glasses 2>/dev/null)
if [ -n "$pid" ]; then
    echo "$(date) odji-ui: stopping UI pid=$pid" >> "$LOG"
    setprop dji.glasses_service 0
    kill "$pid" 2>/dev/null
    sleep 1
fi

ODJI_MODS_DIR=/vendor LD_PRELOAD="$PRELOAD" setsid /system/bin/dji_glasses -g -f >> "$LOG" 2>&1 < /dev/null &
sleep 2
echo "$(date) odji-ui: launched pid=$(pidof dji_glasses 2>/dev/null) svc=$(getprop init.svc.dji_glasses 2>/dev/null)" >> "$LOG"
