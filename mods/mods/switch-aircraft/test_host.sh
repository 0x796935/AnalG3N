#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_switch_aircraft_test"
gcc -O2 -Wall -Wextra -Wno-unused-function -o "$OUT" test_switch_aircraft.c
"$OUT"
