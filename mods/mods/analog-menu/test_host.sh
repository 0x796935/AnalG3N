#!/bin/sh
# Host test for the analog-menu pure logic (x86-64, no device).
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_analog_menu_test"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT" test_analog_menu.c
"$OUT"
