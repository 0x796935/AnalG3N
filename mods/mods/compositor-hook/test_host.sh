#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_compositor_hook_test"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT" test_compositor_hook.c
"$OUT"
