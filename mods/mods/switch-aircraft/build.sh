#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
CC="${CC:-aarch64-linux-android28-clang}"
"$CC" -O2 -Wall -Wextra -fPIC -fvisibility=hidden -I../.. -shared -o mod_switch_aircraft.so switch_aircraft.c
echo "Built mod_switch_aircraft.so ($(wc -c < mod_switch_aircraft.so) bytes)"
