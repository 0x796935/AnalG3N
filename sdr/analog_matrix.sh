#!/usr/bin/env bash
# analog_matrix.sh — run the route x antenna matrix against a live daemon.
#
# Prerequisites: the Sparrow2 hook is up and `s2_sdr_daemon --daemon` is
# running (see odji_analog_start.sh).  This script only writes analog.cmd and
# reads analog.status; it does not touch the hook or stock firmware.
#
# Usage:
#   ./sdr/analog_matrix.sh                 # N3, 5805 MHz, 4 s per cell
#   ODJI_TARGET=g3 ./sdr/analog_matrix.sh  # G3, includes RX0/RX1/MIMO01/COMBINE
#   ODJI_FREQ=5658 ODJI_SECS=6 ./sdr/analog_matrix.sh
#
# Output: CSV (default /tmp/odji-analog-matrix.csv) + a printed table.

set -euo pipefail

ADB="${ADB:-adb}"
TARGET="${ODJI_TARGET:-n3}"
FREQ="${ODJI_FREQ:-5805}"
SECS="${ODJI_SECS:-4}"
TRIES="${ODJI_MATCH_TRIES:-20}"
OUT="${ODJI_MATRIX_OUT:-/tmp/odji-analog-matrix.csv}"
DIR="/data/local/tmp/odji"

# AP8 last: it is the most CPU/AXI-sensitive route and can reset the AP.
ROUTES="${ODJI_ROUTES:-host16 host16raw host8 raw}"
ANTS="auto ant2 ant3 rx0 rx1 mimo div mimo01 combine"
if [ "$TARGET" != "g3" ]; then
    ANTS="auto ant2 ant3 mimo div combine"
fi

case "$FREQ" in *[!0-9]*) echo "ERROR: ODJI_FREQ must be numeric MHz" >&2; exit 2;; esac
case "$SECS" in *[!0-9]*) echo "ERROR: ODJI_SECS must be numeric seconds" >&2; exit 2;; esac
case "$TRIES" in *[!0-9]*) echo "ERROR: ODJI_MATCH_TRIES must be numeric" >&2; exit 2;; esac

adb_sh() { $ADB shell "$@"; }

if ! adb_sh "ps -A 2>/dev/null | grep -q '[s]2_sdr_daemon'"; then
    echo "ERROR: s2_sdr_daemon is not running; start ./sdr/odji_analog_start.sh first" >&2
    exit 1
fi

echo "route,antenna,route_status,ant_mode,ant_mask,ant_word,signal_db,frames,hsync,cvbs,ant_scan,match" > "$OUT"

field() {
    # field <status-text> <key>
    printf '%s\n' "$1" | sed -n "s/^$2=//p" | head -1
}

read_status() {
    adb_sh "cat $DIR/analog.status 2>/dev/null" || true
}

# Enter analog mode once, then only switch route/antenna per cell.
adb_sh "printf '%s\n' 'set-mode analog band A ch 4 freq $FREQ' >> $DIR/analog.cmd"
sleep 1

for r in $ROUTES; do
    for a in $ANTS; do
        adb_sh "printf '%s\n' 'set-route $r' 'set-antenna $a' >> $DIR/analog.cmd"
        st=""
        rs=""
        am=""
        # Wait until the daemon reports the requested route/antenna (or 10 s).
        for _ in $(seq 1 "$TRIES"); do
            sleep 0.5
            st="$(read_status)"
            rs="$(field "$st" route)"
            am="$(field "$st" ant_mode)"
            [ "$rs" = "$r" ] && [ "$am" = "$a" ] && break
        done
        sleep "$SECS"
        st="$(read_status)"
        rs="$(field "$st" route)"
        am="$(field "$st" ant_mode)"
        mask="$(field "$st" ant_mask)"
        word="$(field "$st" ant_word)"
        db="$(field "$st" signal_db)"
        fr="$(field "$st" frames)"
        hs="$(field "$st" hsync)"
        cv="$(field "$st" cvbs)"
        scan="$(field "$st" ant_scan)"
        match="yes"
        if [ "$rs" != "$r" ] || [ "$am" != "$a" ]; then
            match="no"
        fi
        echo "$r,$a,$rs,$am,$mask,$word,$db,$fr,$hs,$cv,$scan,$match" >> "$OUT"
        echo "$r/$a -> dbm=$db frames=$fr hsync=$hs cvbs=$cv route=$rs ant=$am mask=$mask match=$match"
    done
done

echo "wrote $OUT"
if command -v column >/dev/null 2>&1; then
    column -s, -t "$OUT"
else
    cat "$OUT"
fi
