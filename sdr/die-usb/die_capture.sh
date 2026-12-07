#!/system/bin/sh
# goggles-side bounded live capture for the Sparrow2 die bulk interfaces.
#
#   die_capture.sh <node> <seconds> <if:ep> [<if:ep> ...]
#
# Loops `die_probe read` once per second per if:ep pair, appending each
# interface's stream to /data/local/tmp/diecap_<if>_<ep>.bin with a .log
# sidecar. Exits by itself after <seconds> — no timeout(1) dependency.
# Read-only: die_probe never writes to the die unless SEND-gated.
node=$1
secs=$2
shift 2
[ -n "$node" ] && [ -n "$secs" ] || { echo "usage: die_capture.sh <node> <secs> <if:ep>..." >&2; exit 1; }

i=0
while [ "$i" -lt "$secs" ]; do
    for pair in "$@"; do
        if=${pair%%:*}
        ep=${pair##*:}
        /data/local/tmp/die_probe "$node" read "$if" "$ep" 65536 300 \
            "/data/local/tmp/diecap_${if}_${ep}.bin" \
            >>"/data/local/tmp/diecap_${if}_${ep}.log" 2>&1
    done
    i=$((i+1))
    sleep 1
done
echo "die_capture done: $secs s over: $*" >&2
