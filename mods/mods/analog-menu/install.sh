#!/bin/sh
# install.sh — push the analog-menu mod + themes to the goggles (own hardware).
#
#   ./install.sh [MODS_DIR]
#
# MODS_DIR defaults to /data/local/tmp/odji/mods (the loader's scan dir).
# The loader loads every *.so in that dir at UI start; restart dji_glasses with
# the loader (or the field daemon) after installing. The panel is shown with
#   adb shell touch /data/local/tmp/odji/analog-on
set -eu
cd "$(dirname "$0")"
MODS_DIR="${1:-/data/local/tmp/odji/mods}"
SO="../../build/mod_analog_menu.so"
[ -f "$SO" ] || { echo "build first: ./build.sh" >&2; exit 1; }
adb shell "mkdir -p '$MODS_DIR' /data/local/tmp/odji/themes"
adb push "$SO" "$MODS_DIR/"
adb push themes/. /data/local/tmp/odji/themes/
adb shell "chmod 644 '$MODS_DIR/mod_analog_menu.so'"
echo "installed $SO -> $MODS_DIR"
echo "themes -> /data/local/tmp/odji/themes"
echo "open:  adb shell touch /data/local/tmp/odji/analog-on"
echo "close: adb shell rm -f /data/local/tmp/odji/analog-on"
echo "touch: adb shell touch /data/local/tmp/odji/analog-touch   (opt-in, off by default)"
echo "note: restart dji_glasses with the loader so it scans the new .so"
