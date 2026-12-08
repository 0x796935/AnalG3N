#!/bin/sh
# Host test: pure mode/name decision logic only (no device, no NDK).
set -eu
cd "$(dirname "$0")"
CC=${CC:-cc}
out=$(mktemp "${TMPDIR:-/tmp}/odji-test-sounds.XXXXXX")
trap 'rm -f "$out"' EXIT
$CC -std=c11 -Wall -Wextra -Werror -DODJI_SOUNDS_TEST -o "$out" test_sounds.c
"$out"
