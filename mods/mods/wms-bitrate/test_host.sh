#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_wms_bitrate_test"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT" test_wms_bitrate.c
"$OUT"
