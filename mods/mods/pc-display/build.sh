#!/bin/sh
# Build mod_pc_display.so for aarch64/bionic (TCP receiver + OMX tunnel).
set -eu
cd "$(dirname "$0")"
OUT="${OUT:-../../build}"
mkdir -p "$OUT"
if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    aarch64-linux-android28-clang -O2 -Wall -Wextra -Wno-cpp -fPIC \
        -fvisibility=hidden -I../.. -Iinclude -DODJI_PC_DISPLAY_OMX \
        -shared -o "$OUT/mod_pc_display.so" pc_display.c pc_omx.c
elif docker image inspect opendji-mods-builder >/dev/null 2>&1; then
    MODS_DIR="$(cd ../.. && pwd)"
    OUT_DIR="$(cd "$OUT" && pwd)"
    docker run --rm -v "$MODS_DIR":/src -v "$OUT_DIR":/out opendji-mods-builder \
        sh -c 'aarch64-linux-android28-clang -O2 -Wall -Wextra -Wno-cpp \
               -fPIC -fvisibility=hidden -I/src -I/src/mods/pc-display/include \
               -DODJI_PC_DISPLAY_OMX -shared -o /out/mod_pc_display.so \
               /src/mods/pc-display/pc_display.c \
               /src/mods/pc-display/pc_omx.c'
else
    echo "no NDK and no opendji-mods-builder image; syntax check only" >&2
    gcc -fsyntax-only -I../.. -DODJI_PC_DISPLAY_TEST -Wall -Wextra pc_display.c
    gcc -fsyntax-only -Iinclude -DODJI_OMX_TEST -Wall -Wextra pc_omx.c
    exit 0
fi
file "$OUT/mod_pc_display.so"
