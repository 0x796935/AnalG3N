# display-hook — display push pass-through (hook_overlay equivalent)

E420Z's `hook_overlay.so` exports `duss_hal_display_push_frame` and forwards to
the real function. Their PC→goggles notes say the `extra_blending` sink can
stall in the fork child without that interposition. This mod provides the same
documented behaviour with original MIT code: it **never suppresses a frame**,
it only counts and forwards.

```c
int duss_hal_display_push_frame(void *display_handle, int plane_id,
                                void *frame_buf);
```

- The constructor resolves the real function with
  `dlsym(RTLD_NEXT, "duss_hal_display_push_frame")`; a late thread retries for
  up to ~30 s if `libdisp_eng.so` is not mapped yet.
- If the real function is not resolved, the hook returns 0 (no frame is
  invented or suppressed).
- Health: `/data/local/tmp/odji/display-hook.state` (`pushes=N real=0x...`)
  and `/data/local/tmp/odji/display-hook.log`.

## Why it is needed

`pc-display`'s documented release path forks, closes the inherited display fds
and kills the UI parent so the child can open
`OMX.dji.iv_renderer.yuv.extra_blending`. Without this interposition the sink
`OMX_GetHandle` stalls in the fork child (`eventfd_write`); with it the child
can open the sink and drive the video plane.

## Use

Preload it **before** `pc_display.so`:

```sh
LD_PRELOAD=/vendor/display_hook.so:/vendor/pc_display.so \
ODJI_PC_DISPLAY_AUTOSTART=1 ODJI_PC_DISPLAY_OMX=1 ODJI_PC_DISPLAY_RELEASE=1 \
  setsid /system/bin/dji_glasses -g -f >/data/local/tmp/dji_glasses.log 2>&1 </dev/null &
```

`install_mods.py` also preloads it (`INTERPOSING_MODS`).

## Build / test

```sh
make -C mods test-display-hook   # pass-through + counter + exported symbol
sh build.sh                      # aarch64/bionic mod_display_hook.so
```

## Status

Host-tested. The device test (fork child opens `extra_blending` and feeds the
TCP 5572 stream) is documented in `findings/mods-and-ui/display-compositor-and-ui.md`.
