#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_capture_test"
gcc -O2 -Wall -Wextra -DODJI_CAPTURE_TEST -I../.. -o "$OUT" \
    test_capture.c capture.c
"$OUT"
