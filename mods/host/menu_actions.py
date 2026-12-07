#!/usr/bin/env python3
"""menu_actions.py — execute the ODJI menu row's /data/local/tmp/odji/menu.cmd.

The menu-inject mod's ODJI row writes a one-line command (currently `open`) to
menu.cmd. This host daemon polls that file, runs the matching action on the
device and removes the command. It turns the single menu row into a small
action hub without touching the device menu layout.

Actions:
  open / on            touch overlay-on
  close / off          remove overlay-on
  capture / screenshot touch capture-on (mod_capture)
  status / health      print overlay-health + frames + capture.state
  overlay-toggle       touch or remove overlay-on
  analog / analog-on   touch analog-on (ODJI analog settings menu)
  analog-off           remove analog-on
  analog-toggle        toggle analog-on

Examples:
  python3 mods/host/menu_actions.py --once
  python3 mods/host/menu_actions.py --interval 1
  python3 mods/host/menu_actions.py --send capture
  python3 mods/host/menu_actions.py --self-test

MIT, original code.
"""
from __future__ import annotations

import argparse
import subprocess
import sys
import time

DEV_STATE = "/data/local/tmp/odji"
CMD = f"{DEV_STATE}/menu.cmd"
OVERLAY = f"{DEV_STATE}/overlay-on"
CAPTURE = f"{DEV_STATE}/capture-on"
ANALOG = f"{DEV_STATE}/analog-on"


def adb(*args: str, serial=None, timeout=30):
    cmd = ["adb"] + (["-s", serial] if serial else []) + list(args)
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return r.returncode, (r.stdout + r.stderr)


def shell(cmd: str, serial=None, timeout=30):
    rc, out = adb("shell", cmd, serial=serial, timeout=timeout)
    return out.strip()


def classify(cmd: str):
    """Map a menu command to a canonical action name (or None)."""
    c = (cmd or "").strip().lower()
    if c in ("open", "on", "overlay-on", "show"):
        return "open"
    if c in ("close", "off", "overlay-off", "hide"):
        return "close"
    if c in ("capture", "screenshot", "shot"):
        return "capture"
    if c in ("status", "health"):
        return "status"
    if c in ("overlay-toggle", "toggle"):
        return "overlay-toggle"
    if c in ("analog", "analog-on", "analog-open"):
        return "analog"
    if c in ("analog-off", "analog-close"):
        return "analog-off"
    if c in ("analog-toggle",):
        return "analog-toggle"
    return None


def dispatch(cmd: str, serial=None):
    """Run one command. Returns 0 ok, 2 unknown."""
    action = classify(cmd)
    if not action:
        print(f"menu: unknown command {cmd!r}", file=sys.stderr)
        return 2
    if action == "open":
        shell(f"touch {OVERLAY}", serial=serial)
    elif action == "close":
        shell(f"rm -f {OVERLAY}", serial=serial)
    elif action == "capture":
        shell(f"touch {CAPTURE}", serial=serial)
    elif action == "overlay-toggle":
        # one round-trip: toggle based on the device's current state
        state = shell(f"test -e {OVERLAY} && echo on || echo off", serial=serial)
        shell(f"{'rm -f' if state == 'on' else 'touch'} {OVERLAY}", serial=serial)
    elif action == "analog":
        shell(f"touch {ANALOG}", serial=serial)
    elif action == "analog-off":
        shell(f"rm -f {ANALOG}", serial=serial)
    elif action == "analog-toggle":
        state = shell(f"test -e {ANALOG} && echo on || echo off", serial=serial)
        shell(f"{'rm -f' if state == 'on' else 'touch'} {ANALOG}", serial=serial)
    elif action == "status":
        print(shell(f"cat {DEV_STATE}/overlay-health 2>/dev/null; "
                    f"cat {DEV_STATE}/frames 2>/dev/null; "
                    f"cat {DEV_STATE}/capture.state 2>/dev/null",
                    serial=serial))
    print(f"menu: {cmd.strip()} -> {action}")
    return 0


def read_cmd(serial=None):
    return shell(f"cat {CMD} 2>/dev/null", serial=serial)


def consume(serial=None):
    shell(f"rm -f {CMD}", serial=serial)


def _self_test():
    calls = []

    def fake_shell(cmd, serial=None, timeout=30):
        calls.append(cmd)
        if "test -e" in cmd:
            return "off"
        if "overlay-health" in cmd:
            return "frames=1 health=1"
        return ""

    global shell
    real = shell
    shell = fake_shell
    try:
        assert classify("open") == "open"
        assert classify("OFF") == "close"
        assert classify("screenshot") == "capture"
        assert classify("analog") == "analog"
        assert classify("analog-off") == "analog-off"
        assert classify("analog-toggle") == "analog-toggle"
        assert classify("nope") is None
        assert dispatch("open") == 0
        assert any(f"touch {OVERLAY}" in c for c in calls), calls
        calls.clear()
        assert dispatch("analog") == 0
        assert any(f"touch {ANALOG}" in c for c in calls), calls
        calls.clear()
        assert dispatch("analog-off") == 0
        assert any(f"rm -f {ANALOG}" in c for c in calls), calls
        calls.clear()
        assert dispatch("close") == 0
        assert any(f"rm -f {OVERLAY}" in c for c in calls), calls
        calls.clear()
        assert dispatch("capture") == 0
        assert any(f"touch {CAPTURE}" in c for c in calls), calls
        calls.clear()
        assert dispatch("toggle") == 0
        assert any("test -e" in c for c in calls), calls
        assert any(f"touch {OVERLAY}" in c for c in calls), calls
        calls.clear()
        assert dispatch("status") == 0
        assert any("overlay-health" in c for c in calls), calls
        assert dispatch("bogus") == 2
    finally:
        shell = real
    print("menu_actions self-test: OK (classify + dispatch)")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", default=None)
    ap.add_argument("--interval", type=float, default=1.0)
    ap.add_argument("--once", action="store_true")
    ap.add_argument("--send", metavar="CMD", help="write a command to the device")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()

    if a.self_test:
        return _self_test()

    if a.send:
        shell(f"mkdir -p {DEV_STATE}; printf '%s\\n' {a.send!r} > {CMD}",
              serial=a.serial)
        print(f"sent {a.send!r} -> {CMD}")
        if not a.once:
            return 0

    while True:
        cmd = read_cmd(a.serial)
        if cmd:
            dispatch(cmd, a.serial)
            consume(a.serial)
        if a.once:
            return 0
        time.sleep(a.interval)


if __name__ == "__main__":
    sys.exit(main())
