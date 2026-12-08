#!/usr/bin/env python3
"""Convert a raw ARGB/BGRA dmabuf dump (capture-N.argb) to PNG.

The capture mod writes the live 1920x1080 ARGB surface as-is. On little-endian
ARM the uint32 ARGB value lands in memory as B,G,R,A, so the default raw mode
is BGRA. Use --format argb if your build stores R,G,B,A.

  capture_pack.py --raw capture-0.argb --out capture.png
  capture_pack.py --meta capture.meta --raw capture-0.argb --out capture.png
  capture_pack.py --self-test
"""
import argparse
import os
import sys
from pathlib import Path


def _pil():
    from PIL import Image
    return Image


def read_meta(path):
    meta = {}
    for line in Path(path).read_text().splitlines():
        key, _, val = line.partition("=")
        if key.strip():
            meta[key.strip()] = val.strip()
    return meta


def convert(raw, out, width, height, stride, fmt):
    Image = _pil()
    data = Path(raw).read_bytes()
    need = stride * height * 4
    if len(data) < need:
        raise SystemExit(f"{raw}: {len(data)} bytes, need {need}")
    rawmode = "BGRA" if fmt == "bgra" else "RGBA"
    im = Image.frombytes("RGBA", (width, height), data[:need], "raw",
                         rawmode, stride * 4, 1)
    im.save(out)
    return out


def self_test():
    Image = _pil()
    import tempfile

    w = h = 2
    # BGRA byte order: red, green, blue, white
    px = [(0, 0, 255, 255), (0, 255, 0, 255),
          (255, 0, 0, 255), (255, 255, 255, 255)]
    buf = b"".join(bytes(p) for p in px)
    with tempfile.TemporaryDirectory() as d:
        raw = os.path.join(d, "x.argb")
        png = os.path.join(d, "x.png")
        Path(raw).write_bytes(buf)
        convert(raw, png, w, h, w, "bgra")
        im = Image.open(png).convert("RGBA")
        got = im.tobytes()
        want = bytes(c for p in [(255, 0, 0, 255), (0, 255, 0, 255),
                                 (0, 0, 255, 255), (255, 255, 255, 255)]
                     for c in p)
        if got != want:
            raise SystemExit(f"self-test FAIL: {got!r} != {want!r}")
    print("capture_pack self-test: OK (BGRA -> RGBA PNG)")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--raw", help="capture-N.argb")
    ap.add_argument("--out", help="output PNG")
    ap.add_argument("--meta", help="capture.meta (width/height/stride/format)")
    ap.add_argument("--width", type=int, default=1920)
    ap.add_argument("--height", type=int, default=1080)
    ap.add_argument("--stride", type=int, default=1920)
    ap.add_argument("--format", choices=("bgra", "argb"), default="bgra")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()

    if args.self_test:
        return self_test()
    if not args.raw or not args.out:
        ap.error("--raw and --out are required (or --self-test)")

    if args.meta:
        meta = read_meta(args.meta)
        args.width = int(meta.get("width", args.width))
        args.height = int(meta.get("height", args.height))
        args.stride = int(meta.get("stride", args.stride))
        args.format = meta.get("format", args.format)
        if args.format not in ("bgra", "argb"):
            args.format = "bgra"

    out = convert(args.raw, args.out, args.width, args.height, args.stride,
                  args.format)
    print(f"capture_pack: {args.raw} -> {out} "
          f"({args.width}x{args.height} {args.format})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
