#!/usr/bin/env python3
"""mod_toggle.py — manage the loader's device-side enabled/ markers.

The loader loads only mods that have <state>/enabled/<so> when that directory
exists; without the directory every mod loads. This tool lists the mods in a
mods directory, enables/disables one, or switches all on/off. It never touches
/system.

Examples:
  python3 mods/host/mod_toggle.py --list
  python3 mods/host/mod_toggle.py --disable mod_buzzer_mute.so
  python3 mods/host/mod_toggle.py --enable mod_buzzer_mute.so
  python3 mods/host/mod_toggle.py --all-on
  python3 mods/host/mod_toggle.py --all-off
  python3 mods/host/mod_toggle.py --self-test

MIT, original code.
"""
from __future__ import annotations

import argparse
import subprocess
import sys

DEV_STATE = "/data/local/tmp/odji"
DEFAULT_MODS = "/data/local/tmp/odji/mods"


def adb(*args: str, serial=None, timeout=30):
    cmd = ["adb"] + (["-s", serial] if serial else []) + list(args)
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return r.returncode, (r.stdout + r.stderr)


def shell(cmd: str, serial=None, timeout=30):
    rc, out = adb("shell", cmd, serial=serial, timeout=timeout)
    return out.strip()


def enabled_dir(state=DEV_STATE) -> str:
    return f"{state}/enabled"


def list_so(mods_dir=DEFAULT_MODS, serial=None):
    out = shell(f"ls {mods_dir}/*.so 2>/dev/null", serial=serial)
    return [line.rsplit("/", 1)[-1] for line in out.splitlines() if line.strip()]


def marker_state(state, mods_dir, serial=None):
    """Return (has_enabled_dir, {so: bool})."""
    has_dir = shell(f"test -d {enabled_dir(state)} && echo yes || echo no",
                    serial=serial) == "yes"
    mods = list_so(mods_dir, serial=serial)
    if not has_dir:
        return False, {m: True for m in mods}
    state_map = {}
    for m in mods:
        on = shell(f"test -e {enabled_dir(state)}/{m} && echo yes || echo no",
                   serial=serial) == "yes"
        state_map[m] = on
    return True, state_map


def set_one(state, mods_dir, name, on, serial=None):
    """Enable/disable one mod, keeping the others as they are.

    If enabled/ does not exist yet, disabling one must first materialise the
    markers for every other mod so the semantics stay "only listed mods load".
    """
    has_dir, state_map = marker_state(state, mods_dir, serial=serial)
    if not has_dir and not on:
        shell(f"mkdir -p {enabled_dir(state)}", serial=serial)
        for m in state_map:
            if m != name:
                shell(f"touch {enabled_dir(state)}/{m}", serial=serial)
    if on:
        shell(f"mkdir -p {enabled_dir(state)}; touch {enabled_dir(state)}/{name}",
              serial=serial)
    else:
        shell(f"rm -f {enabled_dir(state)}/{name}", serial=serial)


def all_on(state, serial=None):
    shell(f"rm -rf {enabled_dir(state)}", serial=serial)


def all_off(state, serial=None):
    shell(f"rm -rf {enabled_dir(state)}; mkdir -p {enabled_dir(state)}",
          serial=serial)


def _self_test():
    calls = []

    def fake_shell(cmd, serial=None, timeout=30):
        calls.append(cmd)
        if cmd.startswith("ls "):
            return "/tmp/mods/a.so\n/tmp/mods/b.so"
        if "test -d" in cmd:
            return "no"          # first: no enabled dir
        if "test -e" in cmd:
            return "no"
        return ""

    global shell
    real = shell
    shell = fake_shell
    try:
        assert list_so() == ["a.so", "b.so"], list_so()
        has, m = marker_state("/tmp/st", "/tmp/mods")
        assert has is False and m == {"a.so": True, "b.so": True}, (has, m)
        calls.clear()
        set_one("/tmp/st", "/tmp/mods", "a.so", False)
        assert any("mkdir -p /tmp/st/enabled" in c for c in calls), calls
        assert any("touch /tmp/st/enabled/b.so" in c for c in calls), calls
        assert any("rm -f /tmp/st/enabled/a.so" in c for c in calls), calls
        calls.clear()
        set_one("/tmp/st", "/tmp/mods", "b.so", True)
        assert any("touch /tmp/st/enabled/b.so" in c for c in calls), calls
        calls.clear()
        all_on("/tmp/st")
        assert any("rm -rf /tmp/st/enabled" in c for c in calls), calls
        calls.clear()
        all_off("/tmp/st")
        assert any("mkdir -p /tmp/st/enabled" in c for c in calls), calls
    finally:
        shell = real
    print("mod_toggle self-test: OK (list/state/set/all)")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", default=None)
    ap.add_argument("--state", default=DEV_STATE)
    ap.add_argument("--mods-dir", default=DEFAULT_MODS)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--enable", metavar="SO")
    ap.add_argument("--disable", metavar="SO")
    ap.add_argument("--all-on", action="store_true")
    ap.add_argument("--all-off", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()

    if a.self_test:
        return _self_test()

    if a.all_on:
        all_on(a.state, a.serial)
        print("all mods enabled (enabled/ removed)")
        return 0
    if a.all_off:
        all_off(a.state, a.serial)
        print("all mods disabled (empty enabled/)")
        return 0
    if a.enable:
        set_one(a.state, a.mods_dir, a.enable, True, a.serial)
        print(f"enabled {a.enable}")
        return 0
    if a.disable:
        set_one(a.state, a.mods_dir, a.disable, False, a.serial)
        print(f"disabled {a.disable}")
        return 0

    has, m = marker_state(a.state, a.mods_dir, a.serial)
    if not has:
        print(f"{a.mods_dir}: enabled/ absent -> all mods load")
    for name, on in sorted(m.items()):
        print(f"{'on ' if on else 'off'} {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
