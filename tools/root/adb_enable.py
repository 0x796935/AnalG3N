#!/usr/bin/env python3
"""adb_enable.py — enable session root ADB via the DUML command on Goggles 3 / N3.

Background: grom-labs/toolya enables ADB (root) on Goggles 3 (E3T zv902) with a
single DUML command: target 0x1b, cmd_set 0x07, cmd_id 0x64, payload [0x01].
The cmd_id is not statically isolable and moves between builds/boots, so toolya
scans 0x60-0x6F and treats a USB disconnect as the success signal.

This script reuses the same frame format (verified against toolya's test vector)
but does NOT assume the model: it will talk to any device presenting the DJI
goggles DUML interface (MI04 ff/43/01, bulk OUT 0x04 / IN 0x85).

Safety:
  * dry-run by default: builds and prints the packets, sends nothing
  * --send requires --yes
  * each candidate is sent once, 200 ms apart; a disconnect stops the scan
  * nothing is written to the device beyond the DUML command itself

Usage:
    adb_enable.py                  # show what would be sent
    adb_enable.py --send --yes     # actually scan 0x60..0x6F
    adb_enable.py --send --yes --cmd-id 0x64   # single candidate
"""

from __future__ import annotations

import argparse
import sys
import time

VENDOR_ID = 0x2CA3
PRODUCT_ID = 0x0020
HOST = 0x2A
TARGET = 0x1B
CMD_SET = 0x07
ACK = 0x40

IFACE_CLASS, IFACE_SUBCLASS, IFACE_PROTOCOL = 0xFF, 0x43, 0x01
EP_OUT, EP_IN = 0x04, 0x85


