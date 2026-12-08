#!/usr/bin/env python3
"""pc_bitrate.py — change the PC→goggles encoder bitrate while it is running.

`pc_display.py --bitrate-file PATH` polls PATH (bps) and restarts the ffmpeg
encoder with the new bitrate when the value changes; the TCP connection stays
open, so the goggles sees a new SPS/PPS + IDR and continues.

Examples:
  python3 mods/host/pc_display.py --source screen --bitrate-file /tmp/odji_pc_bitrate
  python3 mods/host/pc_bitrate.py --kbps 12000   # -> /tmp/odji_pc_bitrate
  python3 mods/host/pc_bitrate.py --show

MIT, original code.
"""
from __future__ import annotations

import argparse
import os
import sys
import tempfile

DEFAULT_FILE = os.path.join(tempfile.gettempdir(), "odji_pc_bitrate")


def to_bps(value: int, unit: str) -> int:
    if unit == "kbps":
        return int(value) * 1000
    return int(value)


def write_bitrate(path: str, bps: int) -> int:
    bps = max(1, int(bps))
    with open(path, "w", encoding="utf-8") as f:
        f.write(str(bps))
    return bps


def read_bitrate(path: str):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return int(f.read().strip())
    except Exception:
        return None


def _self_test() -> int:
    path = os.path.join(tempfile.gettempdir(), "odji_bitrate_selftest")
    assert to_bps(10000, "kbps") == 10_000_000
    assert to_bps(30_000_000, "bps") == 30_000_000
    assert write_bitrate(path, to_bps(10000, "kbps")) == 10_000_000
    assert read_bitrate(path) == 10_000_000
    assert write_bitrate(path, 0) == 1  # clamped
    os.unlink(path)
    print("pc_bitrate self-test: OK (kbps -> bps, write/read, clamp)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="PC bitrate control file")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--bps", type=int)
    g.add_argument("--kbps", type=int)
    ap.add_argument("--file", default=DEFAULT_FILE)
    ap.add_argument("--show", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()

    if a.self_test:
        return _self_test()
    if a.show:
        v = read_bitrate(a.file)
        print(f"{a.file}: {v if v is not None else 'unset'}")
        return 0
    if a.bps is None and a.kbps is None:
        ap.error("pass --bps, --kbps or --show")
    bps = to_bps(a.kbps if a.kbps is not None else a.bps,
                 "kbps" if a.kbps is not None else "bps")
    write_bitrate(a.file, bps)
    print(f"{a.file}: {bps} bps")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
