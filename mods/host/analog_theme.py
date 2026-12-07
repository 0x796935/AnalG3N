#!/usr/bin/env python3
"""analog_theme.py — theme helper for the ODJI analog-menu mod.

  --gradient OUT.ppm [--w 96 --h 67]   write a DJI-dark gradient PPM (P6)
  --check theme.json                   validate keys/colors/panel
  --convert IN.(png|jpg|ppm) OUT.ppm   convert to P6 PPM (needs Pillow)
  --install DIR                        copy a theme dir to
                                       /data/local/tmp/odji/themes/<name>/
                                       (adb; requires a connected device)
  --new NAME [--base dji-dark] [--out DIR]
                                       scaffold DIR/<slug>/theme.json + bg.ppm
                                       from an installed palette

The mod loads P6 PPM only; keep images small (the panel is 1200x840 and the
image is scaled nearest-neighbour). 96x67 is plenty for a soft gradient.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys

COLOR = re.compile(r"^#[0-9A-Fa-f]{6}$")
REQUIRED_NUM = ("bg_alpha", "font_scale")
PANEL_KEYS = ("x", "y", "w", "h")


def gradient(path: str, w: int = 96, h: int = 67) -> None:
    rows = []
    for y in range(h):
        t = y / (h - 1)
        row = bytearray()
        for x in range(w):
            u = x / (w - 1)
            r = int(10 + 10 * t + 4 * u)
            g = int(14 + 16 * t + 10 * u)
            b = int(18 + 22 * t + 14 * u)
            dx, dy = u - 0.85, t - 0.05
            glow = max(0.0, 1.0 - (dx * dx + dy * dy) * 18)
            r, g, b = r, int(g + 50 * glow), int(b + 44 * glow)
            dx, dy = u - 0.10, t - 0.95
            glow = max(0.0, 1.0 - (dx * dx + dy * dy) * 22)
            r, g, b = int(r + 36 * glow), int(g + 14 * glow), b
            row += bytes((min(255, r), min(255, g), min(255, b)))
        rows.append(bytes(row))
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h))
        f.write(b"".join(rows))
    print(f"wrote {path} ({w}x{h}, {os.path.getsize(path)} B)")


def _srgb(c: float) -> float:
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def _lum(hex_color: str) -> float:
    r, g, b = (int(hex_color[i:i + 2], 16) / 255 for i in (1, 3, 5))
    return 0.2126 * _srgb(r) + 0.7152 * _srgb(g) + 0.0722 * _srgb(b)


def contrast(a: str, b: str) -> float:
    la, lb = _lum(a), _lum(b)
    hi, lo = max(la, lb), min(la, lb)
    return (hi + 0.05) / (lo + 0.05)


def check(path: str) -> int:
    try:
        theme = json.load(open(path))
    except Exception as exc:  # noqa: BLE001
        print(f"FAIL: {path}: {exc}", file=sys.stderr)
        return 1
    errs = []
    warns = []
    role_keys = ("text", "data", "accent", "ground", "quiet", "border", "line")
    legacy_keys = ("bg", "dim", "accent2")
    for key in role_keys + legacy_keys:
        v = theme.get(key)
        if v is not None and not (isinstance(v, str) and COLOR.match(v)):
            errs.append(f"{key}: expected #RRGGBB, got {v!r}")
    for key in REQUIRED_NUM:
        if key in theme and not isinstance(theme[key], int):
            errs.append(f"{key}: expected int, got {theme[key]!r}")
    panel = theme.get("panel", {})
    if panel and not isinstance(panel, dict):
        errs.append("panel: expected object")
    else:
        for key in PANEL_KEYS:
            if key in panel and not isinstance(panel[key], int):
                errs.append(f"panel.{key}: expected int")
    bg = theme.get("background_image")
    if bg:
        if os.path.isabs(bg):
            errs.append("background_image must be relative to the theme dir")
        else:
            p = os.path.join(os.path.dirname(path), bg)
            if not os.path.exists(p):
                errs.append(f"background_image missing: {p}")
            elif open(p, "rb").read(2) != b"P6":
                errs.append(f"background_image is not P6 PPM: {p}")

    # role contrast against the ground (the panel backdrop)
    ground = theme.get("ground") or theme.get("bg")
    if ground and COLOR.match(str(ground)):
        thresholds = {"text": 4.5, "data": 3.0, "accent": 3.0, "quiet": 2.0}
        for key, need in thresholds.items():
            c = theme.get(key)
            if c and COLOR.match(str(c)):
                r = contrast(c, ground)
                if r < need:
                    warns.append(f"{key}/ground contrast {r:.1f} < {need}")

    if errs:
        for e in errs:
            print(f"FAIL: {e}", file=sys.stderr)
        return 1
    for w in warns:
        print(f"warn: {w}", file=sys.stderr)
    print(f"OK: {path} ({theme.get('name', '?')})")
    return 0


THEME_ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                         "..", "mods", "analog-menu", "themes")


def _slug(name: str) -> str:
    s = re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-")
    return s or "theme"


def new_theme(name: str, base: str, out: str) -> int:
    base_json = os.path.join(THEME_ROOT, base, "theme.json")
    if not os.path.exists(base_json):
        print(f"FAIL: base theme not found: {base_json}", file=sys.stderr)
        return 1
    slug = _slug(name)
    dst = os.path.join(out, slug)
    if os.path.exists(dst):
        print(f"FAIL: {dst} already exists", file=sys.stderr)
        return 1
    theme = json.load(open(base_json))
    theme["name"] = name
    theme["background_image"] = "bg.ppm"
    os.makedirs(dst)
    with open(os.path.join(dst, "theme.json"), "w") as f:
        json.dump(theme, f, indent=2)
        f.write("\n")
    gradient(os.path.join(dst, "bg.ppm"))
    print(f"created {dst}/theme.json + bg.ppm (base {base})")
    print(f"edit the colours/panel, then: "
          f"python3 {os.path.basename(__file__)} --check {dst}/theme.json")
    return 0


def convert(src: str, dst: str) -> int:
    try:
        from PIL import Image  # type: ignore
    except ImportError:
        print("Pillow not installed; use ImageMagick or write PPM yourself",
              file=sys.stderr)
        return 1
    img = Image.open(src).convert("RGB")
    with open(dst, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % img.size)
        f.write(img.tobytes())
    print(f"wrote {dst} ({img.size[0]}x{img.size[1]})")
    return 0


def install(theme_dir: str) -> int:
    name = os.path.basename(os.path.normpath(theme_dir))
    if not os.path.exists(os.path.join(theme_dir, "theme.json")):
        print(f"FAIL: {theme_dir}/theme.json missing", file=sys.stderr)
        return 1
    if check(os.path.join(theme_dir, "theme.json")) != 0:
        return 1
    dst = f"/data/local/tmp/odji/themes/{name}"
    subprocess.run(["adb", "shell", "mkdir", "-p", dst], check=True)
    subprocess.run(["adb", "push", theme_dir + "/.", dst], check=True)
    print(f"installed -> {dst}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--gradient", metavar="OUT.ppm")
    ap.add_argument("--w", type=int, default=96)
    ap.add_argument("--h", type=int, default=67)
    ap.add_argument("--check", metavar="theme.json")
    ap.add_argument("--convert", nargs=2, metavar=("IN", "OUT.ppm"))
    ap.add_argument("--install", metavar="THEME_DIR")
    ap.add_argument("--new", metavar="NAME")
    ap.add_argument("--base", default="dji-dark")
    ap.add_argument("--out", default=THEME_ROOT)
    args = ap.parse_args()
    if args.gradient:
        gradient(args.gradient, args.w, args.h)
        return 0
    if args.check:
        return check(args.check)
    if args.convert:
        return convert(*args.convert)
    if args.install:
        return install(args.install)
    if args.new:
        return new_theme(args.new, args.base, args.out)
    ap.print_help()
    return 1


if __name__ == "__main__":
    sys.exit(main())