# CRC tables are the DJI DUML ones, byte-identical to toolya's core/src/lib.rs
# (T8: init 0x77; T16: init 0x3692). Table-driven so the output is exact.
_T8 = bytes.fromhex(
    "005ebce2613fdd83c29c7e20a3fd1f419dc3217ffca2401e5f01e3bd3e6082dc237d9fc1421cfea0e1bf5d0380de3c62"
    "bee0025cdf81633d7c22c09e1d43a1ff4618faa427799bc584da3866e5bb5907db856739bae406581947a5fb7826c49a"
    "653bd987045ab8e6a7f91b45c6987a24f8a6441a99c7257b3a6486d85b05e7b98cd2306eedb3510f4e10f2ac2f7193cd"
    "114fadf3702ecc92d38d6f31b2ec0e50aff1134dce90722c6d33d18f0c52b0ee326c8ed0530defb1f0ae4c1291cf2d73"
    "ca947628abf517490856b4ea6937d58b5709ebb536688ad495cb2977f4aa4816e9b7550b88d6346a2b7597c94a14f6a8"
    "742ac896154ba9f7b6e80a54d7896b35"
)
_T16 = [
0x0000, 0x1189, 0x2312, 0x329b, 0x4624, 0x57ad, 0x6536, 0x74bf, 0x8c48, 0x9dc1, 0xaf5a, 0xbed3, 0xca6c, 0xdbe5, 0xe97e, 0xf8f7, 0x1081, 0x0108, 0x3393, 0x221a, 0x56a5, 0x472c, 0x75b7, 0x643e, 0x9cc9, 0x8d40, 0xbfdb, 0xae52, 0xdaed, 0xcb64, 0xf9ff, 0xe876, 0x2102, 0x308b, 0x0210, 0x1399, 0x6726, 0x76af, 0x4434, 0x55bd, 0xad4a, 0xbcc3, 0x8e58, 0x9fd1, 0xeb6e, 0xfae7, 0xc87c, 0xd9f5, 0x3183, 0x200a, 0x1291, 0x0318, 0x77a7, 0x662e, 0x54b5, 0x453c, 0xbdcb, 0xac42, 0x9ed9, 0x8f50, 0xfbef, 0xea66, 0xd8fd, 0xc974, 0x4204, 0x538d, 0x6116, 0x709f, 0x0420, 0x15a9, 0x2732, 0x36bb, 0xce4c, 0xdfc5, 0xed5e, 0xfcd7, 0x8868, 0x99e1, 0xab7a, 0xbaf3, 0x5285, 0x430c, 0x7197, 0x601e, 0x14a1, 0x0528, 0x37b3, 0x263a, 0xdecd, 0xcf44, 0xfddf, 0xec56, 0x98e9, 0x8960, 0xbbfb, 0xaa72, 0x6306, 0x728f, 0x4014, 0x519d, 0x2522, 0x34ab, 0x0630, 0x17b9, 0xef4e, 0xfec7, 0xcc5c, 0xddd5, 0xa96a, 0xb8e3, 0x8a78, 0x9bf1, 0x7387, 0x620e, 0x5095, 0x411c, 0x35a3, 0x242a, 0x16b1, 0x0738, 0xffcf, 0xee46, 0xdcdd, 0xcd54, 0xb9eb, 0xa862, 0x9af9, 0x8b70, 0x8408, 0x9581, 0xa71a, 0xb693, 0xc22c, 0xd3a5, 0xe13e, 0xf0b7, 0x0840, 0x19c9, 0x2b52, 0x3adb, 0x4e64, 0x5fed, 0x6d76, 0x7cff, 0x9489, 0x8500, 0xb79b, 0xa612, 0xd2ad, 0xc324, 0xf1bf, 0xe036, 0x18c1, 0x0948, 0x3bd3, 0x2a5a, 0x5ee5, 0x4f6c, 0x7df7, 0x6c7e, 0xa50a, 0xb483, 0x8618, 0x9791, 0xe32e, 0xf2a7, 0xc03c, 0xd1b5, 0x2942, 0x38cb, 0x0a50, 0x1bd9, 0x6f66, 0x7eef, 0x4c74, 0x5dfd, 0xb58b, 0xa402, 0x9699, 0x8710, 0xf3af, 0xe226, 0xd0bd, 0xc134, 0x39c3, 0x284a, 0x1ad1, 0x0b58, 0x7fe7, 0x6e6e, 0x5cf5, 0x4d7c, 0xc60c, 0xd785, 0xe51e, 0xf497, 0x8028, 0x91a1, 0xa33a, 0xb2b3, 0x4a44, 0x5bcd, 0x6956, 0x78df, 0x0c60, 0x1de9, 0x2f72, 0x3efb, 0xd68d, 0xc704, 0xf59f, 0xe416, 0x90a9, 0x8120, 0xb3bb, 0xa232, 0x5ac5, 0x4b4c, 0x79d7, 0x685e, 0x1ce1, 0x0d68, 0x3ff3, 0x2e7a, 0xe70e, 0xf687, 0xc41c, 0xd595, 0xa12a, 0xb0a3, 0x8238, 0x93b1, 0x6b46, 0x7acf, 0x4854, 0x59dd, 0x2d62, 0x3ceb, 0x0e70, 0x1ff9, 0xf78f, 0xe606, 0xd49d, 0xc514, 0xb1ab, 0xa022, 0x92b9, 0x8330, 0x7bc7, 0x6a4e, 0x58d5, 0x495c, 0x3de3, 0x2c6a, 0x1ef1, 0x0f78
]


def crc8(data: bytes) -> int:
    c = 0x77
    for b in data:
        c = _T8[(c ^ b) & 0xFF]
    return c


def crc16(data: bytes) -> int:
    c = 0x3692
    for b in data:
        c = _T16[(c ^ b) & 0xFF] ^ (c >> 8)
    return c & 0xFFFF


def frame(body: bytes) -> bytes:
    n = len(body) + 6
    hdr = bytes([0x55, n & 0xFF, ((n >> 8) & 0x03) | 0x04])
    hdr += bytes([crc8(hdr)])
    f = hdr + body
    c = crc16(f)
    return f + bytes([c & 0xFF, (c >> 8) & 0xFF])


