#!/bin/sh
# previews.sh — render every theme/page to PPM with the host test binary.
#
#   ./previews.sh [OUT_DIR]
#
# The output is P6 PPM (1920x1080). Convert to PNG with Pillow/ImageMagick if
# wanted; the repo's analysis previews use 1280x720 PNG.
set -eu
cd "$(dirname "$0")"
OUT="${1:-/tmp/odji-analog-previews}"
mkdir -p "$OUT"
gcc -O2 -Wall -Wextra -I../.. -o "$OUT/am_test" test_analog_menu.c
for t in themes/*/theme.json; do
    name="$(basename "$(dirname "$t")")"
    "$OUT/am_test" --render "$OUT/$name.ppm" "$t" 1 0 1 0 >/dev/null
done
"$OUT/am_test" --render "$OUT/channel.ppm" themes/kestrel/theme.json 1 0 1 1 >/dev/null
"$OUT/am_test" --render "$OUT/stats.ppm" themes/kestrel/theme.json 1 0 1 2 >/dev/null
"$OUT/am_test" --render "$OUT/pending.ppm" themes/kestrel/theme.json 1 0 1 3 >/dev/null
"$OUT/am_test" --render "$OUT/right.ppm" themes/kestrel/theme.json 1 0 1 4 >/dev/null
"$OUT/am_test" --render "$OUT/nolink.ppm" themes/kestrel/theme.json 1 0 1 5 >/dev/null
"$OUT/am_test" --render "$OUT/goggle.ppm" themes/kestrel/theme.json 0 0 1 0 >/dev/null
"$OUT/am_test" --render "$OUT/air.ppm" themes/kestrel/theme.json 2 0 1 0 >/dev/null
ls -1 "$OUT"/*.ppm
