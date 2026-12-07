#!/usr/bin/env bash
# Read-only recon over an existing root shell on the DJI Goggles N3.
#
#   tools/root/n3_root_probe.sh /tmp/n3-root-01            # adb (default)
#   tools/root/n3_root_probe.sh /tmp/n3-root-01 --list     # just print the commands
#
# Every command is read-only (cat/ls/getprop/ps/sha256sum). Nothing is started,
# no config is written, no DJI test binary is executed. With --via adb the
# commands run as `adb shell`; for a serial root shell, use --list and paste.
set -euo pipefail

OUT="${1:?usage: n3_root_probe.sh OUTDIR [--via adb] [--list]}"
VIA="adb"
LIST_ONLY=0
for arg in "${@:2}"; do
  case "$arg" in
    --via) VIA="adb" ;;
    --list) LIST_ONLY=1 ;;
    *) echo "unknown arg: $arg" >&2; exit 2 ;;
  esac
done

# Ordered, numbered recon commands. Keep them read-only.
CMDS=(
  "id"
  "getprop"
  "cat /proc/cmdline"
  "cat /proc/mounts"
  "getenforce; cat /sys/fs/selinux/enforce 2>/dev/null"
  "uname -a"
  "ls -l /dev/video* /dev/dmi* /dev/usb* 2>&1"
  "lsmod"
  "ps -A 2>/dev/null || ps -ef"
  'ls -l /sys/class/udc/ 2>&1; for d in /sys/class/udc/*/; do echo "== $d"; cat "$d/state" 2>/dev/null; done'
  'for d in /sys/class/dual_role_usb/*/; do echo "== $d"; cat "$d/role" 2>/dev/null; done; ls /sys/class/typec/ 2>/dev/null'
  "ls /sys/class/video4linux/ 2>&1"
  "ip -o addr 2>/dev/null || ifconfig -a 2>/dev/null"
  "cat /system/etc/dji_media_service.json"
  "cat /system/etc/wms_feature.json 2>&1"
  "cat /system/etc/device_table.json 2>&1"
  "cat /system/etc/dji.json 2>&1"
  "ls -l /system/lib64/libWorkMode*.so /system/lib64/libMediaSimulatorLinker.so 2>&1"
  "sha256sum /system/bin/dji_playerclienttest /system/bin/dji_media_server /system/lib64/libWorkModeSimulator.so /system/lib64/libMediaSimulatorLinker.so 2>&1"
  "ls -l /system/bin/dji_playerclienttest /system/bin/simulator_test.sh /system/bin/dji_engpc 2>&1"
  "cat /system/bin/simulator_test.sh 2>&1"
  "ls /system/lib/modules /vendor/lib/modules /lib/modules 2>&1 | head -40"
  "find / -name 'usbvideo*.ko' -o -name 'uvc*.ko' -o -name 'gspca*.ko' -o -name 'tc358749*.ko' -o -name 'lt9611*.ko' 2>/dev/null"
  "ls -l /res /res/keys 2>&1"
  "ls -l /data/usb_debug /etc/ftp.conf 2>&1"
  "ls -la /data/dji/cfg/ 2>&1"
  "ls /dev/block/ 2>/dev/null | head -30; ls -l /dev/block/dm-* /dev/block/by-name/ 2>/dev/null | head -40"
  "cat /proc/partitions"
  "which busybox setprop getprop toybox 2>&1; ls -l /system/bin/setup_usb.sh /system/etc/init.e3t.usb.rc 2>&1"
  "dumpsys package dji.goggles 2>/dev/null | head -5 || true"
)

run_one() {
  local idx="$1" name="$2" cmd="$3"
  local file
  file="$(printf '%s/%02d-%s.txt' "$OUT" "$idx" "$name")"
  if [ "$VIA" = "adb" ]; then
    adb shell "$cmd" > "$file" 2>&1 || echo "(exit $?)" >> "$file"
  else
    printf '%s\n' "$cmd" > "$file"
  fi
}

if [ "$LIST_ONLY" = "1" ]; then
  i=0
  for cmd in "${CMDS[@]}"; do
    printf '%02d  %s\n' "$i" "$cmd"
    i=$((i + 1))
  done
  exit 0
fi

mkdir -p "$OUT"
{
  echo "probe started: $(date -u +%FT%TZ)"
  echo "via: $VIA   outdir: $OUT"
  if [ "$VIA" = "adb" ]; then
    echo "adb devices:"; adb devices
  fi
} > "$OUT/00-meta.txt"

i=0
for cmd in "${CMDS[@]}"; do
  name="$(echo "$cmd" | tr -c 'A-Za-z0-9._-' '_' | cut -c1-40)"
  echo "== $i $cmd"
  run_one "$i" "$name" "$cmd"
  i=$((i + 1))
done
echo "probe done: $(date -u +%FT%TZ) -> $OUT ($(ls "$OUT" | wc -l) files)"
