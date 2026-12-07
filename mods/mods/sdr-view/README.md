# sdr-view — ODJI Live Sparrow2 RF Spectrum / Scanner Overlay

Companion `odji-mods` module for DJI Goggles N3 that renders the live 640×360 ARGB
RF spectrum, waterfall, Raceband R1–R8 channel scanner bars, and FM discriminator
baseband scope produced by `tools/sparrow2_sdr/s2_sdr_daemon` directly into N3's
1920×1080 ARGB display dmabuf surfaces (2× centered 1280×720 with cyan frame).

## Zero-Collision Coexistence with `analog-menu` & `menu-inject`
- Never calls `odji_display_hook_set_pre_push` (owned exclusively by `mod_analog_menu.so`).
- Automatically pauses whenever `/data/local/tmp/odji/analog-on` is present so the
  ODJI Analog settings menu draws cleanly with zero flicker.
- Monitors `/dev/input/event0` and `event3`: holding **BACK (>1.2 s)** toggles
  `/data/local/tmp/odji/analog-on` directly from the goggles buttons (in addition to
  clicking the native **"ODJI"** sidebar row injected by `mod_menu_inject.so`).

## Build & Host Test
```sh
cd mods/mods/sdr-view && ./test_host.sh
cd mods/mods/sdr-view && ./build.sh
```
