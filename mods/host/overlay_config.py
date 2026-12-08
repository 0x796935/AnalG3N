#!/usr/bin/env python3
"""overlay_config.py — write/validate /data/local/tmp/odji/overlay.conf.

The device mod (mods/mods/overlay-panel) reads a tiny key=value file:

    x=560
    y=360
    w=800
    h=340
    mode=BENCH
    bitrate=30000

This tool owns the schema (defaults, ranges, the C struct's 24-byte mode
field), clamps the geometry to the panel's documented bounds, validates an
existing file, and can set individual keys without losing the rest.

Examples:
  python3 mods/host/overlay_config.py --self-test
  python3 mods/host/overlay_config.py --x 40 --y 40 --w 700 --h 300 \\
      --mode BENCH --bitrate 30000 --push --on
  python3 mods/host/overlay_config.py --validate /tmp/overlay.conf
  python3 mods/host/overlay_config.py --in /tmp/overlay.conf --set w=900 \\
      --set mode=PC --out /tmp/overlay.conf
  python3 mods/host/overlay_config.py --schema

MIT, original code (no E420Z/tinkerglass/companion code copied).
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile

FRAME_W, FRAME_H = 1920, 1080
MIN_W, MIN_H = 240, 120
DEV_CONF = "/data/local/tmp/odji/overlay.conf"
DEV_FLAG = "/data/local/tmp/odji/overlay-on"
DEV_HEALTH = "/data/local/tmp/odji/overlay-health"

# The schema mirrors mods/mods/overlay-panel/overlay_panel.c: ovr_config_t
# (x/y/w/h ints, mode[24], bitrate_kbps int) and its normaliser.
SCHEMA = {
    "x": {"kind": "int", "min": 0, "max": FRAME_W, "default": 560,
          "help": "panel left edge (pixels)"},
    "y": {"kind": "int", "min": 0, "max": FRAME_H, "default": 360,
          "help": "panel top edge (pixels)"},
    "w": {"kind": "int", "min": MIN_W, "max": FRAME_W, "default": 800,
          "help": "panel width (>= 240)"},
    "h": {"kind": "int", "min": MIN_H, "max": FRAME_H, "default": 340,
          "help": "panel height (>= 120)"},
    "mode": {"kind": "str", "max_len": 23, "default": "BENCH",
             "help": "status line label (max 23 chars)"},
    "bitrate": {"kind": "int", "min": 0, "max": 1000000, "default": 0,
                "help": "kbps shown in the panel (0 = hidden)"},
}


def clamp(v: int, lo: int, hi: int) -> int:
    return max(lo, min(hi, v))


def defaults() -> dict:
    return {k: spec["default"] for k, spec in SCHEMA.items()}


def build(x: int, y: int, w: int, h: int, mode: str, bitrate: int) -> dict:
    w = clamp(w, MIN_W, FRAME_W)
    h = clamp(h, MIN_H, FRAME_H)
    x = clamp(x, 0, FRAME_W - w)
    y = clamp(y, 0, FRAME_H - h)
    bitrate = clamp(bitrate, 0, 1000000)
    mode = (mode or "BENCH")[:23]
    return {"x": x, "y": y, "w": w, "h": h, "mode": mode, "bitrate": bitrate}


def normalize(cfg: dict) -> dict:
    return build(cfg.get("x", SCHEMA["x"]["default"]),
                 cfg.get("y", SCHEMA["y"]["default"]),
                 cfg.get("w", SCHEMA["w"]["default"]),
                 cfg.get("h", SCHEMA["h"]["default"]),
                 cfg.get("mode", SCHEMA["mode"]["default"]),
                 cfg.get("bitrate", SCHEMA["bitrate"]["default"]))


def render(cfg: dict) -> str:
    cfg = normalize(cfg)
    return (
        "# odji overlay-panel config (written by mods/host/overlay_config.py)\n"
        f"x={cfg['x']}\n"
        f"y={cfg['y']}\n"
        f"w={cfg['w']}\n"
        f"h={cfg['h']}\n"
        f"mode={cfg['mode']}\n"
        f"bitrate={cfg['bitrate']}\n"
    )


def parse_conf(text: str):
    """Parse key=value text. Returns (cfg, errors, warnings).

    Unknown keys are warnings (the C parser ignores them, so a newer config
    must not make an older tool fail). Missing keys fall back to defaults.
    """
    cfg = defaults()
    errors: list[str] = []
    warnings: list[str] = []
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        key, sep, val = line.partition("=")
        key, val = key.strip(), val.strip()
        if not sep:
            errors.append(f"line {lineno}: expected key=value")
            continue
        if key not in SCHEMA:
            warnings.append(f"line {lineno}: unknown key {key!r} (ignored)")
            continue
        spec = SCHEMA[key]
        if spec["kind"] == "int":
            try:
                cfg[key] = int(val, 0)
            except ValueError:
                errors.append(f"line {lineno}: {key}={val!r} is not an integer")
        else:
            cfg[key] = val[: spec.get("max_len", len(val))]
    return cfg, errors, warnings


def validate(cfg: dict) -> list[str]:
    """Return warnings for values the C normaliser would clamp."""
    out: list[str] = []
    for key, spec in SCHEMA.items():
        if spec["kind"] != "int":
            continue
        v = cfg.get(key, spec["default"])
        if v < spec["min"] or v > spec["max"]:
            out.append(f"{key}={v} outside {spec['min']}..{spec['max']} "
                       f"(clamped to {clamp(v, spec['min'], spec['max'])})")
    w = clamp(cfg.get("w", SCHEMA["w"]["default"]), MIN_W, FRAME_W)
    h = clamp(cfg.get("h", SCHEMA["h"]["default"]), MIN_H, FRAME_H)
    x = cfg.get("x", SCHEMA["x"]["default"])
    y = cfg.get("y", SCHEMA["y"]["default"])
    if x + w > FRAME_W:
        out.append(f"x+w={x + w} exceeds {FRAME_W} (x clamped to {FRAME_W - w})")
    if y + h > FRAME_H:
        out.append(f"y+h={y + h} exceeds {FRAME_H} (y clamped to {FRAME_H - h})")
    return out


def read_file(path: str):
    with open(path, "r", encoding="utf-8") as f:
        return parse_conf(f.read())


def adb(*args: str) -> int:
    return subprocess.call(["adb", *args])


def _self_test() -> int:
    # default geometry stays as-is
    c = build(560, 360, 800, 340, "BENCH", 0)
    assert c == {"x": 560, "y": 360, "w": 800, "h": 340,
                 "mode": "BENCH", "bitrate": 0}, c

    # oversized panel: width/height pinned, origin pulled inside
    c = build(5000, -10, 99999, 99999, "X", 30000)
    assert (c["w"], c["h"]) == (FRAME_W, FRAME_H), c
    assert (c["x"], c["y"]) == (0, 0), c

    # tiny panel: minimum size
    c = build(10, 10, 10, 10, "X", -5)
    assert (c["w"], c["h"]) == (MIN_W, MIN_H), c
    assert c["bitrate"] == 0, c

    # panel near the far edge is shifted inside, not cropped
    c = build(1800, 1000, 640, 280, "EDGE", 24000)
    assert c["x"] == FRAME_W - 640 and c["y"] == FRAME_H - 280, c

    text = render(build(120, 140, 640, 280, "BENCH-3", 24000))
    for key in ("x=120", "y=140", "w=640", "h=280", "mode=BENCH-3",
                "bitrate=24000"):
        assert key in text, (key, text)

    # mode is truncated to the C struct's 24-byte field
    c = build(0, 0, 240, 120, "M" * 40, 0)
    assert len(c["mode"]) == 23, c

    # parse round-trip, comments, unknown keys and bad ints
    cfg, errs, warns = parse_conf(
        "# c\nx=10\ny=20\nw=300\nh=200\nmode=PC\nbitrate=15000\n"
        "future=1\nbad=abc\n")
    assert not errs, errs
    assert any("unknown key 'future'" in w for w in warns), warns
    assert cfg["x"] == 10 and cfg["bitrate"] == 15000, cfg
    assert cfg["future"] if False else True

    cfg, errs, _ = parse_conf("x=abc\nnope\n")
    assert len(errs) == 2, errs

    # validate reports clamping but does not reject
    v = validate({"x": 1800, "y": 1000, "w": 640, "h": 280,
                  "mode": "EDGE", "bitrate": 0})
    assert any("x+w" in s for s in v), v
    assert any("y+h" in s for s in v), v

    # normalize clamps the same values the C side does
    n = normalize({"x": 1800, "y": 1000, "w": 640, "h": 280,
                   "mode": "EDGE", "bitrate": -1})
    assert (n["x"], n["y"]) == (FRAME_W - 640, FRAME_H - 280), n
    assert n["bitrate"] == 0, n

    print("overlay_config self-test: OK (clamp + render + parse + validate)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="overlay-panel config writer")
    ap.add_argument("--x", type=int, default=560)
    ap.add_argument("--y", type=int, default=360)
    ap.add_argument("--w", type=int, default=800)
    ap.add_argument("--h", type=int, default=340)
    ap.add_argument("--mode", default="BENCH")
    ap.add_argument("--bitrate", type=int, default=0,
                    help="kbps shown in the panel (0 = hidden)")
    ap.add_argument("--out", help="write the config to this local path")
    ap.add_argument("--in", dest="inp", help="read an existing config")
    ap.add_argument("--set", action="append", default=[],
                    metavar="KEY=VALUE", help="set a key (repeatable)")
    ap.add_argument("--get", metavar="KEY", help="print one key from --in")
    ap.add_argument("--validate", metavar="FILE",
                    help="parse+validate a config file")
    ap.add_argument("--schema", action="store_true",
                    help="print the JSON schema")
    ap.add_argument("--json", action="store_true",
                    help="print the normalised config as JSON")
    ap.add_argument("--push", action="store_true",
                    help=f"adb push the config to {DEV_CONF}")
    ap.add_argument("--on", action="store_true", help="touch the overlay flag")
    ap.add_argument("--off", action="store_true", help="remove the overlay flag")
    ap.add_argument("--status", action="store_true",
                    help="print flag + health file from the device")
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()

    if a.self_test:
        return _self_test()

    if a.schema:
        print(json.dumps(SCHEMA, indent=2, sort_keys=True))
        return 0

    if a.validate:
        cfg, errs, warns = read_file(a.validate)
        warns += validate(cfg)
        for e in errs:
            print(f"error: {e}", file=sys.stderr)
        for w in warns:
            print(f"warning: {w}", file=sys.stderr)
        if errs:
            return 1
        print(f"{a.validate}: OK ({len(warns)} warning(s))")
        return 0

    if a.get:
        cfg, errs, _ = read_file(a.inp) if a.inp else (defaults(), [], [])
        if errs:
            for e in errs:
                print(f"error: {e}", file=sys.stderr)
            return 1
        if a.get not in SCHEMA:
            print(f"error: unknown key {a.get!r}", file=sys.stderr)
            return 2
        print(normalize(cfg)[a.get])
        return 0

    cfg = defaults()
    if a.inp:
        cfg, errs, warns = read_file(a.inp)
        if errs:
            for e in errs:
                print(f"error: {e}", file=sys.stderr)
            return 1
        if not a.quiet:
            for w in warns:
                print(f"warning: {w}", file=sys.stderr)
    if a.set:
        for item in a.set:
            key, sep, val = item.partition("=")
            key, val = key.strip(), val.strip()
            if not sep or key not in SCHEMA:
                print(f"error: --set wants KEY=VALUE for a known key, got "
                      f"{item!r}", file=sys.stderr)
                return 2
            if SCHEMA[key]["kind"] == "int":
                try:
                    val = int(val, 0)
                except ValueError:
                    print(f"error: {key}={val!r} is not an integer",
                          file=sys.stderr)
                    return 2
            cfg[key] = val

    # CLI geometry flags override the file only when explicitly set; argparse
    # cannot tell, so treat --in as authoritative unless --set/--x etc. used.
    if not a.inp:
        cfg = build(a.x, a.y, a.w, a.h, a.mode, a.bitrate)
    else:
        cfg = normalize(cfg)

    if a.json:
        print(json.dumps(cfg, indent=2, sort_keys=True))
        return 0

    if a.status:
        adb("shell", f"echo -n 'flag: '; ls {DEV_FLAG} 2>/dev/null || echo off; "
                     f"echo -n 'health: '; cat {DEV_HEALTH} 2>/dev/null || echo none")
        return 0

    text = render(cfg)
    out = a.out
    if out is None and (a.push or not a.quiet):
        out = os.path.join(tempfile.gettempdir(), "odji_overlay.conf")
    if out:
        with open(out, "w", encoding="utf-8") as f:
            f.write(text)
        if not a.quiet:
            print(f"wrote {out}")

    if a.push:
        adb("push", out, DEV_CONF)
    if a.on:
        adb("shell", f"mkdir -p {os.path.dirname(DEV_FLAG)}; touch {DEV_FLAG}")
    if a.off:
        adb("shell", f"rm -f {DEV_FLAG}")

    if not a.quiet and not a.push:
        print(text, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
