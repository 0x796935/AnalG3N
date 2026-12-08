#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_duss_probe_test"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT" test_duss_probe.c
"$OUT"
