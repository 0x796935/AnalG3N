#!/usr/bin/env python3
"""duss_capture.py — one-command dji_sys DUSS-probe capture + parse.

Stops dji_sys, starts it manually with the odji loader and mod_duss_probe.so,
waits for the 0x510003 link-state event, pulls duss-0x510003.bin, parses it
with duss_link_table.py, and restores dji_sys (init trigger) in a finally
block.

Safety: the default is --plan (print the steps, change nothing). Executing
requires --run --yes. dji_sys is the shutdown orchestrator; do this with the
device running and the owner present.

Examples:
  python3 mods/host/duss_capture.py --plan
  python3 mods/host/duss_capture.py --run --yes
  python3 mods/host/duss_capture.py --parse-only /tmp/duss-0x510003.bin
  python3 mods/host/duss_capture.py --self-test

MIT, original code.
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time

STATE = "/data/local/tmp/odji"
LOADER = f"{STATE}/libodji_loader.so"
PROBE = f"{STATE}/mods/mod_duss_probe.so"
LOG = f"{STATE}/duss-probe.log"
BIN = f"{STATE}/duss-0x510003.bin"
HERE = os.path.dirname(os.path.abspath(__file__))
PARSER = os.path.join(HERE, "duss_link_table.py")

TRIGGERS = {
    "dji_sys": ("dji.system_service", "ctl.stop"),
}


def adb(*args: str, serial=None, timeout=30):
    cmd = ["adb"] + (["-s", serial] if serial else []) + list(args)
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return r.returncode, (r.stdout + r.stderr)


def shell(cmd: str, serial=None, timeout=30):
    rc, out = adb("shell", cmd, serial=serial, timeout=timeout)
    return out.strip()


def plan(target="dji_sys"):
    prop, _ = TRIGGERS.get(target, ("dji.system_service", "ctl.stop"))
    return f"""DUSS capture plan (target={target})
  1. verify {LOADER} + {PROBE}
  2. verify {STATE}/preload.{target}.list contains mod_duss_probe.so
  3. setprop {prop} 0   (stop)
  4. killall -9 {target} (strays)
  5. LD_PRELOAD={LOADER} ODJI_DUSS_AUTOSTART=1 nohup /system/bin/{target} &
  6. wait for {LOG} to show 'hooked' + '0x510003' (O4 link must be on for a
     meaningful table; the event itself is periodic)
  7. adb pull {BIN} -> local, then duss_link_table.py --raw
  8. restore: killall -9 {target}; setprop {prop} 1

This stops the system service briefly. Run with --run --yes when ready."""


def _verify(serial):
    out = shell(f"ls {LOADER} {PROBE} {STATE}/preload.dji_sys.list", serial=serial)
    missing = [p for p in (LOADER, PROBE, f"{STATE}/preload.dji_sys.list")
               if p not in out]
    if missing:
        raise SystemExit(f"missing on device: {missing}\n{out}")
    listed = shell(f"cat {STATE}/preload.dji_sys.list", serial=serial)
    if "mod_duss_probe.so" not in listed:
        raise SystemExit(f"probe not in preload list: {listed!r}")


def _wait_for_capture(serial, timeout):
    deadline = time.monotonic() + timeout
    last = ""
    while time.monotonic() < deadline:
        last = shell(f"tail -20 {LOG} 2>/dev/null", serial=serial)
        if "hooked" in last and "0x510003" in last:
            return True, last
        time.sleep(1.0)
    return False, last


def run(serial=None, target="dji_sys", timeout=25.0):
    prop, _ = TRIGGERS.get(target, ("dji.system_service", "ctl.stop"))
    _verify(serial)
    print(f"stopping {target} ...")
    shell(f"setprop {prop} 0; sleep 1; killall -9 {target} 2>/dev/null; "
          f"sleep 1", serial=serial)
    try:
        print(f"starting {target} with the loader + probe ...")
        shell(f"rm -f {LOG} {BIN}; "
              f"ODJI_STATE_DIR={STATE} ODJI_MODS_DIR={STATE}/mods "
              f"LD_PRELOAD={LOADER} ODJI_DUSS_AUTOSTART=1 "
              f"nohup /system/bin/{target} >/data/local/tmp/{target}-duss.log "
              f"2>&1 &", serial=serial)
        ok, log = _wait_for_capture(serial, timeout)
        if not ok:
            print(f"no 0x510003 capture within {timeout:.0f}s. log tail:\n{log}")
            return 1
        local = os.path.join("/tmp", "duss-0x510003.bin")
        rc, out = adb("pull", BIN, local, serial=serial)
        if rc != 0:
            print(f"pull failed: {out}")
            return 1
        print(f"pulled {local}")
        subprocess.run([sys.executable, PARSER, "--raw", local])
        return 0
    finally:
        print(f"restoring {target} ...")
        shell(f"killall -9 {target} 2>/dev/null; sleep 1; setprop {prop} 1",
              serial=serial)


def _self_test():
    calls = []

    def fake_shell(cmd, serial=None, timeout=30):
        calls.append(cmd)
        if cmd.startswith("ls "):
            return f"{LOADER}\n{PROBE}\n{STATE}/preload.dji_sys.list"
        if "cat " in cmd and "preload" in cmd:
            return "mod_duss_probe.so"
        if "tail " in cmd:
            return "hooked duss_event_handle_one @ 1\n0x510003 from=0907/0000"
        return ""

    def fake_adb(*args, serial=None, timeout=30):
        calls.append(args)
        return 0, ""

    global shell, adb
    real_shell, real_adb = shell, adb
    shell, adb = fake_shell, fake_adb
    try:
        p = plan()
        for want in ("setprop dji.system_service 0", "setprop dji.system_service 1",
                     "duss_link_table.py"):
            assert want in p, want
        # _verify must accept the fake listing
        _verify(None)
        assert any(c.startswith("ls ") for c in calls), calls
        calls.clear()
        # run() should stop, start, and restore even when the parser is faked
        real_run = subprocess.run
        subprocess.run = lambda *a, **k: type("R", (), {"returncode": 0})()
        try:
            assert run(timeout=0.2) == 0
        finally:
            subprocess.run = real_run
        joined = "\n".join(str(c) for c in calls)
        for want in ("setprop dji.system_service 0", "LD_PRELOAD=",
                     "setprop dji.system_service 1"):
            assert want in joined, (want, joined)
    finally:
        shell, adb = real_shell, real_adb
    print("duss_capture self-test: OK (plan + stop/start/restore)")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", default=None)
    ap.add_argument("--target", default="dji_sys")
    ap.add_argument("--timeout", type=float, default=25.0)
    ap.add_argument("--plan", action="store_true")
    ap.add_argument("--run", action="store_true")
    ap.add_argument("--yes", action="store_true")
    ap.add_argument("--parse-only", metavar="BIN")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()

    if a.self_test:
        return _self_test()
    if a.parse_only:
        return subprocess.call([sys.executable, PARSER, "--raw", a.parse_only])
    if a.run:
        if not a.yes:
            print("refusing: --run needs --yes (dji_sys is the shutdown "
                  "orchestrator). Use --plan to review.")
            return 2
        return run(a.serial, a.target, a.timeout)
    print(plan(a.target))
    return 0


if __name__ == "__main__":
    sys.exit(main())
