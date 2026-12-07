"""Command-line interface: `python -m duml` (see README.md next to this file).

Hardware commands are read-only queries only. There is a `raw` escape hatch
for future probing that requires both --hex and --yes so nothing leaves the
host by accident. Every wire transfer is traced as `TX <hex>` / `RX <hex>`
lines, so any session log is a complete byte transcript.
"""

from __future__ import annotations

import argparse
import binascii
import sys

from . import __version__
from .client import KNOWN_TARGETS, DumlClient
from .frame import decode
from .payload import decode_get_version, decode_identity_push, extract_serial


def _target(value: str) -> int:
    if value.lower() in KNOWN_TARGETS:
        return KNOWN_TARGETS[value.lower()]
    return int(value, 0)


def _open(args) -> DumlClient:
    from .transport import UsbTransport, describe

    transport = UsbTransport.find(
        on_wire=lambda d, data: print(f"{d} {data.hex()}"))
    print(f"# device: {describe(transport)} iface MI{transport.iface} "
          f"(OUT 0x{transport.ep_out:02x} / IN 0x{transport.ep_in:02x})")
    return DumlClient(transport, source=args.source, seq=args.seq,
                      reply_timeout=args.timeout)


# -- subcommands ------------------------------------------------------------


def cmd_selftest(_args) -> int:
    """Frame codec round-trip + CRC vectors (no hardware)."""
    from . import selftest

    return selftest(verbose=True)


def cmd_version(args) -> int:
    client = _open(args)
    try:
        reply = client.request(args.target, 0x00, 0x01)
        if reply is None:
            print("# <timeout waiting for get-version>")
            return 1
        v = decode_get_version(reply.payload)
        print(f"# decoded: {v}")
        return 0 if v.ok else 2
    finally:
        client.t.close()


def cmd_identify(args) -> int:
    """get-version sweep + optional serial/XML pull; the Task A query."""
    client = _open(args)
    failures = 0
    try:
        print("# get-version sweep (00/01) over known targets")
        for name, target in KNOWN_TARGETS.items():
            reply = client.request(target, 0x00, 0x01)
            if reply is None:
                print(f"# {name} 0x{target:02x}: <timeout>")
                failures += 1
                continue
            v = decode_get_version(reply.payload)
            status = "ok" if v.ok else f"status {v.status:#04x}"
            print(f"# {name} 0x{target:02x}: {v.name!r} ({status}) "
                  f"extra={v.extra_hex}")

        if args.serial:
            print("# serial probe (00/51 to 0x5C, read-only)")
            reply = client.request(KNOWN_TARGETS["hw5"], 0x00, 0x51)
            if reply is None:
                print("# <timeout>")
            else:
                print(f"# serial: {extract_serial(reply.payload)}")

        if args.xml:
            print("# identity XML pull (00/4F chunks to 0xBC, read-only)")
            xml = client.identity_xml()
            if xml:
                print(xml)
            else:
                print("# no <dji> XML in the reply stream")
                failures += 1

        if args.drain:
            print(f"# draining pushes for {args.drain}s (read-only)")
            for frame in client.drain(args.drain):
                kind = decode_identity_push(frame.payload) \
                    if frame.route == (0x00, 0x82) else frame.payload.hex()
                print(f"PUSH {frame} | {kind}")
    finally:
        client.t.close()
    return 1 if failures else 0


def cmd_heartbeat(args) -> int:
    client = _open(args)
    try:
        reply = client.request(args.target, 0x00, 0x00,
                               bytes.fromhex("000020000000"))
        if reply is None:
            print("# <timeout waiting for heartbeat reply>")
            return 1
        print(f"# heartbeat reply: {reply}")
        return 0
    finally:
        client.t.close()


def cmd_listen(args) -> int:
    client = _open(args)
    try:
        print(f"# listening {args.seconds}s, read-only (Ctrl-C to stop)")
        for frame in client.drain(args.seconds):
            print(f"PUSH {frame}")
        return 0
    except KeyboardInterrupt:
        print("\n# stopped")
        return 0
    finally:
        client.t.close()


def cmd_raw(args) -> int:
    """Send one hand-written frame (guarded) and print any reply."""
    if not (args.hex and args.yes):
        print("refusing: raw send needs both --hex and --yes "
              "(double-check the frame is a safe read-only query)")
        return 2
    try:
        raw = binascii.unhexlify(args.hex.replace(" ", ""))
    except binascii.Error as exc:
        print(f"bad hex: {exc}")
        return 2
    try:
        frame, _ = decode(raw)
    except Exception as exc:
        print(f"not a valid frame ({exc}); refusing to send garbage")
        return 2
    client = _open(args)
    try:
        print(f"# frame: {frame}")
        client.t.write(raw)
        import time

        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline:
            if client.t.read(50):
                pass  # RX lines already printed by the wire trace
        return 0
    finally:
        client.t.close()


# -- parser -----------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog="duml",
        description="DUML v1 client for DJI Goggles N3 (2ca3:0020, MI4). "
                    "Read-only queries only; see tools/duml/README.md.",
    )
    ap.add_argument("--version", action="version",
                    version=f"duml {__version__}")
    ap.add_argument("--source", type=lambda s: int(s, 0), default=0x2A,
                    help="our DUML sender address (default 0x2a = pc)")
    ap.add_argument("--seq", type=lambda s: int(s, 0), default=0x2711,
                    help="starting sequence number")
    ap.add_argument("--timeout", type=float, default=1.0,
                    help="reply timeout in seconds (default 1.0)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("selftest", help="codec selftest, no hardware")
    p.set_defaults(func=cmd_selftest)

    p = sub.add_parser("version", help="get-version against one target")
    p.add_argument("--target", type=_target, default="identity",
                   help="name from the target map or hex address")
    p.set_defaults(func=cmd_version)

    p = sub.add_parser("identify",
                       help="version sweep + optional XML pull (Task A query)")
    p.add_argument("--xml", action="store_true",
                   help="also pull the 00/4F identity XML from 0xBC")
    p.add_argument("--serial", action="store_true",
                   help="also probe 00/51 on 0x5C for the serial number")
    p.add_argument("--drain", type=float, default=0.0, metavar="SECONDS",
                   help="listen for device pushes afterwards")
    p.set_defaults(func=cmd_identify)

    p = sub.add_parser("heartbeat",
                       help="00/00 heartbeat probe (goggles-bridge form)")
    p.add_argument("--target", type=_target, default="glc")
    p.set_defaults(func=cmd_heartbeat)

    p = sub.add_parser("listen",
                       help="read-only listener for device-initiated pushes")
    p.add_argument("seconds", nargs="?", type=float, default=5.0)
    p.set_defaults(func=cmd_listen)

    p = sub.add_parser("raw",
                       help="send one pre-built frame; needs --hex AND --yes")
    p.add_argument("--hex", help="full frame hex incl. 55..crc16")
    p.add_argument("--yes", action="store_true")
    p.set_defaults(func=cmd_raw)

    return ap


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
