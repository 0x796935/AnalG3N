#!/bin/sh
# Host test: pure open/openat mapping logic only (no device, no NDK).
set -eu
cd "$(dirname "$0")"
CC=${CC:-cc}
out=$(mktemp "${TMPDIR:-/tmp}/odji-test-background.XXXXXX")
trap 'rm -f "$out"' EXIT
$CC -std=c11 -Wall -Wextra -Werror -DODJI_BG_TEST -o "$out" test_background.c
"$out"
