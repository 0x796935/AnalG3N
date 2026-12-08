#!/usr/bin/env python3
"""odji-mods host tool: read-only SDR/OFDM status probe.

Queries DUML cmd_set 0x09 on target 0x0E — our proven SDR control surface on
the N3 (FINDINGS_2026-11-28_entrypoints.md §3, tools/duml/exp_09_sweep_0e.py):
  09/A0  live u32 tick counter (~1800/s)   09/45  static config (1,2)
  09/89  static pair (22,22)               09/5C  status
Sender must be 0x2A (0x0A is ignored for set 09).

READ-ONLY: set-09 write/pairing ids stay blocklisted and are never sent.
Writes a JSONL log + a one-line snapshot the on-device sdr-status mod can
consume (push with --push-snapshot, needs adb root).

No hardware needed for --selftest.
"""
import argparse
import json
import os
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "tools", "duml"))
from duml.client import DumlClient            # noqa: E402
from duml.transport import UsbTransport       # noqa: E402

TARGET = 0x0E
SENDER = 0x2A
BLOCK_09 = {0x0D, 0x27, 0x39, 0x44, 0x4E, 0xB3, 0xF9, 0xFA}  # never sent
READS = [(0xA0, "tick"), (0x45, "config"), (0x89, "pair"), (0x5C, "status"),
         (0x00, "echo"), (0x09, "freq_power_reg")]


def selftest():
    assert all(c not in BLOCK_09 for c, _ in READS), "blocklist/read overlap"
    print("selftest OK: read list disjoint from blocklist")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", default="/tmp/opencode/odji-sdr-status.jsonl")
    ap.add_argument("--seconds", type=float, default=2.0,
                    help="how long to sample 09/A0 for the tick rate")
    ap.add_argument("--push-snapshot", action="store_true",
                    help="adb-push the snapshot to /data/local/tmp/odji/sdr-snapshot.json")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        return selftest()

    os.makedirs(os.path.dirname(args.log), exist_ok=True)
    with open(args.log, "a", buffering=1) as log, UsbTransport.find() as t:
        c = DumlClient(t, source=SENDER, seq=0xA000)

        def rec(**kw):
            row = {"t": round(time.time(), 3), **kw}
            log.write(json.dumps(row) + "\n")
            print(json.dumps(row))

        for cid, name in READS:
            if cid in BLOCK_09:
                continue
            r = c.request(TARGET, 0x09, cid, b"", timeout=0.5)
            rec(read=name, id=f"{cid:02x}",
                reply=r.payload.hex() if r else None,
                status=r.payload[0] if r and r.payload else None)

        # tick-rate sample on 09/A0
        ticks = []
        end = time.monotonic() + args.seconds
        while time.monotonic() < end:
            r = c.request(TARGET, 0x09, 0xA0, b"", timeout=0.5)
            if r and len(r.payload) >= 5:
                import struct
                ticks.append((time.monotonic(), struct.unpack("<I", r.payload[1:5])[0]))
            # drain pushes (e.g. 09/09 freq power) without answering
            for p in c.pushes:
                rec(push=f"{p.sender:02x}->{p.receiver:02x} "
                         f"{p.cmd_set:02x}/{p.cmd_id:02x} {p.payload.hex()}")
            c.pushes.clear()
        rate = None
        if len(ticks) >= 2:
            dt = ticks[-1][0] - ticks[0][0]
            rate = (ticks[-1][1] - ticks[0][1]) / dt if dt > 0 else None
        rec(tick_samples=len(ticks), tick_rate_per_s=round(rate, 1) if rate else None)

        snapshot = {"ts": time.time(), "target": TARGET,
                    "tick_rate_per_s": round(rate, 1) if rate else None,
                    "last_tick": ticks[-1][1] if ticks else None}
        snap = json.dumps(snapshot)
        with open("/tmp/opencode/odji-sdr-snapshot.json", "w") as f:
            f.write(snap)
        if args.push_snapshot:
            import subprocess
            subprocess.run(["adb", "push", "/tmp/opencode/odji-sdr-snapshot.json",
                            "/data/local/tmp/odji/sdr-snapshot.json"], check=True)
        print(f"snapshot: {snap}")
        print(f"log: {args.log}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
