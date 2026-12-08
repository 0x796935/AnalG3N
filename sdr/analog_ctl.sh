#!/usr/bin/env bash
# analog_ctl.sh — small host-side toggle for the live analog daemon.
#
#   ./sdr/analog_ctl.sh route host16|host8|ap8|raw
#   ./sdr/analog_ctl.sh antenna auto|ant2|ant3|rx0|rx1|mimo|div|mimo01
#   ./sdr/analog_ctl.sh scan
#   ./sdr/analog_ctl.sh mode analog [MHz] | mode digital
#   ./sdr/analog_ctl.sh status
#   ./sdr/analog_ctl.sh matrix [analog_matrix.sh args...]
#
# Writes only /data/local/tmp/odji/analog.cmd and reads analog.status.

set -euo pipefail
ADB="${ADB:-adb}"
DIR="/data/local/tmp/odji"

usage() {
    sed -n '2,12p' "$0"
    exit 2
}

send() {
    printf '%s\n' "$1" | $ADB shell "cat >> $DIR/analog.cmd"
}

cmd="${1:-}"
[ -n "$cmd" ] || usage
shift || true

case "$cmd" in
    route)
        [ $# -ge 1 ] || usage
        send "set-route $1"
        echo "route -> $1"
        ;;
    antenna|ant)
        [ $# -ge 1 ] || usage
        send "set-antenna $1"
        echo "antenna -> $1"
        ;;
    scan)
        send "ant-scan"
        echo "antenna scan queued"
        ;;
    mode)
        case "${1:-}" in
            analog)
                freq="${2:-5805}"
                send "set-mode analog band A ch 4 freq $freq"
                echo "mode -> analog $freq MHz"
                ;;
            digital)
                send "set-mode digital"
                echo "mode -> digital"
                ;;
            *) usage ;;
        esac
        ;;
    status)
        $ADB shell "cat $DIR/analog.status 2>/dev/null" || true
        ;;
    matrix)
        exec "$(dirname "$0")/analog_matrix.sh" "$@"
        ;;
    *)
        usage
        ;;
esac
