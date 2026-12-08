#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_buzzer_mute_test"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT" test_buzzer_mute.c
"$OUT"
