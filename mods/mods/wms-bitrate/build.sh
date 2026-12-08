#!/bin/sh
set -eu
cd "$(dirname "$0")"
OUT="${OUT:-../../build}"
mkdir -p "$OUT"
if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC -fvisibility=hidden \
        -I../.. -shared -o "$OUT/mod_wms_bitrate.so" wms_bitrate.c
elif docker image inspect opendji-mods-builder >/dev/null 2>&1; then
    MODS_DIR="$(cd ../.. && pwd)"; OUT_DIR="$(cd "$OUT" && pwd)"
    docker run --rm -v "$MODS_DIR":/src -v "$OUT_DIR":/out opendji-mods-builder \
        sh -c 'aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC \
               -fvisibility=hidden -I/src -shared \
               -o /out/mod_wms_bitrate.so \
               /src/mods/wms-bitrate/wms_bitrate.c'
else
    gcc -fsyntax-only -I../.. -DODJI_WMS_BITRATE_TEST -Wall -Wextra wms_bitrate.c
    exit 0
fi
file "$OUT/mod_wms_bitrate.so"