def make_pkt(dst: int, cmd_set: int, cmd_id: int, payload: bytes, ack: int, seq: int) -> bytes:
    body = bytes([HOST, dst, seq & 0xFF, (seq >> 8) & 0xFF, ack, cmd_set, cmd_id]) + payload
    return frame(body)


def selftest() -> None:
    # toolya core/src/contract.rs test vector
    want = "550e04662a1b112740076401349d"
    got = make_pkt(TARGET, CMD_SET, 0x64, b"\x01", ACK, 0x2711).hex()
    if got != want:
        sys.exit(f"selftest FAILED: {got} != {want}")
    print(f"selftest ok ({got})")


def _find_duml_iface(dev):
    cfg = None
    try:
        cfg = dev.get_active_configuration()
    except Exception:
        cfg = next(iter(dev), None)
    if cfg is None:
        return None
    for itf in cfg:
        if (itf.bInterfaceClass, itf.bInterfaceSubClass, itf.bInterfaceProtocol) == (
            IFACE_CLASS,
            IFACE_SUBCLASS,
            IFACE_PROTOCOL,
        ):
            eps = {ep.bEndpointAddress for ep in itf}
            if EP_OUT in eps and EP_IN in eps:
                return itf
    return None


def find_device():
    import usb.core

    devs = list(usb.core.find(find_all=True, idVendor=VENDOR_ID, idProduct=PRODUCT_ID) or [])
    if not devs:
        sys.exit("no DJI goggles (2ca3:0020) found — connect the goggles and retry")
    for dev in devs:
        if _find_duml_iface(dev) is not None:
            return dev
    sys.exit("DUML interface ff/43/01 with endpoints 0x04/0x85 not found (device not in DUML mode?)")


def claim(dev):
    import usb.util

    iface = _find_duml_iface(dev)
    if iface is None:
        sys.exit("DUML interface ff/43/01 (0x04/0x85) not found (device not in DUML mode?)")
    usb.util.claim_interface(dev, iface.bInterfaceNumber)
    return iface


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--send", action="store_true", help="actually send packets")
    ap.add_argument("--yes", action="store_true", help="confirm sending")
    ap.add_argument("--cmd-id", type=lambda s: int(s, 0), help="single cmd_id instead of the 0x60-0x6F scan")
    ap.add_argument("--delay", type=float, default=0.2, help="seconds between candidates")
    args = ap.parse_args()

    selftest()

    ids = [args.cmd_id] if args.cmd_id is not None else list(range(0x60, 0x70))
    print(f"candidates: {[hex(i) for i in ids]}")

    if not args.send:
        for cid in ids:
            print("  ", make_pkt(TARGET, CMD_SET, cid, b"\x01", ACK, 0x2711).hex())
        print("\ndry-run only. add --send --yes to transmit.")
        return
    if not args.yes:
        sys.exit("refusing to transmit without --yes")

    dev = find_device()
    claim(dev)
    print(f"device: {dev.idVendor:04x}:{dev.idProduct:04x} bus {dev.bus} addr {dev.address}")

    for n, cid in enumerate(ids):
        pkt = make_pkt(TARGET, CMD_SET, cid, b"\x01", ACK, 0x2711 + n)
        try:
            dev.write(EP_OUT, pkt, timeout=1000)
            print(f"  sent cmd_id {cid:#04x}")
        except Exception as exc:  # disconnect, stall, pipe error
            print(f"  device stopped responding after {cid:#04x}: {type(exc).__name__}: {exc}")
            print("  -> that is the expected success signal: check `lsusb` / `adb devices`")
            return
        time.sleep(args.delay)
        try:
            resp = dev.read(EP_IN, 512, timeout=300)
            print(f"    reply: {bytes(resp).hex()}")
        except Exception:
            pass

    print("scan finished without a disconnect — no enable observed")


if __name__ == "__main__":
    main()
