#!/usr/bin/env python3
"""pc_display.py — PC → N3 H.264/H.265 sender (E420Z n3h264live protocol).

Protocol (documented in E420Z's mods/h264/h264live.c and docs/PC-TO-GOGGLES.md):
  TCP 5572, each access unit is  [u32 LE length][Annex-B AU]
The device side (E420Z n3h264live.so) feeds the AUs to the vendor decoder and
the extra_blending sink. This sender is MIT, adapted from the documented
protocol and E420Z's MIT app/h264send.py (the PyAV/dxcam screen path is not
available on this Linux host; ffmpeg is used instead).

Sources:
  --source test    ffmpeg lavfi testsrc2 (no capture hardware, good for tests)
  --source screen  ffmpeg x11grab (Linux X11)
  --source file    an existing H.264/H.265/MP4 file (looped with -stream_loop)

The default --host is the documentation placeholder 192.0.2.2; pass the
goggles' actual RNDIS address with --host (or N3_HOST).

Examples:
  python3 mods/host/pc_display.py --self-test
  python3 mods/host/pc_display.py --source test --host 192.0.2.2 --port 5572 \
      --size 1920x1080 --fps 60 --duration 30
  python3 mods/host/pc_display.py --source screen --host 192.0.2.2 --port 5572
  python3 mods/host/pc_display.py --source test --bitrate-file /tmp/odji_pc_bitrate
  python3 mods/host/pc_bitrate.py --kbps 12000   # change it while running

The device mod reference is E420Z's n3h264live (AGPL, natartos-derived); it is
not vendored here. The MIT skeleton in mods/mods/pc-display/ implements the
receiver/parser and leaves the OMX tunnel as a TODO.
"""
from __future__ import annotations

import argparse
import os
import socket
import struct
import subprocess
import sys
import threading
import time


def _start_code(data: bytes, i: int) -> int:
    if data[i:i + 4] == b"\x00\x00\x00\x01":
        return 4
    if data[i:i + 3] == b"\x00\x00\x01":
        return 3
    return 0


def split_aus(buf: bytes):
    """Return (access_units, remainder) using AUD (NAL type 9) boundaries.

    x264/x265 are started with aud=1, so each AU begins with an AUD. Without
    an AUD the function keeps buffering; the caller can flush on EOF.
    """
    positions = []
    i = 0
    n = len(buf)
    while i + 3 <= n:
        sc = _start_code(buf, i)
        if sc:
            if i + sc < n:
                positions.append((i, sc, buf[i + sc] & 0x1F))
            i += sc
        else:
            i += 1
    aud = [p for p, sc, typ in positions if typ == 9]
    if len(aud) < 2:
        return [], buf
    aus = [buf[aud[k]:aud[k + 1]] for k in range(len(aud) - 1)]
    return aus, buf[aud[-1]:]


def ffmpeg_cmd(a) -> list[str]:
    w, h = a.size.lower().split("x")
    fps = str(a.fps)
    if a.source == "test":
        src = ["-re", "-f", "lavfi", "-i", f"testsrc2=size={w}x{h}:rate={fps}"]
    elif a.source == "screen":
        display = os.environ.get("DISPLAY", ":0.0")
        src = ["-f", "x11grab", "-video_size", f"{w}x{h}", "-framerate", fps,
               "-i", display]
    else:
        src = ["-stream_loop", "-1", "-re", "-i", a.file]
    if a.codec == "h265":
        enc = ["-c:v", "libx265", "-preset", "ultrafast",
               "-x265-params", "aud=1:repeat-headers=1:log-level=error"]
        fmt = "hevc"
    else:
        enc = ["-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency",
               "-x264-params", "aud=1:repeat-headers=1:keyint=60:min-keyint=60:scenecut=0"]
        fmt = "h264"
    cmd = (["ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin"]
           + src
           + ["-an", "-pix_fmt", "yuv420p", "-b:v", str(a.bitrate)]
           + enc
           + ["-f", fmt, "pipe:1"])
    if a.duration:
        out_f = len(cmd) - 3          # the trailing ["-f", fmt, "pipe:1"]
        cmd = cmd[:out_f] + ["-t", str(a.duration)] + cmd[out_f:]
    return cmd


def read_bitrate(path):
    """Return the bitrate in bps from a control file, or None."""
    try:
        with open(path, "r", encoding="utf-8") as f:
            v = int(f.read().strip())
        return v if v > 0 else None
    except Exception:
        return None


def send_stream(a, on_frame=None) -> int:
    sock = socket.create_connection((a.host, a.port), timeout=6)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    buf = b""
    frames = 0
    generations = 0
    bitrate = a.bitrate
    t0 = time.time()
    try:
        while True:
            a.bitrate = bitrate
            proc = subprocess.Popen(ffmpeg_cmd(a), stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL)
            generations += 1
            restart = False
            while True:
                chunk = proc.stdout.read(65536)
                if not chunk:
                    break
                buf += chunk
                aus, buf = split_aus(buf)
                for au in aus:
                    sock.sendall(struct.pack("<I", len(au)) + au)
                    frames += 1
                    if on_frame:
                        on_frame(au)
                if a.bitrate_file:
                    new = read_bitrate(a.bitrate_file)
                    if new and new != bitrate:
                        bitrate = new
                        restart = True
                        break
            try:
                proc.terminate()
                proc.wait(timeout=2)
            except Exception:
                proc.kill()
            if not restart:
                break
            buf = b""  # the new encoder starts with SPS/PPS + IDR
            print(f"bitrate -> {bitrate} bps (encoder restart)")
        if buf:
            aus, _ = split_aus(buf + b"\x00\x00\x00\x01\x09\xf0")
            for au in aus:
                sock.sendall(struct.pack("<I", len(au)) + au)
                frames += 1
                if on_frame:
                    on_frame(au)
    finally:
        sock.close()
    a.generations = generations
    dt = max(time.time() - t0, 1e-6)
    print(f"sent {frames} AUs in {dt:.1f}s ({frames / dt:.1f} AU/s, "
          f"{generations} encoder run(s))")
    return frames


