#!/usr/bin/env python3
"""hdvt_channel.py — host helper for the hdvt-channel mod (own hardware only).

Writes one command line to /data/local/tmp/odji/hdvt-channel.cmd (atomically)
and tails the mod's log. Read-only `--tail` needs no confirmation; commands that
write the cmd file require --yes --i-own-this-device.

The mod itself is read-only unless the command is `seed*`; seeding changes the
in-memory channel list inside dji_glasses (no DUML, no TX). See
mods/mods/hdvt-channel/README.md.

Examples:
    python3 mods/host/hdvt_channel.py --tail
    python3 mods/host/hdvt_channel.py --list --yes --i-own-this-device
    python3 mods/host/hdvt_channel.py --seed58 --yes --i-own-this-device
    python3 mods/host/hdvt_channel.py --seed 2584,2619,2653 --yes --i-own-this-device
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import time

STATE = "/data/local/tmp/odji"
CMDFILE = f"{STATE}/hdvt-channel.cmd"
LOGFILE = f"{STATE}/hdvt-channel.log"

SEED_RE = re.compile(r"[0-9a-fA-Fx, ]+")


def adb(*args: str, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(["adb", *args], capture_output=True, text=True,
                          check=check)


def require_device() -> None:
    r = adb("get-state", check=False)
    if r.returncode != 0 or "device" not in r.stdout:
        sys.exit("no device (adb get-state != device)")
    r = adb("shell", "id -u", check=False)
    uid = r.stdout.strip()
    if uid != "0":
        sys.exit(f"adb shell is uid {uid!r}, not 0 — root adb is required")


def tail(n: int) -> None:
    r = adb("shell", f"tail -n {n} {LOGFILE} 2>/dev/null", check=False)
    sys.stdout.write(r.stdout or "(no log yet)\n")


def valid(command: str) -> bool:
    if command in ("list", "seed58", "clear"):
        return True
    if command.startswith("seed "):
        return bool(SEED_RE.fullmatch(command[5:]))
    return False


def send(command: str, dry: bool) -> None:
    if not valid(command):
        sys.exit(f"refusing suspicious command: {command!r}")
    shell = (f"mkdir -p {STATE}; printf '%s\\n' '{command}' > {CMDFILE}.tmp "
             f"&& mv {CMDFILE}.tmp {CMDFILE}")
    if dry:
        print(f"adb shell {shell!r}")
        return
    adb("shell", shell)
    time.sleep(1.2)
    tail(30)


def main() -> int:
    ap = argparse.ArgumentParser(description="hdvt-channel host helper")
    ap.add_argument("--tail", type=int, default=None, metavar="N",
                    help="print the last N log lines (no write)")
    ap.add_argument("--list", action="store_true", help="log the current list")
    ap.add_argument("--seed58", action="store_true", help="seed the 5.8 GHz plan")
    ap.add_argument("--seed", metavar="NFS", help="seed comma-separated NFs")
    ap.add_argument("--clear", action="store_true", help="set count = 0")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--yes", action="store_true")
    ap.add_argument("--i-own-this-device", action="store_true")
    a = ap.parse_args()

    if a.tail is not None:
        require_device()
        tail(a.tail)
        return 0

    commands = []
    if a.list:
        commands.append("list")
    if a.seed58:
        commands.append("seed58")
    if a.seed:
        commands.append(f"seed {a.seed}")
    if a.clear:
        commands.append("clear")
    if not commands:
        ap.print_help()
        return 2
    if not (a.yes and a.i_own_this_device):
        sys.exit("writing the cmd file requires --yes --i-own-this-device")

    require_device()
    for c in commands:
        send(c, a.dry_run)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
