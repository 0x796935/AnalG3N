# pc-display — PC → N3 H.264 receiver + OMX tunnel

The protocol is the E420Z `n3h264live` one (documented in
`mods/h264/h264live.c` and `docs/PC-TO-GOGGLES.md`):

```
TCP 5572, each access unit = [u32 LE length][Annex-B AU]
```

The mod has two parts: the **listener/AU parser** (always) and an **MIT OMX
client** (`pc_omx.c`) for the documented tunnel:

```
OMX.dji.video_decoder.avc.vc8000d  --SetupTunnel(1 -> 0)-->
OMX.dji.iv_renderer.yuv.extra_blending
```

The client sets the sink URL (`0x0100000D`), configures the ports (decoder in
0/out 1, sink main 0/sub 1), allocates only the decoder-input and sink-sub
buffers, and feeds AUs (SPS/PPS first as `CODECCONFIG`). E420Z's
`mods/h264/h264live.c` is AGPL and is not copied; only the documented facts
are used. The Khronos OMX headers are vendored under `include/` (MIT-style).

On N3 the tunnel now opens in the release-fork child: `tunnel=0`,
`ready: in=16 sub=7`, `open ok`, `listening on 5572`. The live sink main buffer
is `3317760` bytes / stride `2048`. A 10 s test stream (300 AUs) produced
`frames=300 sent=301 empty=300` (zero drops), then `release: restoring stock UI`.
The key was allocating the decoder-input and sink-sub buffers **before**
`OMX_SetupTunnel`/Idle (E420Z's actual order), plus the arm gate, a sink warmup
and a single `OMX_Init`. The picture was **visually confirmed by the owner on 2026-12-04** (60 s stream,
1800 AUs, zero drops); only a capture-hook for a saved image is missing. See
`analysis/pc-omx-tunnel-2026-12-04.md`.

## Host sender (MIT)

`mods/host/pc_display.py` sends the same framing from ffmpeg:

```sh
python3 mods/host/pc_display.py --self-test
# replace 192.0.2.2 with the goggles' actual RNDIS address
python3 mods/host/pc_display.py --source test --host 192.0.2.2 --port 5572 \
    --size 1920x1080 --fps 60 --duration 30
python3 mods/host/pc_display.py --source screen --host 192.0.2.2 --port 5572
```

`--source test` uses ffmpeg `testsrc2` (no capture hardware); `--source screen`
uses x11grab; `--source file` loops an H.264/H.265/MP4 file. The self-test
starts a loopback server and verifies the `[u32le len][AU]` framing and the
Annex-B start codes.

## Runtime bitrate

`pc_display.py --bitrate-file PATH` polls PATH (bps) and, when the value
changes, restarts the ffmpeg encoder with the new bitrate **while keeping the
TCP connection open**. The goggles sees a new SPS/PPS + IDR and continues. Use
the helper:

```sh
python3 mods/host/pc_display.py --source screen --bitrate-file /tmp/odji_pc_bitrate
python3 mods/host/pc_bitrate.py --kbps 12000
python3 mods/host/pc_bitrate.py --show
```

`make -C mods test-pc-display` runs the self-tests, including
`pc_display bitrate self-test: OK (... 2 encoder runs)`.

## Build / test

```sh
./build.sh          # aarch64/bionic mod_pc_display.so (receiver + OMX)
./test_host.sh      # x86-64 parser test
./test_pc_omx.sh    # fake-OMX tunnel test (names/url/ports/buffers/teardown)
make -C mods test-pc-display   # parser + fake-OMX + host sender self-test
```

## Device paths / next

- Device mod: `/vendor/odji/mods/mod_pc_display.so` (odji loader) or a flat
  `/vendor/mod_pc_display.so` for the E420Z loader.
- Log: `/data/local/tmp/odji/pc-display.log`.
- OMX is opt-in: `ODJI_PC_DISPLAY_OMX=1` (and `ODJI_PC_DISPLAY_AUTOSTART=1`
  for direct preload). `ODJI_PC_DISPLAY_RELEASE=1` enables the documented
  fork/close-fds/kill-UI-parent release path.
- Next: a `hook_overlay`-equivalent display-push hook so the sink can be
  opened in the fork child; then feed the TCP 5572 stream through `pc_omx_feed`
  and verify the picture on the goggles.
