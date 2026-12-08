#!/bin/sh
# Host test for the pc-display AU parser (x86-64, no device).
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_pc_display_test"
gcc -O2 -Wall -Wextra -I../.. -DODJI_PC_DISPLAY_TEST \
    -o "$OUT" test_pc_display.c pc_display.c
"$OUT"