def _self_test(a) -> int:
    port = a.port
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(1)
    srv.settimeout(15)

    frames = []
    err = []

    def server():
        try:
            conn, _ = srv.accept()
            conn.settimeout(15)
            while True:
                hdr = b""
                while len(hdr) < 4:
                    c = conn.recv(4 - len(hdr))
                    if not c:
                        return
                    hdr += c
                (ln,) = struct.unpack("<I", hdr)
                data = b""
                while len(data) < ln:
                    c = conn.recv(ln - len(data))
                    if not c:
                        err.append("short AU")
                        return
                    data += c
                frames.append(data)
        except Exception as exc:  # noqa: BLE001
            err.append(str(exc))
        finally:
            try:
                conn.close()
            except Exception:
                pass

    th = threading.Thread(target=server, daemon=True)
    th.start()
    a.host, a.port = "127.0.0.1", port
    n = send_stream(a)
    th.join(timeout=5)
    srv.close()

    if err:
        print("self-test error:", err[0], file=sys.stderr)
        return 1
    if n < 3 or len(frames) < 3:
        print(f"self-test: too few frames ({n}/{len(frames)})", file=sys.stderr)
        return 1
    for i, au in enumerate(frames):
        if not (au.startswith(b"\x00\x00\x00\x01") or au.startswith(b"\x00\x00\x01")):
            print(f"self-test: AU {i} lacks an Annex-B start code", file=sys.stderr)
            return 1
        sc = 4 if au.startswith(b"\x00\x00\x00\x01") else 3
        nal = au[sc] & 0x1F
        if nal not in (5, 7, 8, 9):
            print(f"self-test: AU {i} unexpected NAL type {nal}", file=sys.stderr)
            return 1
    first = frames[0]
    fsc = 4 if first.startswith(b"\x00\x00\x00\x01") else 3
    print(f"pc_display self-test: OK ({len(frames)} AUs, "
          f"first NAL type {first[fsc] & 0x1F})")
    return 0


def _self_test_bitrate(a) -> int:
    import tempfile
    port = a.port
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(1)
    srv.settimeout(20)
    frames = []
    err = []

    def server():
        conn = None
        try:
            conn, _ = srv.accept()
            conn.settimeout(20)
            while True:
                hdr = b""
                while len(hdr) < 4:
                    c = conn.recv(4 - len(hdr))
                    if not c:
                        return
                    hdr += c
                (ln,) = struct.unpack("<I", hdr)
                data = b""
                while len(data) < ln:
                    c = conn.recv(ln - len(data))
                    if not c:
                        return
                    data += c
                frames.append(data)
        except Exception as exc:  # noqa: BLE001
            err.append(str(exc))
        finally:
            if conn:
                try:
                    conn.close()
                except Exception:
                    pass

    th = threading.Thread(target=server, daemon=True)
    th.start()

    path = os.path.join(tempfile.gettempdir(), "odji_bitrate_test")
    with open(path, "w", encoding="utf-8") as f:
        f.write("30000000")
    a.host, a.port = "127.0.0.1", port
    a.bitrate = 30_000_000
    a.bitrate_file = path
    a.size = "320x180"
    a.fps = 15
    a.duration = 2

    def changer():
        time.sleep(0.7)
        with open(path, "w", encoding="utf-8") as f:
            f.write("5000000")

    threading.Thread(target=changer, daemon=True).start()
    n = send_stream(a)
    th.join(timeout=5)
    srv.close()

    if err:
        print("bitrate self-test error:", err[0], file=sys.stderr)
        return 1
    if getattr(a, "generations", 0) < 2:
        print("bitrate self-test: no encoder restart", file=sys.stderr)
        return 1
    if n < 3 or len(frames) < 3:
        print(f"bitrate self-test: too few AUs ({n}/{len(frames)})",
              file=sys.stderr)
        return 1
    print(f"pc_display bitrate self-test: OK ({n} AUs, "
          f"{a.generations} encoder runs)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="PC -> N3 H.264 sender")
    ap.add_argument("--source", choices=["test", "screen", "file"], default="test")
    ap.add_argument("--file")
    ap.add_argument("--host", default="192.0.2.2")
    ap.add_argument("--port", type=int, default=5572)
    ap.add_argument("--size", default="1920x1080")
    ap.add_argument("--fps", type=int, default=60)
    ap.add_argument("--bitrate", type=int, default=30_000_000)
    ap.add_argument("--bitrate-file",
                    help="poll this file (bps) and restart the encoder on change")
    ap.add_argument("--duration", type=float, default=0)
    ap.add_argument("--codec", choices=["h264", "h265"], default="h264")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.source == "file" and not a.file:
        ap.error("--source file needs --file")
    if a.self_test:
        a.port = 15572
        a.size = "640x360"
        a.fps = 30
        a.duration = 2
        rc = _self_test(a)
        if rc:
            return rc
        a.port = 15573
        return _self_test_bitrate(a)
    return 0 if send_stream(a) else 1


if __name__ == "__main__":
    raise SystemExit(main())
