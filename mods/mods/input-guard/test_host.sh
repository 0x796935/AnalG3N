#!/bin/sh
# Host test for the input-guard pure logic (x86-64, no device).
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_input_guard_test"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT" test_input_guard.c
"$OUT"
