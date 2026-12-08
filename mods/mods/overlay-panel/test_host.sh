#!/bin/sh
# Host test for the overlay-panel pure logic (x86-64, no device).
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_overlay_panel_test"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT" test_overlay_panel.c
"$OUT"

# Round-trip: the Python config writer must produce what the C parser reads.
CONF="${TMPDIR:-/tmp}/odji_overlay_roundtrip.conf"
python3 ../../host/overlay_config.py --self-test
python3 ../../host/overlay_config.py --x 120 --y 140 --w 640 --h 280 \
    --mode BENCH-3 --bitrate 24000 --out "$CONF" --quiet
GOT="$("$OUT" --parse "$CONF")"
EXP="x=120 y=140 w=640 h=280 mode=BENCH-3 bitrate=24000"
if [ "$GOT" != "$EXP" ]; then
    echo "round-trip mismatch: got [$GOT] want [$EXP]" >&2
    exit 1
fi
echo "overlay_config round-trip: OK ($GOT)"
