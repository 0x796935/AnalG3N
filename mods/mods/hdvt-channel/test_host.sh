#!/bin/sh
# Host test for mod_hdvt_channel (x86-64, no device).
set -eu

cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_hdvt_channel_test"
gcc -O2 -Wall -Wextra -I../.. -DODJI_HDVT_TEST -DODJI_HDVT_NO_THREAD -rdynamic \
    -o "$OUT" test_hdvt_channel.c hdvt_channel.c
"$OUT"
