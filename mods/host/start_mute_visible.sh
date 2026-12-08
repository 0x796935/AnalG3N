#!/system/bin/sh
# Minimal visible-UI + PWM mute.
#
# Loads only: buzzer_mute (gs_buzzer_play_note/playback sinks), display_hook,
# input_guard and overlay_panel. No capture mod, no compositor hook, no theme
# redirect. The overlay flag is removed first (overlay-on from start + input
# guard freezes the stock UI). The display_hook pass-through keeps the stock
# UI rendering; the overlay can be opened later with `menu_actions.py --send
# open` or `adb shell touch /data/local/tmp/odji/overlay-on`.
setprop dji.glasses_service 0
sleep 8
killall -9 dji_glasses 2>/dev/null
sleep 2
rm -f /data/local/tmp/odji/overlay-on /data/local/tmp/odji/overlay-exit
rm -f /data/local/tmp/odji/buzzer-mute.log /data/local/tmp/odji/overlay-panel.log
rm -f /data/local/tmp/odji/display-hook.log /data/local/tmp/mute-visible-start.txt
setsid /system/bin/sh -c 'exec env \
  ODJI_STATE_DIR=/data/local/tmp/odji \
  ODJI_BUZZER_AUTOSTART=1 ODJI_BUZZER_HOOKS=gs \
  ODJI_DISPLAY_AUTOSTART=1 ODJI_INPUT_AUTOSTART=1 ODJI_OVERLAY_AUTOSTART=1 \
  LD_PRELOAD=/vendor/buzzer_mute.so:/vendor/display_hook.so:/vendor/input_guard.so:/vendor/overlay_panel.so \
  /system/bin/dji_glasses -g -f' >/data/local/tmp/dji_glasses.log 2>&1 </dev/null &
sleep 8
pidof dji_glasses > /data/local/tmp/mute-visible-start.txt
