"""duml — a small DUML v1 client for DJI goggles (Goggles N3 proven).

Frame codec: pure stdlib. USB transport: pyusb, imported lazily.
"""

from __future__ import annotations

__version__ = "0.1.0"

from .frame import (
    CMD_TYPE_ACK,
    CMD_TYPE_NOACK,
    CMD_TYPE_PUSH,
    CMD_TYPE_REPLY,
    Frame,
    FrameError,
    NeedMoreData,
    crc16,
    crc8,
    decode,
    decode_stream,
    encode,
)
from .payload import VersionReply, decode_get_version, extract_identity_xml

__all__ = [
    "__version__",
    "Frame",
    "FrameError",
    "NeedMoreData",
    "crc8",
    "crc16",
    "encode",
    "decode",
    "decode_stream",
    "decode_get_version",
    "extract_identity_xml",
    "VersionReply",
    "CMD_TYPE_ACK",
    "CMD_TYPE_REPLY",
    "CMD_TYPE_NOACK",
    "CMD_TYPE_PUSH",
    "selftest",
]


def selftest(verbose: bool = False) -> int:
    """Embedded codec selftest (same vectors as the unit tests)."""
    import binascii

    from .frame import VERSION_V1

    ok = True

    def check(name: str, got, want) -> bool:
        good = got == want
        if verbose:
            mark = "ok " if good else "FAIL"
            print(f"  [{mark}] {name}: got {got!r}"
                  + ("" if good else f", want {want!r}"))
        return good

    # toolya core/src/contract.rs vector, also validated live 2026-11-26
    vector = bytes.fromhex("550e04662a1b112740076401349d")
    ok &= check("crc8 header", crc8(vector[:3]), 0x66)
    ok &= check("crc16 frame", crc16(vector[:-2]), 0x9D34)
    frame, used = decode(vector)
    ok &= check("decode used all bytes", used, len(vector))
    ok &= check("sender", frame.sender, 0x2A)
    ok &= check("receiver", frame.receiver, 0x1B)
    ok &= check("seq", frame.seq, 0x2711)
    ok &= check("cmd_type", frame.cmd_type, 0x40)
    ok &= check("route", frame.route, (0x07, 0x64))
    ok &= check("payload", frame.payload, b"\x01")
    ok &= check("re-encode", encode(frame), vector)

    rt = Frame(0x2A, 0xBC, 0x1234, CMD_TYPE_ACK, 0x00, 0x4F,
               bytes([1, 0, 0, 0, 0, 0xE8, 3, 0, 0]))
    wire = encode(rt)
    back, used = decode_stream(b"\x00garbage" + wire)
    ok &= check("roundtrip frame", back, rt)
    ok &= check("resync consumed garbage", used, 8 + len(wire))
    ok &= check("length field = total frame", wire[1], len(wire))
    ok &= check("version nibble", wire[2] >> 2, VERSION_V1)

    try:
        bad = bytearray(wire)
        bad[-1] ^= 0xFF
        decode(bytes(bad))
        ok &= check("crc16 corruption detected", False, True)
    except FrameError:
        ok &= check("crc16 corruption detected", True, True)

    if verbose:
        print(f"selftest {'PASSED' if ok else 'FAILED'}")
    return 0 if ok else 1
