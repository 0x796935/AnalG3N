# overlay-panel — on-screen status window (N3)

A small status panel drawn on top of the stock UI, built from the **documented
technique** in E420Z `docs/OVERLAY-SDK.md`. No E420Z/natartos code is copied:
the maps parser, panel layout, 5x7 font, config parser and health hash are
original MIT code.

## How it works (same safety model as the proven E420Z paint design)

- Finds the live 1920x1080 ARGB **dmabuf** surfaces in `/proc/self/maps`
  (regions of exactly `1920*1080*4` bytes whose path contains `dmabuf`).
- While `/data/local/tmp/odji/overlay-on` exists, a helper thread composites a
  window into those surfaces.
- Backs up the window rectangle before the first paint and restores the exact
  pixels when the flag is removed or **BACK** (KEY_BACK=158 on
  `/dev/input/event0`) is pressed.
- **Never suppresses a frame** — the stock OSD, battery, theme and background
  keep rendering; the panel is a window on top.

The mod must be loaded into the UI process (`dji_glasses`), e.g. via the odji
loader or the E420Z loader (`natartos_mod_init` is exported too).

## Config

`/data/local/tmp/odji/overlay.conf` (or `ODJI_OVERLAY_CONF`):

```ini
x=560
y=360
w=800
h=340
mode=BENCH
bitrate=30000
```

Geometry is clamped: `w` 240..1920, `h` 120..1080, and `x`/`y` keep the panel
fully inside the frame. `bitrate=0` hides the bitrate row.

Write it with the host helper:

```sh
python3 mods/host/overlay_config.py --x 40 --y 40 --w 700 --h 300 \
    --mode BENCH --bitrate 30000 --push --on
python3 mods/host/overlay_config.py --status
python3 mods/host/overlay_config.py --off
```

## Menu / keys

The window is a small list: **STATUS**, **PC LINK**, **ABOUT**, **CLOSE**.
Up/down (or left/right) move the selection, center opens the page, BACK returns
to the list and then closes. Raw mapping (E420Z `OVERLAY-SDK.md`): `event3`
103/108/105/106 = up/down/left/right, `event0` 28 = center, `event0` 158 = back.
The panel reads them with a direct `read` syscall, so an input interposer in the
same process cannot swallow them. Use `input-guard` to mute the stock EW input
while the panel is open.

## Health signal

`/data/local/tmp/odji/overlay-health` (rewritten ~every 600 ms):

```
frames=123 surfaces=2 render=live uptime_s=45 mode=BENCH bitrate_kbps=30000 keys=7 sel=1 detail=-1
```

`render=live` means the sampled pixels **outside** the panel changed between
ticks (the stock UI is still pushing frames); `render=static` means they did
not. This is the render-health item from the parity matrix and can be watched
by `mods/host/field_daemon.py`.

## Paths

| Path | Purpose |
|---|---|
| `/data/local/tmp/odji/overlay-on` | runtime flag: panel visible |
| `/data/local/tmp/odji/overlay.conf` | geometry + mode + bitrate |
| `/data/local/tmp/odji/overlay-health` | frames/surfaces/render/uptime |
| `/data/local/tmp/odji/overlay-panel.log` | init / on / restore / BACK |

## Build / test

```sh
make -C mods test-overlay      # pure-logic host test + Python round-trip
sh build.sh                    # aarch64/bionic mod_overlay_panel.so
```

`test-overlay` checks config defaults/parse/clamp, maps parsing, a real
1920x1080 draw (border/background/text/untouched outside), exact
backup→draw→restore, the health hash, and that the Python writer's config is
read back identically by the C parser.

## Status

Host-tested and **visually confirmed stable** by the owner on N3 (2026-12-04):
`frames=16740 surfaces=2 render=live`, `display-hook pushes=2879`, keys move
the list. The working sequence is:

1. Start the manual UI with `overlay-on` **off** (input-guard forwards input).
2. Inject a center key so the UI becomes live and starts pushing.
3. `touch /data/local/tmp/odji/overlay-on`.
4. The panel renders into the off-screen canvas, blits row-wise and calls
   `display-hook`'s `odji_display_hook_repush` after each blit.

The earlier black screen was because the UI pushes only on input; with
`overlay-on` from the start, input-guard muted input and the UI froze. The
compositor postprocess hook (`compositor-hook`) is built and host-tested, but
`compositor_resume()` returns -1 in the manually started UI, so repush is the
working path. The panel only writes to the UI process's own dmabuf and
`/data/local/tmp/odji/**`; no `/system`, partition, OTP/RPMB or firmware
changes.

## On-goggles settings (STATUS page)

Open the panel, select **STATUS** and press CENTER: the status page becomes a
settings editor.

| Key | Action |
|---|---|
| up/down (103/108, inverted) | select WIDTH / HEIGHT / MODE / BITRATE |
| left/right (105/106) | change the selected field (width ±80, height ±40, mode cycles BENCH/PC/LIVE/DEBUG, bitrate ±5000) |
| CENTER (28) | write `/data/local/tmp/odji/overlay.conf` and show `SAVED` |
| BACK (158) | leave the editor (status page again) |

The C normaliser (`ovr_config_clamp`) keeps the panel inside 1920×1080 and the
mode within the 24-byte field. The host tool `mods/host/overlay_config.py`
reads/validates the same file. Host test: `test_overlay_panel: OK (nav +
settings)`.
