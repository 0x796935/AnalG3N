"""Request/reply client on top of the frame codec and a transport.

Read-only by policy: the helpers only send the queries proven safe on the
N3 (get-version, identity XML pull, heartbeat probe, identity-push drain).
There is deliberately no session registration / keepalive implementation
here — see tools/n3_client.py for that (it answers device pushes, which
this package refuses to do automatically).
"""

from __future__ import annotations

import time
from dataclasses import dataclass, field

from .frame import (
    CMD_TYPE_ACK,
    CMD_TYPE_PUSH,
    Frame,
    decode_stream,
    encode,
)
from .payload import (
    IdentityChunk,
    VersionReply,
    decode_get_version,
    decode_identity_chunk,
    extract_identity_xml,
)

# MB route targets seen answering on this N3 (26/11 module map)
KNOWN_TARGETS: dict[str, int] = {
    "identity": 0xBC,   # ZV300_E3T upgrade-center module, serves 00/4F XML
    "gl2": 0x3C,        # 'zv300 gl Ver.02' (registration module on G3-style maps)
    "glc": 0x1C,        # 'WM150 GL' (type 28: camera/logic-link on other models)
    "gla": 0x1F,        # 'zv300 gl Ver.A'
    "hw5": 0x5C,        # answers 00/51 with the serial, E0 on 00/01
    "hw9": 0x9C,        # answers 00/32 pair, zeros on version
}


