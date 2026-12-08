#!/usr/bin/env python3
"""odji-mods host tool: USB-mode toggle frames (6,0x3A)/(7,0xAA).

Corrected layout per FINDINGS_2026-11-28_entrypoints.md §5 and
tools/n3_adb_enable6.py: the mode pair sits at payload[1]/payload[2]
(the duss event object carries the wire payload at event+0x14), and the
OTG/USB-mode handler is received on target 0x1C ("WM150 GL"). Known gate:
property persist.sys.usb_sm > 0 — unset in the stock image, so on a
production-booted N3 (fw 01.00.1000) we expect E0/silence, not a switch.

SAFETY:
  - DRY-RUN BY DEFAULT: prints the exact frames, sends nothing.
  - Sending requires --send --yes --i-own-this-device (three flags).
  - Per-session only: the USB composition reverts on power cycle.
    Nothing is flashed; no /system, partition or OTP writes.
  - Success signal (toolya): the goggles drop off USB and re-enumerate
    with an adb interface.

Usage:
  python3 mods/host/usb_adb_toggle.py                       # dry run
  python3 mods/host/usb_adb_toggle.py --send --yes --i-own-this-device
  python3 mods/host/usb_adb_toggle.py --targets 1c --modes 0,1
"""
import argparse
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "tools", "duml"))
from duml.client import DumlClient            # noqa: E402
from duml.transport import UsbTransport       # noqa: E402

VID, PID = 0x2CA3, 0x0020
SENDER = 0x2A
CMDS = [(0x06, 0x3A), (0x07, 0xAA)]
DEFAULT_TARGETS = [0x1C, 0xBC, 0x3C, 0x8E, 0x1F, 0x9C, 0x0E, 0x2E, 0x6E, 0x59, 0x1B]


def payloads(modes):
    """Mode pair at payload[1]/[2]; 3-byte and 16-byte shapes (enable6 set)."""
    for m0, m1 in modes:
        yield bytes([0x00, m0, m1])
        yield bytes([0x03, m0, m1])
        p = bytearray(16)
        p[1], p[2] = m0, m1
        p[9] = 0x03
        yield bytes(p)


def device_present():
    try:
        out = subprocess.run(["lsusb", "-d", f"{VID:04x}:{PID:04x}"],
                             capture_output=True, text=True, timeout=5).stdout
        return bool(out.strip())
    except Exception:
        return False


def wait_reenumeration(seconds=15):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if not device_present():
            time.sleep(1.0)
            out = subprocess.run(["lsusb"], capture_output=True, text=True,
                                 timeout=5).stdout
            if f"{VID:04x}:{PID:04x}" in out.lower() or "18d1:" in out.lower():
                return True
            continue
        time.sleep(0.5)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--targets", default=",".join(f"{t:02x}" for t in DEFAULT_TARGETS))
    ap.add_argument("--modes", default="0,0 0,1 0,2 1,0 1,1 1,2 2,0 2,1 2,2",
                    help="mode pairs 'm0,m1' space-separated")
    ap.add_argument("--send", action="store_true", help="actually transmit")
    ap.add_argument("--yes", action="store_true")
    ap.add_argument("--i-own-this-device", action="store_true")
    args = ap.parse_args()

    targets = [int(x, 16) for x in args.targets.split(",") if x.strip()]
    modes = [tuple(int(v) for v in p.split(",")) for p in args.modes.split()]
    pls = list(payloads(modes))

    print(f"plan: {len(targets)} targets x {len(CMDS)} cmds x {len(pls)} payloads "
          f"= {len(targets)*len(CMDS)*len(pls)} frames")
    for t in targets:
        for cs, cid in CMDS:
            for pl in pls:
                print(f"  would send  {SENDER:02x}->{t:02x}  {cs:02x}/{cid:02x}  {pl.hex()}")

    if not (args.send and args.yes and args.i_own_this_device):
        print("\nDRY RUN ONLY — nothing sent. Re-run with --send --yes --i-own-this-device.")
        return 0
    if not device_present():
        raise SystemExit("no goggles on USB — connect first")

    with UsbTransport.find() as t:
        c = DumlClient(t, source=SENDER, seq=0xD000)
        sends = 0
        for tgt in targets:
            for cs, cid in CMDS:
                for pl in pls:
                    try:
                        req = c.send(tgt, cs, cid, pl)
                    except Exception as exc:
                        print(f"write failed ({exc}) — possible mode switch; "
                              f"waiting for re-enumeration ...")
                        if wait_reenumeration():
                            print("RE-ENUMERATED with new interface — likely adb up")
                            return 0
                        raise
                    sends += 1
                    reply = None
                    deadline = time.monotonic() + 0.15
                    while time.monotonic() < deadline:
                        chunk = t.read(40)
                        if chunk:
                            c.buffer += chunk
                            from duml.frame import decode_stream
                            while True:
                                try:
                                    fr, used = decode_stream(bytes(c.buffer))
                                except Exception:
                                    break
                                del c.buffer[:used]
                                if (fr.sender == tgt and fr.receiver == SENDER
                                        and fr.seq == req.seq):
                                    reply = fr
                                    break
                        if reply:
                            break
                    if reply is not None:
                        print(f"  {tgt:02x} {cs:02x}/{cid:02x} pl={pl.hex()} "
                              f"-> {reply.payload.hex()[:60]}")
                    time.sleep(0.05)
        print(f"done: {sends} frames sent, no re-enumeration "
              f"(gate likely closed in production boot)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
