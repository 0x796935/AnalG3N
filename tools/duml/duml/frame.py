"""DUML v1 frame codec for DJI goggles (pure stdlib, no hardware imports).

Field order and CRC coverage are the ones proven live on the Goggles N3
(zv300, fw 01.00.1000) and byte-exact against grom-labs/toolya's Rust test
vector `550e04662a1b112740076401349d`:

    [0x55][len_lo][len_hi][crc8] body... [crc16_lo][crc16_hi]

- length (u16, byte1 | (byte2 & 0x03) << 8) counts the WHOLE frame,
  including the 0x55 sync byte and both CRC bytes.
- byte2 bits 2..7 carry the version nibble; V1 frames have 0x04 there.
- crc8 runs over bytes[0:3]  (seed 0x77, reflected poly 0x8c).
- crc16 runs over everything before the crc16 bytes
  (seed 0x3692, reflected poly 0x8408), stored little-endian.
- body = sender(1) receiver(1) seq(u16 LE) cmd_type(1) cmd_set(1) cmd_id(1)
  payload(0..1023-13).

NOTE: some third-party sheets describe cmd_type as u16 LE. It is ONE byte
on the wire; the toolya vector and every live reply on the N3 confirm it.
"""

from __future__ import annotations

import struct
from dataclasses import dataclass

SYNC = 0x55
VERSION_V1 = 0x01
MAX_FRAME = 1023          # observed V1 limit (goggles-bridge PROTOCOL.md)
HEADER_LEN = 4            # sync + len_lo + len_hi + crc8
TRAILER_LEN = 2           # crc16
BODY_OVERHEAD = HEADER_LEN + TRAILER_LEN      # 6: length = len(body) + 6
PAYLOAD_OFFSET = HEADER_LEN + 7               # body is exactly 7 bytes

CMD_TYPE_ACK = 0x40       # request, wants a reply
CMD_TYPE_REPLY = 0xC0     # 0x40 | 0x80: reply to an ACK request
CMD_TYPE_NOACK = 0x42     # request, no reply expected
CMD_TYPE_REPLY_NOACK = 0xC2
CMD_TYPE_PUSH = 0x00      # device-initiated push


class FrameError(ValueError):
    """A byte sequence that is long enough to be a frame but invalid."""


class NeedMoreData(Exception):
    """Buffer holds no complete frame yet; keep reading."""


def _crc8_byte(c: int, b: int) -> int:
    c ^= b
    for _ in range(8):
        c = (c >> 1) ^ 0x8C if c & 1 else c >> 1
    return c & 0xFF


def _crc16_word(c: int, b: int) -> int:
    c ^= b
    for _ in range(8):
        c = (c >> 1) ^ 0x8408 if c & 1 else c >> 1
    return c & 0xFFFF


def crc8(data: bytes) -> int:
    """DJI DUML header CRC: seed 0x77, reflected poly 0x8c."""
    c = 0x77
    for b in data:
        c = _crc8_byte(c, b)
    return c


def crc16(data: bytes) -> int:
    """DJI DUML frame CRC: seed 0x3692, reflected poly 0x8408, no final xor."""
    c = 0x3692
    for b in data:
        c = _crc16_word(c, b)
    return c


@dataclass
class Frame:
    sender: int
    receiver: int
    seq: int
    cmd_type: int
    cmd_set: int
    cmd_id: int
    payload: bytes = b""

    @property
    def route(self) -> tuple[int, int]:
        return self.cmd_set, self.cmd_id

    def __str__(self) -> str:  # human-readable one-liner
        return (
            f"{self.sender:02x}->{self.receiver:02x} seq={self.seq:#06x} "
            f"t={self.cmd_type:#04x} {self.cmd_set:#04x}/{self.cmd_id:#04x} "
            f"[{len(self.payload)}B] {self.payload.hex()}"
        )


def encode(frame: Frame) -> bytes:
    """Serialize a Frame to exact wire bytes."""
    body = struct.pack(
        "<BBHBBB",
        frame.sender & 0xFF,
        frame.receiver & 0xFF,
        frame.seq & 0xFFFF,
        frame.cmd_type & 0xFF,
        frame.cmd_set & 0xFF,
        frame.cmd_id & 0xFF,
    ) + frame.payload
    total = len(body) + BODY_OVERHEAD
    if total > MAX_FRAME:
        raise FrameError(f"frame too long for DUML v1: {total} > {MAX_FRAME}")
    header = bytes(
        [SYNC, total & 0xFF, ((total >> 8) & 0x03) | (VERSION_V1 << 2)]
    )
    header += bytes([crc8(header)])
    out = header + body
    c = crc16(out)
    return out + struct.pack("<H", c)


def decode(buf: bytes | bytearray | memoryview) -> tuple[Frame, int]:
    """Parse the first complete frame at the start of ``buf``.

    Returns ``(frame, consumed)`` where consumed is the frame's length.

    Raises:
        NeedMoreData: no complete frame at offset 0 yet (caller may keep
            reading; leading garbage is NOT tolerated here — use
            :func:`decode_stream` which resynchronises).
        FrameError: bytes form a frame-shaped run but CRCs or fields are bad.
    """
    buf = bytes(buf)
    if len(buf) < HEADER_LEN:
        raise NeedMoreData()
    if buf[0] != SYNC:
        raise FrameError(f"bad sync byte {buf[0]:#04x} at offset 0")
    total = buf[1] | ((buf[2] & 0x03) << 8)
    version = (buf[2] >> 2) & 0x3F
    if total < BODY_OVERHEAD or total > MAX_FRAME:
        raise FrameError(f"unreasonable length {total} in length field")
    if version != VERSION_V1:
        raise FrameError(f"unsupported version nibble {version}")
    if len(buf) < total:
        raise NeedMoreData()
    frame_bytes = buf[:total]
    if crc8(frame_bytes[:3]) != frame_bytes[3]:
        raise FrameError(
            f"header crc8 mismatch: got {frame_bytes[3]:#04x}, "
            f"want {crc8(frame_bytes[:3]):#04x}"
        )
    (crc_received,) = struct.unpack("<H", frame_bytes[-2:])
    crc_expected = crc16(frame_bytes[:-2])
    if crc_received != crc_expected:
        raise FrameError(
            f"crc16 mismatch: got {crc_received:#06x}, want {crc_expected:#06x}"
        )
    sender, receiver, seq, cmd_type, cmd_set, cmd_id = struct.unpack(
        "<BBHBBB", frame_bytes[4:11]
    )
    payload = frame_bytes[PAYLOAD_OFFSET:-2]
    return Frame(sender, receiver, seq, cmd_type, cmd_set, cmd_id, payload), total


def decode_stream(buf: bytes | bytearray) -> tuple[Frame, int]:
    """Like :func:`decode` but tolerates and skips leading garbage.

    Returns ``(frame, consumed)`` where consumed counts ALL bytes used up
    (garbage prefix + frame). Raises NeedMoreData when nothing complete
    exists anywhere in the buffer yet.
    """
    buf = bytes(buf)
    offset = 0
    while offset < len(buf):
        if buf[offset] != SYNC:
            offset += 1
            continue
        try:
            frame, used = decode(buf[offset:])
        except NeedMoreData:
            raise
        except FrameError:
            offset += 1  # false sync: resynchronise
            continue
        return frame, offset + used
    raise NeedMoreData()
