"""Frame codec tests — no hardware, no pyusb required.

Vectors come from two proven sources:
- grom-labs/toolya core/src/contract.rs test vector (byte-exact on the
  Goggles N3, 2026-11-26 live passes),
- tools/n3_adb_enable.py's selftest (same vector, table-driven CRC).
"""

import unittest

from duml.frame import (
    CMD_TYPE_ACK,
    VERSION_V1,
    Frame,
    FrameError,
    NeedMoreData,
    crc16,
    crc8,
    decode,
    decode_stream,
    encode,
)

TOOLYA_VECTOR = bytes.fromhex("550e04662a1b112740076401349d")
VOC_REGISTER = bytes.fromhex(
    "551b0475023cf4fe400088170000230041505000000000000258a63418"
)


class CrcTests(unittest.TestCase):
    def test_crc8_header_vector(self):
        self.assertEqual(crc8(TOOLYA_VECTOR[:3]), 0x66)

    def test_crc16_frame_vector(self):
        self.assertEqual(crc16(TOOLYA_VECTOR[:-2]), 0x9D34)

    def test_crc16_voc_register_vector(self):
        # from DJI-Unchained-VOC N3ControlPackets packet 2: the inner DUML
        # frame (the 0x34 0x18 outer LogicLink trailer is not part of it)
        frame = bytes.fromhex(
            "551b0475023cf4fe400088170000230041505000000000000258a6")
        self.assertEqual(frame[0], 0x55)
        self.assertEqual(frame[1] | ((frame[2] & 3) << 8), len(frame))
        self.assertEqual(crc8(frame[:3]), frame[3])
        self.assertEqual(crc16(frame[:-2]), frame[-2] | (frame[-1] << 8))

    def test_crc16_known_value(self):
        # computed with the seed 0x3692 / poly 0x8408 algorithm (verified
        # against the toolya tables); guards against algorithm drift
        self.assertEqual(crc16(b"123456789"), 0x7109)


class EncodeTests(unittest.TestCase):
    def test_toolya_vector(self):
        frame = Frame(sender=0x2A, receiver=0x1B, seq=0x2711,
                      cmd_type=CMD_TYPE_ACK, cmd_set=0x07, cmd_id=0x64,
                      payload=b"\x01")
        self.assertEqual(encode(frame), TOOLYA_VECTOR)

    def test_length_counts_whole_frame(self):
        wire = encode(Frame(0x2A, 0xBC, 1, CMD_TYPE_ACK, 0, 1, b""))
        self.assertEqual(wire[1] | ((wire[2] & 3) << 8), len(wire))

    def test_version_nibble_is_v1(self):
        wire = encode(Frame(0x2A, 0xBC, 1, CMD_TYPE_ACK, 0, 1, b"\x00" * 200))
        self.assertEqual(wire[2] >> 2, VERSION_V1)
        self.assertEqual(wire[2] & 3, (len(wire) >> 8) & 3)

    def test_oversized_frame_rejected(self):
        with self.assertRaises(FrameError):
            encode(Frame(0x2A, 0xBC, 1, CMD_TYPE_ACK, 0, 1, b"\x00" * 2000))


class DecodeTests(unittest.TestCase):
    def test_toolya_fields(self):
        frame, used = decode(TOOLYA_VECTOR)
        self.assertEqual(used, len(TOOLYA_VECTOR))
        self.assertEqual(frame.sender, 0x2A)
        self.assertEqual(frame.receiver, 0x1B)
        self.assertEqual(frame.seq, 0x2711)
        self.assertEqual(frame.cmd_type, 0x40)
        self.assertEqual(frame.route, (0x07, 0x64))
        self.assertEqual(frame.payload, b"\x01")

    def test_roundtrip_with_payload(self):
        f = Frame(0x2A, 0xBC, 0x1234, CMD_TYPE_ACK, 0x00, 0x4F,
                  bytes([1, 0, 5, 0, 0, 0xE8, 3, 0, 0]))
        back, used = decode(encode(f))
        self.assertEqual(back, f)
        self.assertEqual(used, len(encode(f)))

    def test_needs_more_data(self):
        with self.assertRaises(NeedMoreData):
            decode(TOOLYA_VECTOR[:7])

    def test_empty_buffer(self):
        with self.assertRaises(NeedMoreData):
            decode(b"")

    def test_crc16_corruption_detected(self):
        bad = bytearray(TOOLYA_VECTOR)
        bad[-1] ^= 0xFF
        with self.assertRaises(FrameError):
            decode(bytes(bad))

    def test_crc8_corruption_detected(self):
        bad = bytearray(TOOLYA_VECTOR)
        bad[3] ^= 0x01
        with self.assertRaises(FrameError):
            decode(bytes(bad))

    def test_bad_sync(self):
        with self.assertRaises(FrameError):
            decode(b"\x54" + TOOLYA_VECTOR[1:])


class StreamTests(unittest.TestCase):
    def test_resync_past_garbage(self):
        wire = encode(Frame(0x2A, 0xBC, 1, CMD_TYPE_ACK, 0, 1, b"\x01"))
        frame, used = decode_stream(b"xx\x00garbage" + wire)
        self.assertEqual(frame.payload, b"\x01")
        self.assertEqual(used, 10 + len(wire))

    def test_false_sync_skipped(self):
        # a stray 0x55 that fails the length sanity must not block decoding
        wire = encode(Frame(0x2A, 0xBC, 2, CMD_TYPE_ACK, 0, 0x88, b"\x19\x00"))
        frame, used = decode_stream(b"\x55\xff\x0f\x00" + wire)
        self.assertEqual(frame.route, (0x00, 0x88))
        self.assertEqual(used, 4 + len(wire))

    def test_back_to_back_frames(self):
        a = encode(Frame(0x2A, 0x1C, 1, CMD_TYPE_ACK, 0x00, 0x01))
        b = encode(Frame(0x1C, 0x2A, 1, 0xC0, 0x00, 0x01, b"\x00\x12"))
        buf = a + b
        f1, used1 = decode_stream(buf)
        self.assertEqual(f1.sender, 0x2A)
        f2, used2 = decode_stream(buf[used1:])
        self.assertEqual(f2.payload, b"\x00\x12")
        self.assertEqual(used1 + used2, len(buf))

    def test_incomplete_stream(self):
        with self.assertRaises(NeedMoreData):
            decode_stream(TOOLYA_VECTOR[:9])


if __name__ == "__main__":
    unittest.main()
