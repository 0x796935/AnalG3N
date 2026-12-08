# buzzer-mute — silence the N3 PWM button beeps

`dji_glasses` imports `buzzer_play(uint type, char *name, bool loop, uint vol)`
and `buzzer_stop()` from `libapp_util.so`. This mod interposes both in
`LD_PRELOAD` and mutes the button beeps; the first calls are logged with
type/name/loop/vol so safety warnings can be kept later.

```sh
LD_PRELOAD=/vendor/buzzer_mute.so:... ODJI_BUZZER_AUTOSTART=1 \
  setsid /system/bin/dji_glasses -g -f ...
```

Host test: `test_buzzer_mute: OK`. Device: owner confirmed silent
(2026-12-04). The mute covers all buzzer sounds (warnings included); the
visual warnings remain. Portable recipe for other patch systems:
[`docs/buzzer-mute.md`](../../../docs/buzzer-mute.md). Evidence:
[`analysis/buzzer-mute-2026-12-04.md`](../../../analysis/buzzer-mute-2026-12-04.md).
