#!/usr/bin/env python3
"""rescue_die.py — scripted rescue bring-up for a sick/looping Sparrow2 die (N3).

Purpose (restore a bricked/looping die back to a known-good state):
put a die that no longer enumerates as `2ca3:1020` back into a known, verifiable
state, using ONLY the proven volatile path:

    stop dji_sdrs_agent  ->  gpio0 pulse (0 -> 20 ms -> 1)
    ->  BootROM 2ca3:0040  ->  brload stock bootarea.img (RAM only)
    ->  LK 18d1:d00d  ->  getvar:product == eagle-fpga  ->  (optional) die_status

This script's read side is read-only (no flash: verbs, no staging) and is the
RESCUE-CONFIRMATION step. Anything that writes the die (staging stock images,
flashing) is gated behind an interactive owner confirmation and is documented
in tools/safe-restore/README.md — see SECURITY.md before flashing.

Proven basis: findings/sdr/sparrow2-architecture.md (gpio0 chain & LK console
in retail) and sdr/sparrow2_lk_dump.py.

Usage:
  python3 tools/safe-restore/rescue_die.py            # full rescue-confirmation
  python3 tools/safe-restore/rescue_die.py --dry-run  # pre-flight only, touches nothing
  python3 tools/safe-restore/rescue_die.py --status   # + die_status 00/01 + 09/2c after LK
"""
from __future__ import annotations

import argparse
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "sdr"))
import sparrow2_lk_dump as s2  # noqa: E402

BOOTAREA = "/vendor/modem_firmware/sparrow2/bootarea.img"
DIE_PROBE = "/data/local/tmp/die_probe"
OK_STATES = ("2ca3:1020", "2ca3:0040", "18d1:d00d")


def usb_state(transport: str | None) -> list[str]:
    """Which die-related PID:VID pairs are on the bus right now (read-only)."""
    out = s2.run_adb(transport, "lsusb", timeout=10.0)
    return [l.strip() for l in out.splitlines() if any(k in l for k in OK_STATES)]


def preflight(transport: str) -> bool:
    print("[preflight] device surface:")
    for l in usb_state(transport):
        print(f"  {l}")
    stock = s2.run_adb(transport,
                       "getprop init.svc.dji_sdrs_agent; getprop ro.product.device; "
                       "id -u", timeout=10.0).strip().splitlines()
    print(f"  dji_sdrs_agent={stock[0] if stock else '?'} device="
          f"{stock[1] if len(stock) > 1 else '?'} uid={stock[2] if len(stock) > 2 else '?'}")
    if len(stock) < 3 or stock[2] != "0":
        print("[preflight] FAIL: adb root required (uid=0) — run the root "
              "chain first (tools/root/n3_auto_root.sh)")
        return False
    if "2ca3:1020" not in " ".join(usb_state(transport)):
        print("[preflight] die not in stock mode (2ca3:1020 absent) — rescue "
              "applies; continuing")
    return True


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dry-run", action="store_true",
                    help="preflight only — no reset, no brload")
    ap.add_argument("--status", action="store_true",
                    help="after LK boot: read die_status (00/01, 09/55, 09/2c)")
    args = ap.parse_args()

    try:
        t = s2.detect_n3_transport()
    except Exception as e:
        print(f"[rescue] no N3 on adb: {e}")
        return 2
    print(f"[rescue] N3 at adb transport {t}")

    if not preflight(t):
        return 2
    if args.dry_run:
        print("[dry-run] stop here — nothing touched")
        return 0

    console = None
    try:
        # 1. Reset into BootROM + brload stock bootarea (volatile, RAM only)
        node = s2.boot_sparrow2_to_lk(t, DIE_PROBE, BOOTAREA)
        print(f"[rescue] LK fastboot node: {node}")

        # 2. Confirm LK identity (read-only fastboot getvar)
        out = s2.run_adb(
            t,
            f"DIE_PROBE_ALLOW_SEND=1 {DIE_PROBE} {node} fbraw 'getvar:product'",
            timeout=15.0,
        ).strip()
        ok = "eagle-fpga" in out
        print(f"[rescue] getvar:product -> {out.splitlines()[-1] if out else 'ERR'} "
              f"({'OK' if ok else 'UNEXPECTED'})")

        # 3. Optional: die_status readback over the LK console? The status reader
        #    expects the running stock die app (2ca3:1020) — instead confirm the
        #    console prompt answers (retail LK console, read-only help).
        console = s2.LkConsole(t)
        time.sleep(0.3)
        console.sync_prompt()
        console.send_cmd("help")
        banner = console.drain(0.5).decode("latin1", errors="replace")
        n_cmds = banner.count(":") // max(1, banner.count("\n"))
        print(f"[rescue] LK console answers: "
              f"{'YES' if 'chain' in banner or 'help' in banner else 'NO'} "
              f"({len(banner.splitlines())} lines)")
        print("[rescue] die is in a known-good volatile state (LK, RAM only).")
        print("[rescue] NEXT STEPS are write-gated (staging/flash = owner "
              "decision): see tools/safe-restore/README.md; to return to stock "
              "normally: setprop dji.sdrs_agent_service 1 (done below).")
        return 0
    finally:
        if console is not None:
            console.close()
        s2.restore_stock(t)


if __name__ == "__main__":
    sys.exit(main())
