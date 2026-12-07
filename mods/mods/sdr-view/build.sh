#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${OUT:-../../build}"
mkdir -p "$OUT"
if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC -fvisibility=hidden \
        -I../.. -shared -o "$OUT/mod_sdr_view.so" sdr_view.c
elif docker image inspect opendji-mods-builder >/dev/null 2>&1; then
    MODS_DIR="$(cd ../.. && pwd)"
    OUT_DIR="$(cd "$OUT" && pwd)"
    docker run --rm -v "$MODS_DIR":/src -v "$OUT_DIR":/out opendji-mods-builder \
        sh -c 'aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC \
               -fvisibility=hidden -I/src -shared \
               -o /out/mod_sdr_view.so \
               /src/mods/sdr-view/sdr_view.c'
else
    echo "no NDK and no opendji-mods-builder image; running host syntax check only" >&2
    gcc -fsyntax-only -I../.. -DODJI_SDR_VIEW_TEST -Wall -Wextra sdr_view.c
    exit 0
fi
file "$OUT/mod_sdr_view.so"
