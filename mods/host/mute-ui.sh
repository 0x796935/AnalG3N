#!/system/bin/sh
# mute-ui.sh — persistent PWM-buzzer mute for the DJI Goggles N3 (fw 0900).
#
# Starts the goggles UI with the buzzer interposer in LD_PRELOAD so the
# button/menu beep never reaches the PWM buzzer. Called from
# /data/dji/boot-adb.sh (uid 0, u:r:dji_services:s0) after the sys_perf hook
# fires (~2-8 min after boot). Keeping the UI in the same SELinux domain as
# the stock UI matters: a UI started from the adb `su` domain loses DCS/O4
# (see analysis/n3-domain-preserving-injection-2026-12-03.md §1).
#
# Idempotent and self-healing: called on every boot-adb fire; it only
# switches when the mute UI is not already running, re-stops the stock UI if
# init restarted it, and restarts the mute UI if it died.
#
# No /system writes, no flashing, no partition writes.
# Kill switch:   touch /data/dji/mute_ui_off
# Log:           /data/local/tmp/odji/mute-ui.log
#
# License: MIT (original code).

STATEDIR=/data/local/tmp/odji
LOG="$STATEDIR/mute-ui.log"
GLASSES=/system/bin/dji_glasses
PRELOAD=/vendor/n3mods.so:/vendor/buzzer_mute.so:/vendor/resource_redirect.so
REDIRECT_CONF=/vendor/redirect.conf
REDIRECT_LOG="$STATEDIR/resource-redirect.log"
LOCK=/data/dji/mute_ui.lock

mkdir -p "$STATEDIR" 2>/dev/null
chmod 0777 "$STATEDIR" 2>/dev/null

log() { echo "$(date) mute-ui: $*" >> "$LOG"; }

[ -f /data/dji/mute_ui_off ] && { log "disabled by /data/dji/mute_ui_off"; exit 0; }

# One instance at a time: boot-adb can fire several times in a row.
if [ -d "$LOCK" ]; then
    lpid=$(cat "$LOCK/pid" 2>/dev/null)
    if [ -n "$lpid" ] && kill -0 "$lpid" 2>/dev/null; then exit 0; fi
    rm -rf "$LOCK" 2>/dev/null
fi
mkdir "$LOCK" 2>/dev/null || exit 0
echo $$ > "$LOCK/pid"
trap 'rm -rf "$LOCK"' EXIT

BOOTID=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
MARK="/data/dji/mute_ui_${BOOTID}"
pid=$(pidof dji_glasses 2>/dev/null)

# Already our UI this boot? Only re-check that init did not bring stock back.
if [ -f "$MARK" ] && [ -n "$pid" ]; then
    if [ "$(getprop init.svc.dji_glasses)" = "running" ]; then
        log "stock service restarted next to our UI (pid=$pid); stopping it again"
        setprop dji.glasses_service 0
    fi
    exit 0
fi

# Preflight: never stop the stock UI unless every preload exists.
for f in /vendor/n3mods.so /vendor/buzzer_mute.so \
         /vendor/resource_redirect.so /vendor/redirect.conf \
         /data/local/tmp/n3mods.list; do
    if [ ! -f "$f" ]; then
        log "missing $f; aborting (stock UI untouched)"
        exit 1
    fi
done
grep -q "menu_inject3.so" /data/local/tmp/n3mods.list 2>/dev/null || {
    log "n3mods.list lacks menu_inject3.so; aborting"; exit 1; }
if [ ! -x "$GLASSES" ]; then
    log "missing $GLASSES; aborting"
    exit 1
fi

log "switching to mute UI (svc=$(getprop init.svc.dji_glasses) pid=${pid:-none})"

# 1) Stop the stock UI through init (the service is `disabled` and
#    property-driven; killing it would make init restart it).
setprop dji.glasses_service 0
i=0
while [ "$i" -lt 20 ]; do
    [ "$(getprop init.svc.dji_glasses)" != "running" ] && break
    sleep 1
    i=$((i + 1))
done
if [ "$(getprop dji.glasses_service)" != "0" ]; then
    log "setprop dji.glasses_service 0 DENIED (value=$(getprop dji.glasses_service)); aborting, stock UI left running"
    exit 1
fi
killall -9 dji_glasses 2>/dev/null
sleep 1

# 2) Start the UI with the mute + pass-through display hooks. Overlay off:
#    overlay-on + input-guard would freeze the stock UI's input.
rm -f "$STATEDIR/overlay-on" "$STATEDIR/overlay-exit"
rm -f "$STATEDIR/buzzer-mute.log" "$STATEDIR/buzzer-mute.state"
rm -f "$STATEDIR/display-hook.log" "$STATEDIR/display-hook.state"
rm -f "$STATEDIR/overlay-panel.log" "$STATEDIR/overlay-health"

log "starting $GLASSES (n3mods loader + buzzer_mute + resource_redirect)"
setsid /system/bin/sh -c "exec env ODJI_STATE_DIR=$STATEDIR \
  ODJI_BUZZER_AUTOSTART=1 \
  ODJI_REDIRECT_CONF=$REDIRECT_CONF ODJI_REDIRECT_LOG=$REDIRECT_LOG \
  LD_PRELOAD=$PRELOAD \
  $GLASSES -g -f" >> /data/local/tmp/dji_glasses.log 2>&1 </dev/null &

sleep 5
pid=$(pidof dji_glasses 2>/dev/null)
if [ -z "$pid" ]; then
    sleep 5
    pid=$(pidof dji_glasses 2>/dev/null)
fi
if [ -z "$pid" ]; then
    log "manual UI did not start; restoring stock UI"
    setprop dji.glasses_service 1
    exit 1
fi
log "manual UI pid=$pid"

# 3) Confirm the buzzer hook came up before marking this boot done.
i=0
while [ "$i" -lt 20 ]; do
    grep -qE "inline hooks installed|hook mode:" "$STATEDIR/buzzer-mute.log" 2>/dev/null && break
    sleep 1
    i=$((i + 1))
done
if grep -qE "inline hooks installed|hook mode:" "$STATEDIR/buzzer-mute.log" 2>/dev/null; then
    log "buzzer: $(grep -E 'inline hooks installed|hook mode:' "$STATEDIR/buzzer-mute.log" | tail -n 1)"
else
    log "WARNING: buzzer hook not confirmed; see $STATEDIR/buzzer-mute.log"
fi

touch "$MARK"
log "done (bootid=$BOOTID pid=$pid)"
exit 0
