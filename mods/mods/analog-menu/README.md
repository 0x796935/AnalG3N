# analog-menu — ODJI Analog settings menu

A DJI/Kestrel-inspired settings interface for switching the goggles between
**DIGITAL** and **ANALOG**, with a channel grid, signal readout, picture and
system tabs, a live stats page and role-based themes. It is a regular
`odji-mods` mod: an aarch64 `.so` loaded by the LD_PRELOAD loader into
`dji_glasses`.

Status: **v0.3.0 framework + GUI, host-tested** (`./test_host.sh`). The
on-device hook points are the same dmabuf/pre-push path that `overlay-panel`
already proved on the N3. The analog backend is not wired yet — the mod writes
state/actions for a future host/die backend.

## What it does

- Composites a full interface into the live 1920×1080 ARGB dmabuf surfaces,
  right before the display push (same technique as `overlay-panel`).
- **Three blades:** `GOGGLE` / `ANALOG` / `AIR`, each with tabs and rows.
- **DIGITAL ↔ ANALOG** mode row with an **armed/link interlock** and a
  **15 s trial**: the change applies, then reverts unless you keep it with OK.
- **Channel grid:** 11 bands × 8 channels, cursor + tune, frequency editor,
  fine tune, AUTO search action, ALL 88 / COMMON 48. Channels found by the
  backend (`scan_mask` in `analog.status`) are underlined.
- **Signal readout:** bars + dB, link/die/temperature strip.
- **Stats page:** link, signal, die, temperature, frames, uptime, mode and a
  stage table (RF/DFE/DEMOD/DECODE/DISPLAY).
- **DVR:** source, quality, reception log, record and gallery actions; the
  RECORD row reads `recording` from `analog.status` and shows START/STOP, with
  a `REC` marker in the signal strip while recording.
- **Pending-value editing:** left/right changes the value, OK sends it, BACK
  undoes it.
- **Role-based themes:** `text/data/accent/ground/quiet/border/line`, six
  palettes (DJI Dark, Kestrel, Ember, Ice, Mono, Violet), hot reload.
- **Settings** persisted as `key: value` in `/data/local/tmp/odji/analog.conf`.
- Never suppresses a frame: the stock UI keeps drawing; `BACK` restores the
  exact pixels that were under the panel.
- **Opt-in touch:** a tap selects, a second tap on the same row/tab/blade/cell
  activates; the footer is a BACK target. Off unless
  `/data/local/tmp/odji/analog-touch` exists.
- **Robustness:** only dmabuf regions of exactly 1920×1080×4 bytes are
  touched (other dmabufs are ignored), the panel can move (MENU SIDE) while
  open without leaving ghosts, `analog.conf` is written atomically (tmp +
  rename), `analog.status` is merged so a mid-write read cannot clear `armed`,
  `analog.cmd` is bounded to 64 KiB, and only backend-relevant rows emit
  `set-*` actions.

## Controls

| Key | Action |
|---|---|
| left/right (on the blade bar) | switch blade (GOGGLE / ANALOG / AIR) |
| left/right (in the rows) | switch tab |
| up/down | move between rows; up from the first row goes to the blade bar |
| center | open/edit a row, apply a value, run an action |
| center (editing) | apply and send (`analog.cmd`) |
| back | undo the edit / step back / close |
| tap (opt-in) | select a blade/tab/row/cell; tap again to activate |
| tap footer (opt-in) | same as back |

Keys are read directly from `/dev/input/event0` and `event3` with raw syscalls,
so an input interposer in the same process cannot swallow them. In the live
view (panel hidden) the arrows do nothing — a bumped key never changes a
channel in flight.

### Touch (opt-in)

Touch is **off by default**. Enable it for a session with:

```sh
adb shell touch /data/local/tmp/odji/analog-touch
# disable:
adb shell rm -f /data/local/tmp/odji/analog-touch
```

The mod reads `/dev/input/event1` (non-exclusive), maps the touch axis range to
1920×1080 and hit-tests the same rectangles the renderer draws. A first tap
selects; a second tap on the same target sends OK. This two-step rule means a
stray tap cannot switch mode or tune a channel. While editing, taps on other
rows are ignored so a pending value cannot be lost by accident.

Caveat: the stock UI still receives the same touch events (the overlay does not
suppress input). If a tap also triggers something underneath, enable the
`input-guard` mod or disable touch. Touch coordinate mapping is host-tested,
but the event1 path itself is **not yet verified on N3/G3**.

## Blades and tabs

| Blade | Tabs |
|---|---|
| **GOGGLE** | DISPLAY (theme, menu side, brightness, debug), DVR (source, quality, reception log, record, gallery), SYSTEM (start-up, about, backend, stats, diagnostic capture) |
| **ANALOG** | CHANNEL (mode, band, channel, frequency, fine tune, auto search, search bands, standard), PICTURE (brightness, contrast, saturation, aspect, mirror, flip, 3 presets, reset), SIGNAL (antenna, gain, banner, signal readout, without signal, signal details), SYSTEM (back to digital, start-up, diagnostic capture) |
| **AIR** | VIDEO (mode, bitrate, anti-flicker, rotate — read-only), RADIO (bind, channel page, TX power, max MCS — TX power/MCS read-only), INFO (model, SW, link) |

