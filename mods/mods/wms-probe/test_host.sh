#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_wms_probe_test"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT" test_wms_probe.c
"$OUT"
