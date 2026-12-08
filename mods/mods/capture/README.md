# capture — live 1920×1080 ARGB screenshot

Dumps the goggles' live ARGB dmabuf surface to a raw file, so a screenshot can
be pulled and converted on the host. Original MIT code; the technique (read the
dmabuf in the UI process, never suppress a frame) is documented by E420Z's
capture mod — no AGPL code is copied.

## Trigger

```sh
adb shell 'touch /data/local/tmp/odji/capture-on'
# the worker polls once a second, dumps and removes the flag
adb shell 'cat /data/local/tmp/odji/capture.meta'
adb pull /data/local/tmp/odji/capture-0.argb
python3 mods/host/capture_pack.py --meta capture.meta \
        --raw capture-0.argb --out capture.png
```

Output:

| File | Meaning |
|---|---|
| `capture-N.argb` | raw surface N (1920×1080×4, stride 1920) |
| `capture.meta` | `width/height/stride/bpp/format/surfaces/frame` |
| `capture.state` | `surfaces=<n> captures=<n>` |
| `capture.log` | per-capture result |

The worker finds mappings of exactly `1920*1080*4` bytes whose `/proc/self/maps`
line contains `dmabuf`. It reads **our own** process' surface; it does not hook
or suppress `duss_hal_display_push_frame`.

## Pixel order

On little-endian ARM the overlay's `uint32_t` ARGB values land in memory as
`B,G,R,A`, so `capture_pack.py` defaults to `--format bgra`. Pass
`--format argb` if your build stores `R,G,B,A`.

## Limits

- The UI must have rendered at least once; a static UI still has the last
  surface mapped (the capture is a read, not a frame trigger).
- The flag is one-shot: the worker removes `capture-on` after a dump.
- The raw file is the source of truth; the PNG conversion is a host tool.

## Build / test

```sh
sh mods/mods/capture/build.sh          # aarch64/bionic (NDK or docker)
sh mods/mods/capture/test_host.sh      # maps parser + file round-trip
python3 mods/host/capture_pack.py --self-test
```
