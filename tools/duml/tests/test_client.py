"""Client and payload tests with a scripted mock transport (no hardware).

Constants marked LIVE are exact bytes from the real Goggles N3 transcript
analysis/logs-2026-11-26/n3-identity-0x4f-20261126.bin, so the decoders are
pinned to observed device behaviour, not invented shapes.
"""

import os
import unittest

from duml.client import DumlClient
from duml.frame import CMD_TYPE_ACK, CMD_TYPE_PUSH, CMD_TYPE_REPLY, Frame, decode, encode
from duml.payload import (
    decode_get_version,
    decode_identity_chunk,
    decode_identity_push,
    extract_identity_xml,
    extract_serial,
)

TRANSCRIPT = os.path.join(
    os.path.dirname(__file__), "..", "..", "..",
    "analysis", "logs-2026-11-26", "n3-identity-0x4f-20261126.bin")


class MockTransport:
    """Feed scripted byte chunks back from read(); record writes."""

    def __init__(self, script: list[bytes] | None = None):
        self.script = list(script or [])
        self.writes: list[bytes] = []

    def write(self, data: bytes, timeout_ms: int = 1000) -> int:
        self.writes.append(data)
        return len(data)

    def read(self, timeout_ms: int = 100) -> bytes:
        return self.script.pop(0) if self.script else b""

    def close(self):
        pass


def reply_to(req_wire: bytes, payload: bytes) -> bytes:
    """Build the reply a device would send for a given request frame."""
    req, _ = decode(req_wire)
    rep = Frame(req.receiver, req.sender, req.seq, CMD_TYPE_REPLY,
                req.cmd_set, req.cmd_id, payload)
    return encode(rep)


class RequestTests(unittest.TestCase):
    def test_matching_reply_returned(self):
        t = MockTransport()
        c = DumlClient(t, source=0x2A, seq=0x2710)
        expected = reply_to(
            encode(Frame(0x2A, 0xBC, 0x2710, CMD_TYPE_ACK, 0, 1)),
            bytes.fromhex("00127a76333030"),
        )
        t.script = [expected]
        rep = c.request(0xBC, 0x00, 0x01)
        self.assertIsNotNone(rep)
        self.assertEqual(rep.seq, 0x2710)
        self.assertEqual(rep.sender, 0xBC)
        self.assertEqual(rep.payload[:2], bytes.fromhex("0012"))

    def test_timeout_returns_none_bounded(self):
        t = MockTransport()  # read() always returns b""
        c = DumlClient(t, reply_timeout=0.15, read_slice_ms=10)
        import time

        start = time.monotonic()
        rep = c.request(0xBC, 0x00, 0x01)
        elapsed = time.monotonic() - start
        self.assertIsNone(rep)
        self.assertLess(elapsed, 1.0, "timeout must be bounded")
        self.assertGreaterEqual(elapsed, 0.14)

    def test_unmatched_frames_kept_as_pushes(self):
        t = MockTransport()
        c = DumlClient(t, source=0x2A, seq=0x2710)
        req = encode(Frame(0x2A, 0xBC, 0x2710, CMD_TYPE_ACK, 0, 1))
        # LIVE shape: device-initiated 00/82 push, type 0x40 (wants ack)
        push = encode(Frame(0xBC, 0x2A, 0x06C4, CMD_TYPE_ACK, 0x00, 0x82,
                            b"ZV300\x00" + b"\x00" * 58))
        expected = reply_to(req, b"\x00\x01x")
        t.script = [push, expected]
        rep = c.request(0xBC, 0x00, 0x01)
        self.assertIsNotNone(rep)
        self.assertEqual(len(c.pushes), 1)
        self.assertEqual(c.pushes[0].route, (0x00, 0x82))

    def test_garbage_then_reply(self):
        t = MockTransport()
        c = DumlClient(t, source=0x2A, seq=0x2710)
        expected = reply_to(
            encode(Frame(0x2A, 0x1C, 0x2710, CMD_TYPE_ACK, 0, 1)),
            bytes.fromhex("001210"))
        t.script = [b"\x00\xde\xad\xbe\xef\x74" + expected]
        rep = c.request(0x1C, 0x00, 0x01)
        self.assertIsNotNone(rep)


