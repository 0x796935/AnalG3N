#!/bin/sh
# Host test for the OMX tunnel client with a fake OMX core (x86-64).
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_test_pc_omx"
gcc -O2 -Wall -Wextra -Wno-cpp -I include -I . -DODJI_OMX_TEST \
    -o "$OUT" test_pc_omx.c pc_omx.c
"$OUT"
