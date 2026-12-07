#!/bin/sh
# Host test for mod_menu_inject (x86-64, no device).
set -eu
cd "$(dirname "$0")"
OUT="${TMPDIR:-/tmp}/odji_menu_inject_test"
gcc -O2 -Wall -Wextra -I../.. -DODJI_MENU_TEST -DODJI_LOADER -rdynamic \
    -o "$OUT" test_menu_inject.c menu_inject.c
"$OUT"
