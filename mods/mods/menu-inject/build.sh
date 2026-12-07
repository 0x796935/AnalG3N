#!/bin/sh
# Build both menu-inject variants for aarch64/bionic:
#   mod_menu_inject.so       — odji-mods (odji_mod_entry)
#   menu_inject_n3mods.so    — E420Z n3mods.so (natartos_mod_init)
set -eu
cd "$(dirname "$0")"
OUT="${OUT:-../../build}"
mkdir -p "$OUT"

build() {
    cc="$1"
    "$cc" -O2 -Wall -Wextra -fPIC -fvisibility=hidden -I../.. -DODJI_LOADER \
        -shared -o "$OUT/mod_menu_inject.so" menu_inject.c
    "$cc" -O2 -Wall -Wextra -fPIC -fvisibility=hidden -I../.. \
        -shared -o "$OUT/menu_inject_n3mods.so" menu_inject.c
}

if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
    build aarch64-linux-android28-clang
elif docker image inspect opendji-mods-builder >/dev/null 2>&1; then
    MODS_DIR="$(cd ../.. && pwd)"
    OUT_DIR="$(cd "$OUT" && pwd)"
    docker run --rm -v "$MODS_DIR":/src -v "$OUT_DIR":/out opendji-mods-builder \
        sh -c 'aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC \
               -fvisibility=hidden -I/src -DODJI_LOADER -shared \
               -o /out/mod_menu_inject.so /src/mods/menu-inject/menu_inject.c; \
               aarch64-linux-android28-clang -O2 -Wall -Wextra -fPIC \
               -fvisibility=hidden -I/src -shared \
               -o /out/menu_inject_n3mods.so /src/mods/menu-inject/menu_inject.c'
else
    echo "no NDK and no opendji-mods-builder image; syntax check only" >&2
    gcc -fsyntax-only -I../.. -Wall -Wextra menu_inject.c
    exit 0
fi

file "$OUT/mod_menu_inject.so" "$OUT/menu_inject_n3mods.so"
nm -D --defined-only "$OUT/mod_menu_inject.so" | grep -E 'odji_mod_entry|natartos_mod_init' || true
nm -D --defined-only "$OUT/menu_inject_n3mods.so" | grep -E 'natartos_mod_init|natartos_mod_register' || true
