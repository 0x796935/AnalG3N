# compositor-hook — DJI compositor postprocess callback

`liblw_compositor_wrapper.so` exposes a C API:

```c
void compositor_register_postprocess_callback(void (*cb)(void*, duss_frame_buffer*), void *ctx);
int  compositor_resume(void);
```

The wrapper holds the global `DJI_COMPOSITOR::Compositor`; the callback runs
after composition, before the frame is pushed. This mod resolves the wrapper,
calls `compositor_resume()` and registers a callback that calls
`overlay-panel`'s exported `odji_overlay_blit_frame()`.

Host test: `test_compositor_hook: OK` (dispatch + counter).

## Device status

`compositor_resume()` returned `-1` because the wrapper's global
`DAT_00106fe8` is NULL until `compositor_init` runs. The mod now interposes
`compositor_init` in LD_PRELOAD and registers the postprocess callback right
after the real init:

```
compositor_init cfg=... real=...
postprocess callback registered at compositor_init
state: registered=1 resumed=0 calls=0 init_seen=1
```

So the init **is** reached in the manually started UI and the callback is
registered, but `calls=0`: the callback runs only in
`LcdcComposerDisplayThread`, which is not active on that path. `resume()`
still returns `-1` because `CompositorPriv::resume` requires switch mode
(`this[0x1cc] & 1`). The overlay panel's stable path remains `display-hook`'s
`odji_display_hook_repush` + canvas/blit. The compositor hook is kept for the
stock/init-managed UI path (which cannot be preloaded).
