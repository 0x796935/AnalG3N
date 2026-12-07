#!/bin/sh
# Push die_probe to the goggles and run the passive ownership map.
# Read-only: GETDRIVER + CLAIMINTERFACE/RELEASE probing only. No bulk traffic.
#
# Prereq: adb connected, root shell (perma-root, adb uid 0), goggles powered
# on (the die 2-1 enumerates when the goggles are running, not when off).
set -e
cd "$(dirname "$0")"

if [ ! -x die_probe ]; then
    ./build.sh
fi

BUS=$(adb shell cat /sys/bus/usb/devices/2-1/busnum | tr -d '\r')
DEV=$(adb shell cat /sys/bus/usb/devices/2-1/devnum | tr -d '\r')
IDV=$(adb shell cat /sys/bus/usb/devices/2-1/idVendor | tr -d '\r')
IDP=$(adb shell cat /sys/bus/usb/devices/2-1/idProduct | tr -d '\r')

echo "die: bus=$BUS dev=$DEV id=$IDV:$IDP (expect 2ca3:1020)"

adb push die_probe /data/local/tmp/die_probe >/dev/null
adb shell chmod 755 /data/local/tmp/die_probe

NODE="/dev/bus/usb/$(printf '%03d' "$BUS")/$(printf '%03d' "$DEV")"
echo "== map on $NODE =="
adb shell "/data/local/tmp/die_probe $NODE map"

echo "== full config descriptor (sysfs, for endpoint map) =="
adb shell "cat /sys/bus/usb/devices/2-1/descriptors | od -A x -t x1" || true
