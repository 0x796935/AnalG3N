# mod_switch_aircraft

Injects a native **Analog FPV** row into DJI Goggles 3 `Status -> Switch Aircraft`
(`DuStatusMenuUavSwitchMenu`) by runtime-patching the exported Embedded Wizard VMT
and GOT entries in `libew_gls.so`.

- Selecting **Analog FPV** writes `set-mode analog` to `/data/local/tmp/odji/analog.cmd`.
- Selecting any stock DJI aircraft while Analog is active writes `set-mode digital`,
  triggering a full Sparrow2 hardware reset back to stock DJI O4 digital RF.
