# input-guard — mute stock EW input while the overlay is open

The N3 denies kernel `EVIOCGRAB`, so input must be suppressed above evdev.
`libew_gls.so` exports two BSP entry points and calls them through its
GOT/PLT:

```c
void EwBspKeyEventProcess  (void *, void *, void *, void *);
void EwBspTouchEventProcess(void *, void *, void *, void *);
```

Both are `void` in the 0900 build (verified in `artifacts/zv300-0900/decomp`),
so returning early is safe. This mod is **plain `LD_PRELOAD` symbol
interposition**, the same pattern as `mod_sounds` and `mod_background`:

- while `/data/local/tmp/odji/overlay-on` exists, both entry points return
  without forwarding, so the stock menu does not react;
- otherwise they call the real implementation through
  `dlsym(RTLD_NEXT, ...)`.

The overlay panel reads `/dev/input/event0`/`event3` directly, so it keeps
working while the stock UI is muted. `analog-menu` creates `overlay-on` when
its panel opens and removes it when the panel closes, so the two mods need no
host-side choreography.

## Why not inline hooks?

The earlier v0.1.0 implementation patched the function entry and used an
executable trampoline. On the N3 that failed in the injected `su` domain:
`mprotect trampoline failed` (no executable anonymous mapping). The GOT/PLT
route needs no code pages and works in both the `su` and `dji_services`
domains. The jump/trampoline helpers remain only for the host test.

## Paths

| Path | Purpose |
|---|---|
| `/data/local/tmp/odji/overlay-on` | while present, stock EW input is muted |
| `/data/local/tmp/odji/input-guard.log` | init / menu-register lines |
| `/data/local/tmp/odji/input-guard.state` | `key_calls touch_calls suppressed forwarded key_real touch_real flag` |

Preload it (`LD_PRELOAD`), not merely `dlopen()` it: interposition only works
when the dynamic linker sees the exported symbols before `libew_gls.so`.
`install_mods.py` adds it to the preload set.

## Build / test

```sh
make -C mods test-input      # jump encoding, trampoline, patch, decision
sh build.sh                  # aarch64/bionic mod_input_guard.so
```

## Status

Verified live on N3 `fw 0900` build `29024`:

- preloaded with the loader + display-hook + sounds + background;
- `key_real=1 touch_real=1` (both `dlsym(RTLD_NEXT)` lookups resolved);
- with `analog-menu` open: `overlay-on` present, `flag=1`,
  `suppressed=2036`, `forwarded=0`;
- after BACK: `overlay-on` removed, `flag=0`, `forwarded=474`;
- the panel still received the 5-way event while the stock path was muted.

The mod only reads `/data/local/tmp/odji/**` and exports two symbols; no
`/system`, partition, OTP/RPMB or firmware writes.