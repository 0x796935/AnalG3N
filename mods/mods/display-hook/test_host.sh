#!/bin/sh
# Host test for the display-hook pass-through logic (x86-64, no device).
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_display_hook_test"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT" test_display_hook.c
"$OUT"