Rows that need the backend are read-only or graceful placeholders until the
SDR/air backend lands.

## Files and flags

| Path | Meaning |
|---|---|
| `/data/local/tmp/odji/analog-on` | show the panel (touch to open, remove to close) |
| `/data/local/tmp/odji/analog-touch` | opt-in touch input (remove to disable) |
| `/data/local/tmp/odji/analog.conf` | persisted settings (`key=value`) |
| `/data/local/tmp/odji/analog.cmd` | appended backend actions |
| `/data/local/tmp/odji/analog.status` | backend status (`link`, `armed`, `signal_db`, `temp_c`, `die`, `air_model`, `recording`, …) |
| `/data/local/tmp/odji/analog-menu.log` | mod log |
| `/data/local/tmp/odji/themes/<name>/theme.json` | theme |
| `/data/local/tmp/odji/themes/<name>/bg.ppm` | optional background (P6 PPM) |

## Theme format

```json
{
  "name": "Kestrel",
  "text":   "#E8F7FF",
  "data":   "#7DE3FF",
  "accent": "#B6FF3B",
  "ground": "#0A1A24",
  "quiet":  "#7C93A3",
  "border": "#2FD3C8",
  "line":   "#1E3440",
  "bg_alpha": 232,
  "panel": { "x": 300, "y": 90, "w": 1320, "h": 900 },
  "font_scale": 2,
  "background_image": "bg.ppm"
}
```

- **Roles, not tints:** `text` is type, `data` is measured values, `accent` is
  live/selected state, `ground` is the panel, `quiet` is help/labels.
- **Geometry is clamped:** `w` 320..1920, `h` 200..1080, and `x`/`y` keep the
  panel fully inside the 1920×1080 frame. `MENU SIDE` then pins it to a 60 px
  margin on the chosen side, so a modded theme can never blit out of frame.
- Legacy keys (`bg`, `dim`, `accent2`) are accepted for older themes.
- `background_image` is a P6 PPM relative to the theme directory.
- `theme.json` hot-reloads on mtime change; the `THEME` row cycles all
  installed themes.
- `mods/host/analog_theme.py --check` validates colours, panel, PPM and
  reports contrast warnings against the ground.

### Create a theme

```sh
python3 mods/host/analog_theme.py --new "My Theme" --base kestrel
# -> mods/mods/analog-menu/themes/my-theme/{theme.json,bg.ppm}
python3 mods/host/analog_theme.py --check mods/mods/analog-menu/themes/my-theme/theme.json
python3 mods/host/analog_theme.py --install mods/mods/analog-menu/themes/my-theme
```

`--base` can be any installed palette and `--out DIR` scaffolds elsewhere.
`--convert photo.png bg.ppm` turns a picture into the P6 background.

## Previews

Rendered locally from the same C code by `test_analog_menu --render` via
`./previews.sh` (covers all 6 color themes plus channel, stats, pending, right,
no-link, goggle, and air pages).

## Build and test

```sh
cd mods/mods/analog-menu && ./test_host.sh      # logic + render test
cd mods && make test-analog                     # host test + theme checks
cd mods && make check-host                      # syntax (host gcc)
cd mods/mods/analog-menu && ./build.sh          # aarch64/bionic (.so)
./install.sh [MODS_DIR]                         # push .so + themes
./previews.sh [OUT_DIR]                         # render every theme/page
```

## Backend integration

A host daemon (or a future die-side bridge) polls `analog.cmd` and performs the
real switch, then writes `analog.status`. Actions:

| `analog.cmd` line | Backend action |
|---|---|
| `set-mode analog band R ch 3 freq 5732` | enable the internal SDR analog path |
| `set-mode digital` | restore the stock digital path |
| `set-standard 0/1/2` | AUTO / NTSC / PAL |
| `set-antenna 0/1/2` | AUTO / A / B |
| `set-gain 0..10` | AUTO or fixed gain |
| `search all` / `search common` | run the channel scan, fill `scan_mask` |
| `record-toggle` | start/stop recording |
| `open-gallery` | open the recording gallery |
| `save-preset N` / `load-preset N` | picture presets |
| `capture` | save 1 s of raw SDR data + state |
| `bind` | bind the air unit |

The GUI is deliberately backend-agnostic; it never touches RF itself.

## Safety

- Own hardware only; receive-only.
- Mode switch is refused while `armed=1` in `analog.status`.
- A mode change is a **15 s trial**: keep with OK or it reverts.
- No frame suppression; `BACK` restores the panel area pixel-exactly.
- MIT, original code. The 5×7 font and the surface-blit technique are ours
  (same as `overlay-panel`). UX patterns (blades, pending, trial, role-based
  themes) are inspired by fpvOS/Kestrel and AnalogAscention (both GPL-3.0) —
  ideas only, no code copied.
