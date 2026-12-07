# input-guard — mute stock EW input while the overlay is open

The N3 denies kernel `EVIOCGRAB`, so input must be suppressed above evdev. This
mod inline-hooks the two exported BSP entry points in `libew_gls.so`:

```c
void EwBspKeyEventProcess  (void *, void *, void *, void *);
void EwBspTouchEventProcess(void *, void *, void *, void *);
```

Both are `void` in the 0900 build (verified in `artifacts/zv300-0900/decomp`),
so returning early is safe. While `/data/local/tmp/odji/overlay-on` exists the
hooks return without forwarding; otherwise a trampoline replays the saved
prologue and continues into the real function.

The overlay panel reads `/dev/input/event0`/`event3` directly, so it keeps
working while the stock UI is muted. Raw mapping (E420Z `OVERLAY-SDK.md`):
`event3` 103/108/105/106 = up/down/left/right, `event0` 28 = center,
`event0` 158 = back.

## Hook details

- 16-byte absolute branch: `ldr x16, #8 ; br x16 ; .quad handler`.
- The saved 16 bytes are copied to an `mmap` trampoline followed by a jump to
  `target+16`. Both prologues start with position-independent `sub sp`/`stp`/
  `add x29` instructions, so the relocation is safe.
- Resolution is deferred to a late thread (up to ~30 s): the odji/E420Z loaders
  preload mods before `dji_glasses` `dlopen`s `libew_gls.so`.
- If `mprotect`/`mmap` is denied, the hook is skipped and logged; nothing else
  changes.

## Paths

| Path | Purpose |
|---|---|
| `/data/local/tmp/odji/overlay-on` | while present, stock EW input is muted |
| `/data/local/tmp/odji/input-guard.log` | install / not-installed / exit |
| `/data/local/tmp/odji/input-guard.state` | `key_hooked touch_hooked suppressed forwarded flag` |

## Build / test

```sh
make -C mods test-input      # jump encoding, trampoline, patch, decision
sh build.sh                  # aarch64/bionic mod_input_guard.so
```

Device: preload `mod_input_guard.so` (or load it with the odji loader) with
`ODJI_INPUT_AUTOSTART=1`; check `input-guard.log` for `key hook installed` and
`touch hook installed`, then open the overlay and confirm the stock menu does
not react while `overlay-on` exists.

## Status

Host-tested **and device-run** on N3: `key hook installed (ok)` and
`touch hook installed (ok)`; with the overlay flag `suppressed=20874
forwarded=0`, and after removing it `forwarded=9122`. The touch path was not
exercised (only key events were injected with `sendevent`). The mod only
touches its own process text and `/data/local/tmp/odji/**`; no `/system`,
partition, OTP/RPMB or firmware.
