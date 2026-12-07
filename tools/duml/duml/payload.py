"""Payload decoders for the commands the client uses (read-only queries).

Layouts below are derived from REAL N3 replies — the 2026-11-26 transcript
(analysis/logs-2026-11-26/n3-identity-0x4f-20261126.bin) and the 2026-11-27
live pass (analysis/logs-2026-11-27/duml-identify-live.txt). The tests pin
the exact bytes.

NOTE: an earlier draft of this file assumed a "cmd_id echo byte" at the
start of every payload. That was an artifact of an off-by-one payload slice
in the tooling at the time; the correct layouts have NO echo byte:

  00/01 reply: [status 00][len 0x12][name, NUL-padded][extra bytes]
  00/4F reply: [status 00][size u32 LE][offset u32 LE][size bytes of XML]
  00/82 push:  "ZV300" NUL-padded, then a capability blob (0x51c0 twice)
  errors:      a single 0xE0 byte = unsupported command (Onboard SDK naming)
  00/32 reply: [status 00][value bytes] (seen: 00 03)
  00/51 reply: status 00 then opaque bytes containing the serial number
"""

from __future__ import annotations

import re
import struct
from dataclasses import dataclass

STATUS_OK = 0x00
STATUS_UNSUPPORTED = 0xE0  # DJI Onboard-SDK name: UNSUPPORTED_COMMAND


@dataclass
class VersionReply:
    status: int
    name: str | None
    extra_hex: str

    @property
    def ok(self) -> bool:
        return self.status == STATUS_OK

    def __str__(self) -> str:
        if self.status == STATUS_UNSUPPORTED:
            return "E0 (unsupported command)"
        if not self.ok:
            return f"status {self.status:#04x}"
        return self.name or ""


def decode_get_version(payload: bytes) -> VersionReply:
    """Decode a `00/01` (get-version) reply payload.

    Live-verified shape: ``00 12 "zv300 gl Ver.A" 00 00 …`` — status byte,
    one-byte string length (name field, NUL-padded), then trailing bytes
    kept as hex. A bare ``e0`` payload means unsupported.
    """
    if not payload:
        return VersionReply(0xFF, None, "")  # local "no reply" marker
    if payload[0] == STATUS_UNSUPPORTED:
        return VersionReply(STATUS_UNSUPPORTED, None, payload[1:].hex())
    if len(payload) < 2:
        return VersionReply(payload[0], None, payload[1:].hex())
    status = payload[0]
    if status != STATUS_OK:
        return VersionReply(status, None, payload[1:].hex())
    n = payload[1]
    name = payload[2 : 2 + n].split(b"\x00", 1)[0].decode("ascii", "replace")
    return VersionReply(status, name, payload[2 + n :].hex())


@dataclass
class IdentityChunk:
    status: int
    size: int       # bytes of data in this chunk (u32 LE)
    offset: int     # byte offset of this chunk in the XML stream (u32 LE)
    data: bytes


def decode_identity_chunk(payload: bytes) -> IdentityChunk | None:
    """Decode a `00/4F` chunk reply.

    Live-verified header (observed on the 26/11 transcript):
    ``00 | 00010000 | 200c0000 | <256 bytes>`` = status, size 256,
    offset-from-END 3104 — that chunk covers the document HEAD (it starts
    with the IM*H firmware-signature magic); the final chunk has
    ``20 00 00 00 | 00000000`` = the last 32 bytes at the document tail
    (`…</dji>`); empty tail replies are all-zero headers.
    Returns None if too short.
    """
    if len(payload) < 9:
        return None
    status = payload[0]
    size, offset = struct.unpack_from("<II", payload, 1)
    data = payload[9 : 9 + size]
    return IdentityChunk(status, size, offset, data)


_PRINTABLE_RUN = re.compile(rb"[\x20-\x7e]{10,}")


def extract_serial(payload: bytes) -> str | None:
    """Longest printable run in a payload — finds the serial in `00/51`
    replies (live: target 0x5C answers `… SERIALEXAMPLE01`)."""
    runs = _PRINTABLE_RUN.findall(payload)
    if not runs:
        return None
    return max(runs, key=len).decode("ascii")


_XML_START = re.compile(rb"<[a-zA-Z?]")


def extract_identity_xml(raw: bytes) -> str | None:
    """Pull the `<dji>…</dji>` identity XML out of accumulated chunk payloads.

    The XML is embedded verbatim in the chunk data (served back-to-front,
    see decode_identity_chunk), so scanning the concatenated payloads is
    the proven extraction (tools/n3_identity_capture.py). Feeding it only
    matching reply payloads (as DumlClient.identity_xml does) keeps the
    periodic 00/82 pushes out of the scan — the 26/11 log had them
    interleaved because it concatenated every raw byte.
    """
    start = _XML_START.search(raw)
    if start is None:
        return None
    end = raw.find(b"</dji>", start.start())
    if end < 0:
        return None
    return raw[start.start() : end + len(b"</dji>")].decode("utf-8", "replace")


def decode_identity_push(payload: bytes) -> str:
    """Best-effort decode of the device-initiated `00/82` identity push.

    Live-verified payload: ``"ZV300"`` NUL-padded to 33 bytes, then a blob
    containing `51 c0` twice (USB role/capability bits, undecoded)."""
    if not payload:
        return ""
    nul = payload.find(b"\x00")
    text = payload[:nul] if nul >= 0 else payload
    rest = payload[len(text) :]
    decoded = text.decode("ascii", "replace")
    return decoded + (f" (+{len(rest)}B {rest.hex()})" if rest else "")
