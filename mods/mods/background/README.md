# background — moddable home background & screensaver

Serve your own pictures for the goggles' home screen and anti-burn-in
screensaver without touching `/system`. It is a regular `odji-mods` mod
(`mod_background.so`) and must be in `LD_PRELOAD` because it interposes
`open`/`openat`.

Status: **v0.1.0, host-tested**. Stock paths confirmed on N3 `fw 0900`.

## What it changes

The stock UI opens its pictures from `/system/etc/extern_bitmap`:

| Stock file | Used for |
|---|---|
| `background_disconnect_bright.jpg` | home screen |
| `screenprotector_1.jpg` … `_3.jpg` | screensaver slideshow |

The mod answers those `open()`/`openat()` calls with a file from
`/data/local/tmp/odji/bg`. `/system` is read-only and untouched. If the
configured file is missing or unreadable, the stock picture is served instead,
so a bad config can never leave the goggles blank.

## Install a picture

```sh
# 1920x1080 home + 2304x1080 idle, pushed and selected
python3 mods/host/background.py --install ~/Pictures/aurora.jpg

python3 mods/host/background.py --list
python3 mods/host/background.py --apply aurora
python3 mods/host/background.py --stock
```

`--install` makes a 1920×1080 home JPEG and a 2304×1080 idle JPEG. The idle
frame is wider than the panel so the stock pan has extra width; the sides are
mirrored from the home picture, so the edges never reveal the stock UI.

You can also drop files in place yourself:

```sh
adb push aurora.jpg        /data/local/tmp/odji/bg/
adb push idle-aurora.jpg   /data/local/tmp/odji/bg/
```

`bg/home.jpg` and `bg/idle.jpg` are used automatically when `bg.conf` has no
`home`/`idle` key, so a single pair works with no config at all.

## Select it on the goggles

**ODJI → GOGGLE → DISPLAY → BACKGROUND** cycles `bg/*.jpg` (files whose name
does not start with `idle`). **SCREENSAVER** cycles `bg/idle*.jpg`. `STOCK`
restores the shipped picture.

The choice is written to `/data/local/tmp/odji/bg.conf`:

```ini
home=/data/local/tmp/odji/bg/aurora.jpg
idle=/data/local/tmp/odji/bg/idle-aurora.jpg
# idle2=/data/local/tmp/odji/bg/idle-two.jpg   optional per-slot override
# home=stock                                  explicit stock
```

The home picture is loaded once when the UI starts; the screensaver is re-read
as it cycles, so a new idle picture applies live. Restart the UI to change the
home picture.

## Build & test

```sh
cd mods && make test-background    # mapping test + host image self-test
cd mods && make                    # aarch64/bionic .so (NDK r27c)
```

`test_background.c` covers basename matching, per-slot fallback, explicit
`stock`, unknown/relative paths and buffer bounds. `host/background.py
--self-test` checks the 1920×1080 / 2304×1080 output and the mirrored strips.

## Safety

- Only `open`/`openat` of the five known absolute stock paths is considered.
- The replacement must exist and be readable, otherwise the call falls through.
- Config values must be absolute paths; a relative or `stock` value disables
  the redirect.
- No `/system` or `/vendor` writes; the pictures live in `/data/local/tmp`.
- MIT, original code. The redirect idea is documented publicly for the N3; no
  code is copied.
