#!/usr/bin/env python3
"""duss_link_table.py — parse the WMS 0x510003 link-state payload.

mod_duss_probe writes /data/local/tmp/odji/duss-0x510003.bin as a 20-byte
DUSS header followed by the link-state payload. This tool prints the header,
the known fixed fields (from _feature_wlm_support_link_state_report_task),
the aggregate bitrate and a TLV tag scan for the per-port records.

The fixed fields are documented from the decomp:
  payload[0x00:0x04]  total = sum(bitrate + 0x6b8) per port
  payload[0x04:0x06]  0x0102 tag
  payload[0x0e]       sw enable (bool)
  payload[0x0f]       5
  payload[0x10:0x12]  band config
  payload[0x16:0x1a]  total (same as 0x00)
  payload[0x1a]       nports
  per-port records: stride 0x26, tags 0x0100/0x0101/0x0102/0x0103

Usage:
  python3 mods/host/duss_link_table.py --raw duss-0x510003.bin
  python3 mods/host/duss_link_table.py --self-test

MIT, original code.
"""
from __future__ import annotations

import argparse
import struct
import sys

HDR = 20
SLOT_TOTAL_BIAS = 0x6B8          # total = sum(bitrate + 0x6b8)
TAGS = (0x0100, 0x0101, 0x0102, 0x0103)


def u16(b, off):
    return struct.unpack_from("<H", b, off)[0] if off + 2 <= len(b) else None


def u32(b, off):
    return struct.unpack_from("<I", b, off)[0] if off + 4 <= len(b) else None


def parse_header(data: bytes) -> dict:
    if len(data) < HDR:
        raise ValueError(f"short buffer: {len(data)} < {HDR}")
    return {
        "msg_id": u32(data, 0),
        "from_machine": u16(data, 4),
        "from_host": u16(data, 6),
        "attr": u16(data, 8),
        "seq": u16(data, 0xC),
        "len": u32(data, 0x10),
        "payload": data[HDR:],
    }


def parse_payload(payload: bytes) -> dict:
    out = {
        "len": len(payload),
        "total": u32(payload, 0),
        "total_dup": u32(payload, 0x16),
        "tag_0102": u16(payload, 4),
        "sw_enable": payload[0xE] if len(payload) > 0xE else None,
        "const_0f": payload[0xF] if len(payload) > 0xF else None,
        "band": u16(payload, 0x10),
        "nports": payload[0x1A] if len(payload) > 0x1A else None,
        "tags": [],
    }
    n = out["nports"]
    if n is not None and out["total"] is not None:
        out["sum_bitrate"] = out["total"] - n * SLOT_TOTAL_BIAS
        out["avg_bitrate"] = (out["sum_bitrate"] // n) if n else None
    for tag in TAGS:
        needle = struct.pack("<H", tag)
        start = 0
        while True:
            i = payload.find(needle, start)
            if i < 0:
                break
            out["tags"].append({
                "tag": tag,
                "off": i,
                "u32_after": u32(payload, i + 2),
                "u32_before_1f": u32(payload, i - 0x1F) if i >= 0x1F else None,
            })
            start = i + 2
    return out


def render(data: bytes) -> str:
    h = parse_header(data)
    p = parse_payload(h["payload"][: h["len"] if h["len"] else len(h["payload"])])
    lines = [
        f"msg_id=0x{h['msg_id']:08x} from={h['from_machine']:04x}/"
        f"{h['from_host']:04x} attr=0x{h['attr']:04x} seq={h['seq']} "
        f"len={h['len']}",
        f"payload len={p['len']} total={p['total']} total_dup={p['total_dup']} "
        f"nports={p['nports']} band=0x{(p['band'] or 0):04x} "
        f"enable={p['sw_enable']} const0f={p['const_0f']}",
    ]
    if "sum_bitrate" in p:
        lines.append(f"sum_bitrate={p['sum_bitrate']} "
                     f"avg_bitrate={p['avg_bitrate']}")
    for t in p["tags"]:
        lines.append(f"tag 0x{t['tag']:04x} @0x{t['off']:x} "
                     f"u32_after={t['u32_after']} "
                     f"u32_before_1f={t['u32_before_1f']}")
    return "\n".join(lines)


def _self_test() -> int:
    nports = 2
    bitrates = [30000, 20000]
    total = sum(b + SLOT_TOTAL_BIAS for b in bitrates)
    size = nports * 0x88 + 0x23
    payload = bytearray(size)
    struct.pack_into("<I", payload, 0, total)
    struct.pack_into("<H", payload, 4, 0x0102)
    payload[0xE] = 1
    payload[0xF] = 5
    struct.pack_into("<H", payload, 0x10, 0x0003)
    struct.pack_into("<I", payload, 0x16, total)
    payload[0x1A] = nports
    # per-port TLV: tag 0x0103 + bitrate, tag 0x0102 + 600
    struct.pack_into("<H", payload, 0x23, 0x0103)
    struct.pack_into("<I", payload, 0x23 + 2, bitrates[0])
    struct.pack_into("<H", payload, 0x23 + 0x26, 0x0103)
    struct.pack_into("<I", payload, 0x23 + 0x26 + 2, bitrates[1])

    hdr = bytearray(HDR)
    struct.pack_into("<I", hdr, 0, 0x510003)
    struct.pack_into("<H", hdr, 4, 0x0907)
    struct.pack_into("<H", hdr, 6, 0)
    struct.pack_into("<H", hdr, 8, 0x1000)
    struct.pack_into("<H", hdr, 0xC, 0x42)
    struct.pack_into("<I", hdr, 0x10, size)
    data = bytes(hdr) + bytes(payload)
    text = render(data)
    for want in ("msg_id=0x00510003", "nports=2", "sum_bitrate=50000",
                 "avg_bitrate=25000", "tag 0x0103"):
        if want not in text:
            print(f"self-test FAIL: missing {want!r}\n{text}")
            return 1
    print("duss_link_table self-test: OK (header + fixed fields + TLV scan)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--raw", help="duss-0x510003.bin")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return _self_test()
    if not a.raw:
        ap.error("--raw is required (or --self-test)")
    with open(a.raw, "rb") as f:
        data = f.read()
    print(render(data))
    return 0


if __name__ == "__main__":
    sys.exit(main())
