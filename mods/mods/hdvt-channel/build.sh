#!/bin/sh
# Build mod_hdvt_channel.so for aarch64/bionic.
#
# Order: NDK on PATH -> existing opendji-mods-builder image -> host syntax check.
# The shared mods/Makefile is not touched (another session edits it); see the
# README for the one-line rule to add later.
set -eu

cd "$(dirname "$0")"
OUT="${OUT:-../../build}"
mkdir -p "$OUT"

if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC -fvisibility=hidden \
        -I../.. -shared -o "$OUT/mod_hdvt_channel.so" hdvt_channel.c
elif docker image inspect opendji-mods-builder >/dev/null 2>&1; then
    MODS_DIR="$(cd ../.. && pwd)"
    OUT_DIR="$(cd "$OUT" && pwd)"
    docker run --rm -v "$MODS_DIR":/src -v "$OUT_DIR":/out opendji-mods-builder \
        sh -c 'aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC \
               -fvisibility=hidden -I/src -shared \
               -o /out/mod_hdvt_channel.so \
               /src/mods/hdvt-channel/hdvt_channel.c'
else
    echo "no NDK and no opendji-mods-builder image; syntax check only" >&2
    gcc -fsyntax-only -I../.. -Wall -Wextra hdvt_channel.c
    exit 0
fi

file "$OUT/mod_hdvt_channel.so"
readelf -d "$OUT/mod_hdvt_channel.so" | grep NEEDED || true
