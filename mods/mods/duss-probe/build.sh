#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${OUT:-../../build}"
mkdir -p "$OUT"
if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC -fvisibility=hidden \
        -I../.. -shared -o "$OUT/mod_duss_probe.so" duss_probe.c
elif docker image inspect opendji-mods-builder >/dev/null 2>&1; then
    MODS_DIR="$(cd ../.. && pwd)"; OUT_DIR="$(cd "$OUT" && pwd)"
    docker run --rm -v "$MODS_DIR":/src -v "$OUT_DIR":/out opendji-mods-builder \
        sh -c 'aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC \
               -fvisibility=hidden -I/src -shared \
               -o /out/mod_duss_probe.so /src/mods/duss-probe/duss_probe.c'
else
    gcc -fsyntax-only -I../.. -DODJI_DUSS_TEST -Wall -Wextra duss_probe.c
    exit 0
fi
file "$OUT/mod_duss_probe.so"