class PayloadTests(unittest.TestCase):
    # LIVE: 00/01 reply payload from target 0x1F (26/11 transcript frame @0
    # and re-confirmed live 27/11): status, len 0x12, "zv300 gl Ver.A"
    # NUL-padded to 16, then trailing bytes. NO echo byte (see payload.py).
    LIVE_VERSION_PAYLOAD = bytes.fromhex(
        "00127a7633303020676c205665722e41000000000000e8030001010000c000")

    def test_live_version_payload(self):
        v = decode_get_version(self.LIVE_VERSION_PAYLOAD)
        self.assertTrue(v.ok)
        self.assertEqual(v.name, "zv300 gl Ver.A")
        self.assertEqual(v.extra_hex, "0000e8030001010000c000")

    def test_live_version_zv02(self):
        # LIVE 27/11: target 0xBC answers "zv300 gl Ver.02"
        v = decode_get_version(bytes.fromhex(
            "00127a7633303020676c205665722e303200183e000a183e000a010000c000"))
        self.assertTrue(v.ok)
        self.assertEqual(v.name, "zv300 gl Ver.02")

    def test_live_unsupported_e0(self):
        # LIVE: target 0x5C answers 00/01 with a single e0 payload byte
        v = decode_get_version(b"\xe0")
        self.assertFalse(v.ok)
        self.assertIn("E0", str(v))

    def test_live_serial_payload(self):
        # LIVE: 00/51 reply payload from target 0x5C (26/11 frame @44)
        payload = bytes.fromhex("001200001080f253455249414c4558414d504c453031")
        self.assertEqual(extract_serial(payload), "SERIALEXAMPLE01")

    def test_identity_chunk_header(self):
        # LIVE shape: status 0, size 256, offset-from-end 3104, then data
        payload = (b"\x00" + (256).to_bytes(4, "little") +
                   (3104).to_bytes(4, "little") + b"x" * 256)
        chunk = decode_identity_chunk(payload)
        self.assertIsNotNone(chunk)
        self.assertEqual(chunk.size, 256)
        self.assertEqual(chunk.offset, 3104)
        self.assertEqual(len(chunk.data), 256)
        self.assertTrue(chunk.data.startswith(b"x"))

    def test_identity_chunk_tail_and_empty(self):
        # LIVE tail chunk (26/11 @3934): size 32 offset 0 + "de_center>…"
        tail_data = b"de_center>\n    </device>\n</dji>\n"
        payload = b"\x00" + (32).to_bytes(4, "little") + b"\x00" * 4 + tail_data
        chunk = decode_identity_chunk(payload)
        self.assertEqual(chunk.size, 32)
        self.assertEqual(chunk.offset, 0)
        self.assertEqual(chunk.data, tail_data)
        # LIVE empty tail reply (@3988): all-zero 9-byte header
        empty = decode_identity_chunk(b"\x00" * 9)
        self.assertEqual(empty.size, 0)

    def test_xml_extraction(self):
        raw = (b'<?xml version="1.0" encoding="utf-8"?>\n<dji>'
               b'<device id="zv300"><firmware formal="01.00.1000"/>'
               b"</device></dji>\ntrailing")
        xml = extract_identity_xml(raw)
        self.assertIsNotNone(xml)
        self.assertIn("<dji>", xml)
        self.assertTrue(xml.endswith("</dji>"))

    def test_identity_push_decode(self):
        # LIVE shape (27/11 drain): payload IS "ZV300" NUL-padded + caps blob
        payload = (b"ZV300\x00" + b"\x00" * 28 +
                   bytes.fromhex("51c000000000000051c000000600"))
        s = decode_identity_push(payload)
        self.assertTrue(s.startswith("ZV300"))
        self.assertIn("+", s)


