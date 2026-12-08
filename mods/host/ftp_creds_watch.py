#!/usr/bin/env python3
"""odji-mods host tool: watch DUML traffic for per-session FTP credentials.

dji_ftpd runs as root on the goggles; DJI Assistant 2 receives per-session
ftp_user / ftp_pwd inside a log-info reply (analysis/n3-ftpd-static-2026-11-08.md;
FINDINGS_2026-11-28_entrypoints.md §6 lead 1). This tool passively listens on
the DUML pipe and flags any reply payload containing those keys.

SAFETY / PRIVACY:
  - Read-only: it never sends anything, never answers pushes.
  - Findings are written ONLY to a local file with mode 0600
    (default: mods/host/.ftp-creds-found.log — *.log is gitignored).
    Values are redacted in stdout; the file itself never leaves the machine.
  - --replay FILE tests the extractor offline on hex frames (one per line),
    no hardware. --selftest runs a synthetic frame through the parser.
"""
import argparse
import os
import stat
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "tools", "duml"))
from duml.frame import Frame, encode, decode_stream   # noqa: E402

KEYS = (b"ftp_user", b"ftp_pwd", b"ftpuser", b"ftppwd", b"password")
OUT_DEFAULT = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           ".ftp-creds-found.log")


def scan_payload(payload: bytes):
    """Return list of key names found in a payload (lowercased scan)."""
    low = payload.lower()
    return [k.decode() for k in KEYS if k in low]


def redact(payload: bytes) -> str:
    """Show context around a key but mask the value after '=' / ':'."""
    out = []
    low = payload.lower()
    for k in KEYS:
        i = low.find(k)
        if i >= 0:
            seg = payload[max(0, i - 8): i + 40]
            txt = "".join(chr(b) if 32 <= b < 127 else "." for b in seg)
            # mask anything after = or : up to whitespace
            masked = ""
            seen_eq = False
            for ch in txt:
                if ch in "=:":
                    seen_eq = True
                if seen_eq and ch == " ":
                    seen_eq = False
                masked += "*" if seen_eq and ch not in "=:" else ch
            out.append(masked)
    return " | ".join(out)


def selftest():
    payload = (b"log-info chunk: ftp_user=dji_abc123 ftp_pwd=S3cret! tail")
    hits = scan_payload(payload)
    assert "ftp_user" in hits and "ftp_pwd" in hits, hits
    assert "S3cret" not in redact(payload), redact(payload)
    # round-trip through the real frame codec
    f = Frame(0xBC, 0x2A, 0x1234, 0xC0, 0x00, 0x82, payload)
    wire = encode(f)
    fr, used = decode_stream(wire)
    assert used == len(wire) and scan_payload(fr.payload) == hits
    print("selftest OK: extractor finds keys, redacts values, codec round-trips")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=OUT_DEFAULT)
    ap.add_argument("--seconds", type=float, default=30.0,
                    help="how long to listen on USB (0 = until Ctrl-C)")
    ap.add_argument("--replay", metavar="HEXFILE",
                    help="offline: read hex-encoded frames, one per line")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        return selftest()

    found = open(args.out, "a")
    os.chmod(args.out, stat.S_IRUSR | stat.S_IWUSR)  # 0600, local only

    def report(frame, note=""):
        hits = scan_payload(frame.payload)
        if not hits:
            return
        row = (f"{time.time():.3f} {frame.sender:02x}->{frame.receiver:02x} "
               f"{frame.cmd_set:02x}/{frame.cmd_id:02x} keys={hits} "
               f"ctx={redact(frame.payload)} {note}")
        found.write(row + "\n")
        found.flush()
        print(f"[!] keys {hits} in {frame.sender:02x}->{frame.receiver:02x} "
              f"{frame.cmd_set:02x}/{frame.cmd_id:02x} — full value in {args.out} "
              f"(local 0600 file, do not commit)")

    if args.replay:
        with open(args.replay) as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                try:
                    wire = bytes.fromhex(line.split()[-1])
                    fr, _ = decode_stream(wire)
                    report(fr, note="(replay)")
                except Exception:
                    continue
        print("replay done")
        return 0

    from duml.transport import UsbTransport
    with UsbTransport.find() as t:
        buf = bytearray()
        end = time.monotonic() + args.seconds if args.seconds else None
        print(f"listening on DUML pipe for {args.seconds or 'until Ctrl-C'} s ...")
        while end is None or time.monotonic() < end:
            chunk = t.read(100)
            if not chunk:
                continue
            buf += chunk
            while True:
                try:
                    fr, used = decode_stream(bytes(buf))
                except Exception:
                    break
                del buf[:used]
                report(fr)
    print("listen done")
    return 0


if __name__ == "__main__":
    sys.exit(main())