class DumlClient:
    """Send requests, collect the matching reply by (route, seq).

    Timeouts are total and bounded: a request never waits longer than
    ``timeout`` seconds plus one transport read.
    """

    def __init__(
        self,
        transport,
        source: int = 0x2A,
        seq: int = 0x2711,
        reply_timeout: float = 1.0,
        read_slice_ms: int = 50,
    ) -> None:
        self.t = transport
        self.source = source
        self.seq = seq
        self.reply_timeout = reply_timeout
        self.read_slice_ms = read_slice_ms
        self.buffer = bytearray()
        self.pushes: list[Frame] = []  # frames that did not match a request
        self.last_tx: Frame | None = None

    # -- framing io --------------------------------------------------------

    def _next_seq(self) -> int:
        s = self.seq
        self.seq = (self.seq + 1) & 0xFFFF
        return s

    def send(self, receiver: int, cmd_set: int, cmd_id: int,
             payload: bytes = b"", cmd_type: int = CMD_TYPE_ACK) -> Frame:
        f = Frame(self.source, receiver, self._next_seq(), cmd_type,
                  cmd_set, cmd_id, payload)
        self.t.write(encode(f))
        self.last_tx = f
        return f

    def request(
        self,
        receiver: int,
        cmd_set: int,
        cmd_id: int,
        payload: bytes = b"",
        timeout: float | None = None,
    ) -> Frame | None:
        """Send an ACK request and wait for the matching reply.

        Matching rule (proven on the N3): reply carries sender/receiver
        swapped, the same seq, and the same (cmd_set, cmd_id). Frames that
        arrive but do not match are kept in :attr:`pushes`. Returns None on
        timeout — always bounded.
        """
        req = self.send(receiver, cmd_set, cmd_id, payload)
        deadline = time.monotonic() + (timeout or self.reply_timeout)
        while time.monotonic() < deadline:
            chunk = self.t.read(self.read_slice_ms)
            if not chunk:
                continue
            self.buffer += chunk
            while True:
                try:
                    frame, used = decode_stream(bytes(self.buffer))
                except Exception:
                    break  # NeedMoreData or unrecoverable garbage tail
                del self.buffer[:used]
                if self._matches(frame, req):
                    return frame
                self.pushes.append(frame)
        return None

    @staticmethod
    def _matches(reply: Frame, req: Frame) -> bool:
        return (
            reply.sender == req.receiver
            and reply.receiver == req.sender
            and reply.seq == req.seq
            and reply.cmd_set == req.cmd_set
            and reply.cmd_id == req.cmd_id
        )

    # -- proven read-only queries -----------------------------------------

    def get_version(self, target: int, timeout: float | None = None
                    ) -> tuple[VersionReply, bytes]:
        """`00/01` get-version; returns (decoded, raw reply payload)."""
        reply = self.request(target, 0x00, 0x01, timeout=timeout)
        if reply is None:
            return VersionReply(0xFF, None, ""), b""  # 0xFF = local timeout
        return decode_get_version(reply.payload), reply.payload

    def identity_xml(self, target: int = 0xBC, chunks: int = 24,
                     chunk_delay: float = 0.05) -> str | None:
        """Pull the firmware identity XML via `00/4F` chunk reads (max 24).

        Read-only; request shape is the proven one from 2026-11-26. The
        device serves the document head-first: each reply carries
        [status][size u32 LE][offset-from-END u32 LE][data]; the reply to
        request 0 anchors the total size (offset+size) and covers the
        document head (an IM*H firmware-signature blob), the final chunk
        covers the `</dji>` tail. Chunks are reassembled by offset; the
        regex scan is only a fallback.
        """
        pieces: dict[int, IdentityChunk] = {}
        total: int | None = None
        for i in range(chunks):
            payload = bytes([0x01, 0x00, i, 0x00, 0x00, 0xE8, 0x03, 0x00, 0x00])
            reply = self.request(target, 0x00, 0x4F, payload)
            if reply is not None:
                chunk = decode_identity_chunk(reply.payload)
                if chunk is not None and chunk.status == 0 and chunk.size:
                    if total is None:
                        total = chunk.offset + chunk.size
                    pieces[chunk.offset] = chunk
            time.sleep(chunk_delay)
            if total is not None:
                xml = self._assemble(pieces, total)
                if xml is not None:
                    return xml
        xml = (self._assemble(pieces, total) if total is not None else None)
        if xml is not None:
            return xml
        # incomplete coverage: fall back to the raw 26/11-style regex scan
        raw = b"".join(c.data for _, c in sorted(pieces.items(), reverse=True))
        return extract_identity_xml(raw)

    @staticmethod
    def _assemble(pieces: dict[int, IdentityChunk], total: int) -> str | None:
        """Place chunks at total-offset-size; return the XML once complete.

        The full document is an IM*H firmware-signature blob followed by
        the <dji> XML (proven on the 26/11 transcript), so NUL bytes are
        legitimate in the head region — completeness is judged by getting
        a NUL-free <?xml…</dji> span, not a NUL-free buffer.
        """
        doc = bytearray(total)
        for chunk in pieces.values():
            start = total - chunk.offset - chunk.size
            if start < 0 or start + chunk.size > total:
                return None
            doc[start : start + chunk.size] = chunk.data
        xml = extract_identity_xml(bytes(doc))
        if xml is not None and "\x00" not in xml:
            return xml
        return None

    def heartbeat(self, target: int = 0x1C, timeout: float | None = None
                  ) -> Frame | None:
        """PC-control heartbeat probe `00/00` payload `000020000000`.

        Documented in goggles-bridge for Goggles 2 PC mode; on the N3 it is
        a read-only probe whose silence is itself informative.
        """
        return self.request(target, 0x00, 0x00, bytes.fromhex("000020000000"),
                            timeout=timeout)

    def drain(self, seconds: float = 2.0) -> list[Frame]:
        """Listen read-only for device-initiated pushes for a bounded time."""
        deadline = time.monotonic() + seconds
        seen: list[Frame] = []
        while time.monotonic() < deadline:
            chunk = self.t.read(self.read_slice_ms)
            if not chunk:
                continue
            self.buffer += chunk
            while True:
                try:
                    frame, used = decode_stream(bytes(self.buffer))
                except Exception:
                    break
                del self.buffer[:used]
                seen.append(frame)
                if frame.cmd_type != CMD_TYPE_PUSH:
                    self.pushes.append(frame)
        return seen