class IdentityReassemblyTests(unittest.TestCase):
    """Chunk reassembly by offset-from-END, pinned against the LIVE 26/11
    transcript when it is on disk."""

    def test_reassemble_synthetic_back_to_front(self):
        doc = b'<?xml version="1.0"?><dji><device id="zv300">' \
              b'<firmware formal="01.00.1000"/></device></dji>'
        # served back-to-front: the device answers request 0 with the head
        # (offset = total-size from END), the last data chunk covers the tail
        chunks = [
            b"\x00" + (len(doc) - 32).to_bytes(4, "little") +
            (32).to_bytes(4, "little") + doc[:-32],
            b"\x00" + (32).to_bytes(4, "little") + b"\x00" * 4 + doc[-32:],
        ]
        pieces = {}
        total = None
        for payload in chunks:
            c = decode_identity_chunk(payload)
            if total is None:
                total = c.offset + c.size
            pieces[c.offset] = c
        assembled = bytearray(total)
        for c in pieces.values():
            start = total - c.offset - c.size
            assembled[start:start + c.size] = c.data
        self.assertEqual(bytes(assembled), doc)
        self.assertIn('formal="01.00.1000"', extract_identity_xml(bytes(assembled)))


class LiveTranscriptTests(unittest.TestCase):
    """Decode the real 2026-11-26 transcript end-to-end when it is on disk."""

    @unittest.skipUnless(os.path.exists(TRANSCRIPT), "transcript not on disk")
    def test_transcript_frames_all_validate(self):
        from duml.frame import decode_stream

        with open(TRANSCRIPT, "rb") as fh:
            data = fh.read()
        self.assertEqual(len(data), 4362)
        off, count = 0, 0
        while off < len(data):
            frame, used = decode_stream(data[off:])
            self.assertGreater(used, 0)
            off += used
            count += 1
        self.assertEqual(off, len(data))
        self.assertEqual(count, 32)  # 24 x 00/4F replies, 4 x 00/82 pushes, etc.

    @unittest.skipUnless(os.path.exists(TRANSCRIPT), "transcript not on disk")
    def test_transcript_xml_extracts(self):
        from duml.frame import decode_stream

        with open(TRANSCRIPT, "rb") as fh:
            data = fh.read()
        raw = bytearray()
        off = 0
        while off < len(data):
            frame, used = decode_stream(data[off:])
            off += used
            if frame.route == (0x00, 0x4F):
                raw += frame.payload
        xml = extract_identity_xml(bytes(raw))
        self.assertIsNotNone(xml)
        self.assertIn('formal="01.00.1000"', xml)
        self.assertIn('id="zv300"', xml)
        self.assertIn("ZV300_E3T", xml)

    @unittest.skipUnless(os.path.exists(TRANSCRIPT), "transcript not on disk")
    def test_transcript_chunk_reassembly_clean(self):
        """The real chunks reassemble, by offset-from-END, into a document
        consisting of an IM*H signature blob followed by a clean <dji> XML
        — proving the header layout decode_identity_chunk implements."""
        from duml.frame import decode_stream

        with open(TRANSCRIPT, "rb") as fh:
            data = fh.read()
        pieces, total = {}, None
        off = 0
        while off < len(data):
            frame, used = decode_stream(data[off:])
            off += used
            if frame.route != (0x00, 0x4F):
                continue
            chunk = decode_identity_chunk(frame.payload)
            self.assertIsNotNone(chunk)
            self.assertEqual(chunk.status, 0)
            if chunk.size == 0:
                continue
            if total is None:
                total = chunk.offset + chunk.size
            pieces[chunk.offset] = chunk
        self.assertEqual(total, 3360)
        doc = bytearray(total)
        for chunk in pieces.values():
            start = total - chunk.offset - chunk.size
            doc[start:start + chunk.size] = chunk.data
        self.assertTrue(doc.startswith(b"IM*H"))  # firmware signature blob
        xml = extract_identity_xml(bytes(doc))
        self.assertIsNotNone(xml)
        self.assertNotIn("\x00", xml)  # the XML span itself is clean
        self.assertIn('formal="01.00.1000"', xml)
        self.assertIn("ZV300_E3T", xml)
        self.assertIn('id="1403"', xml)  # the GFSK module survives too


if __name__ == "__main__":
    unittest.main()
