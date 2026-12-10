#!/usr/bin/env python3
"""Offline unit tests for tools/fw_offset_finder.py (no device or DJI binaries required)."""
from __future__ import annotations

import struct
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fw_offset_finder as fof  # noqa: E402


def encode_sleb128(val: int) -> bytes:
    out = bytearray()
    while True:
        b = val & 0x7F
        val >>= 7
        if (val == 0 and (b & 0x40) == 0) or (val == -1 and (b & 0x40) != 0):
            out.append(b)
            break
        out.append(b | 0x80)
    return bytes(out)


class TestFwOffsetFinder(unittest.TestCase):
    def test_thumb2_bw_encoder_matches_g3_1600_cp_hook(self) -> None:
        # Verified G3 01.00.1600: CP idle wfi @ 0x70004118 -> CP hook @ 0x7006e500 == 0xb9f2f06a
        word = fof.encode_thumb2_bw(0x70004118, 0x7006E500)
        self.assertEqual(word, 0xB9F2F06A)
        # Backward jump sanity check (S bit = bit 10 of hw0 => 0xF400 under 0xFC00 mask)
        back = fof.encode_thumb2_bw(0x7006E500, 0x70004118)
        self.assertEqual((back & 0xFC00), 0xF400)

    def test_aps2_decoder_mixed_groups(self) -> None:
        buf = bytearray(b"APS2")
        buf += encode_sleb128(4)          # total = 4
        buf += encode_sleb128(0x6CC0000)  # initial offset
        # Group 1: 1 reloc, grouped by info (1027 RELATIVE) + has_addend
        buf += encode_sleb128(1)
        buf += encode_sleb128(1 | 8)
        buf += encode_sleb128(1027)
        buf += encode_sleb128(0xA30)      # offset -> 0x6cc0a30
        buf += encode_sleb128(0x1000)     # addend
        # Group 2: 3 relocs, grouped offset_delta (+8), ungrouped info
        buf += encode_sleb128(3)
        buf += encode_sleb128(2)
        buf += encode_sleb128(8)
        buf += encode_sleb128((10 << 32) | fof.R_AARCH64_GLOB_DAT)  # 0x6cc0a38
        buf += encode_sleb128((11 << 32) | fof.R_AARCH64_GLOB_DAT)  # 0x6cc0a40
        buf += encode_sleb128((12 << 32) | fof.R_AARCH64_ABS64)     # 0x6cc0a48

        got = fof.decode_aps2_relocations(bytes(buf), {10, 11})
        self.assertEqual(len(got), 2)
        self.assertEqual(got[0][:3], (0x6CC0A38, fof.R_AARCH64_GLOB_DAT, 10))
        self.assertEqual(got[1][:3], (0x6CC0A40, fof.R_AARCH64_GLOB_DAT, 11))

    def test_imh_header_parser(self) -> None:
        hdr = bytearray(0x100)
        hdr[0:4] = b"IM*H"
        struct.pack_into("<I", hdr, 0x04, 2)
        struct.pack_into("<I", hdr, 0x08, 0x4D7A0)
        struct.pack_into("<I", hdr, 0x10, 0xE0)
        struct.pack_into("<I", hdr, 0x18, 0x4D540)
        hdr[0x28:0x30] = b"PRAKTBIE"
        hdr[0x40:0x42] = b"ap"
        hdr[0x60:0x64] = b"TBLD"
        struct.pack_into("<I", hdr, 0x98, 0xC529992D)
        hdr[0xC0:0xC4] = b"BLLK"
        struct.pack_into("<I", hdr, 0xC8, 0x4D52C)
        parsed = fof.parse_imh_header(bytes(hdr))
        self.assertTrue(parsed["is_imh"])
        self.assertEqual(parsed["name"], "ap")
        self.assertEqual(parsed["section_tag"], "BLLK")
        self.assertEqual(parsed["section_size"], 0x4D52C)
        self.assertEqual(parsed["plain_cksum"], "0xc529992d")

    def test_lk_bllk_tbb_finder(self) -> None:
        blob = bytearray(0x200)
        # cmp r5, #10; bhi +0x10; tbb [pc, r5]
        blob[0x40:0x48] = bytes.fromhex("0a2d08d8dfe805f0")
        blob[0x48:0x53] = bytes.fromhex("210657575757573557574b")
        res = fof.analyze_lk_bllk(bytes(blob), base=0x61100000)
        o = res["offsets"]
        self.assertEqual(o["tbb_table"], 0x61100048)
        self.assertEqual(o["dump_enable_addr"], 0x61100049)
        self.assertEqual(o["dump_val"], 0x57)
        self.assertEqual(o["boot_val"], 0x06)
        self.assertEqual(len(o["boot_bypass_addrs"]), 7)
        self.assertNotIn(0x61100049, o["boot_bypass_addrs"])

    def test_cp_finder_and_shifted_hook_load(self) -> None:
        blob = bytearray(0x6E820)
        blob[0x4200:0x4204] = bytes.fromhex("30bffde7")
        res = fof.analyze_cp(bytes(blob))
        o = res["offsets"]
        self.assertEqual(o["CP_IDLE_WFI"], 0x70004200)
        self.assertEqual(o["CP_HOOK_LOAD"], 0x7006E900)
        self.assertEqual(res["checks"]["cp_itcm_free_bytes"], 0x70070000 - 0x7006E900)
        self.assertEqual(o["CP_HOOK_BRANCH_WORD"], fof.encode_thumb2_bw(0x70004200, 0x7006E900))

    def test_l1c_bllk_band4_and_link_ctx(self) -> None:
        blob = bytearray(0x1000)
        # Primary Band 4 table at +0x100 (entry1 at +0x10c)
        struct.pack_into("<IIIIIII", blob, 0x100,
                         0x09EA08EC, 0x00537730, 1000,
                         0x0A8009EB, 0x00575D3C, 1000,
                         0x0AB30A81)
        # Secondary Band 4 table at +0x200
        struct.pack_into("<II", blob, 0x200, 0x08EC0888, 0x0A8109EB)
        # 25 DTCM literal refs to 0x20087100
        for i in range(25):
            struct.pack_into("<I", blob, 0x400 + i * 4, 0x20087100)
        res = fof.analyze_l1c_bllk(bytes(blob))
        o = res["offsets"]
        self.assertEqual(o["L1C_CHECK_ADDR"], 0x7100010C)
        self.assertEqual(o["band4_pri_0"], 0x71000100)
        self.assertEqual(o["band4_pri_3"], 0x71000118)
        self.assertEqual(o["band4_sec_0"], 0x71000200)
        self.assertEqual(o["band4_sec_3"], 0x71000218)
        self.assertEqual(o["g_link_ctx"], 0x71287100)
        self.assertEqual(o["G3_SCAN_SLOT0_A"], 0x71287100 + 0xA88)
        self.assertTrue(res["checks"]["band4_pri_neighbors_ok"])

    def test_l1c2_stock_and_patched_both_match(self) -> None:
        def make_l1c2(patched: bool) -> bytes:
            blob = bytearray(0x1000)
            # CRC ERR DUMP string + 2 DTCM literals
            blob[0x40:0x59] = b"[CRC ERR DUMP] RXDFE DUMP"
            struct.pack_into("<II", blob, 0x60, 0x20003700, 0x20002800)
            # RF struct literal before rxst_1
            struct.pack_into("<I", blob, 0x1D8, 0x20049000)
            # rxst_1 at +0x210
            blob[0x20C:0x210] = bytes.fromhex("00fb1c22")
            blob[0x210:0x214] = bytes.fromhex("4ff0020a" if patched else "b2fbf1fa")
            blob[0x214:0x218] = bytes.fromhex("96f82220")
            # rxst_2 at +0x298 (instruction straddles +0x29a)
            blob[0x292:0x29A] = bytes.fromhex("b1fbf9f209fb1210")
            blob[0x29A:0x29E] = bytes.fromhex("4ff0020a" if patched else "b2fbf1fa")
            blob[0x29E:0x2A0] = bytes.fromhex("2698")
            # rxst_3 at +0x360
            blob[0x360:0x364] = bytes.fromhex("4ff0020a" if patched else "b2fbf1fa")
            blob[0x364:0x36E] = bytes.fromhex("b0f5b46f06d9002000e0")
            # rxst_4 at +0x390 (stock 0x90 vs patched 0xa0)
            reg_b = "a0" if patched else "90"
            blob[0x38A:0x39D] = bytes.fromhex(f"b9f1000f84f80e{reg_b}0fd1e07b80f00100e073")
            # dsp_ipc_bl at +0x500
            blob[0x500:0x504] = bytes.fromhex("00bf00bf" if patched else "0bf09dfa")
            blob[0x504:0x510] = bytes.fromhex("17b0bde8f08f80f81bb371e7")
            return bytes(blob)

        for patched in (False, True):
            res = fof.analyze_l1c2(make_l1c2(patched), base=0x73018000)
            o = res["offsets"]
            self.assertEqual(o["L1C_RXDFE_DUMP_CTL"], 0x71203700)
            self.assertEqual(o["L1C_DUMP_BASE_PTR"], 0x71202800)
            self.assertEqual(o["L1C_RF_DWELL_MS"], 0x71249058)
            self.assertEqual(o["L1C_RF_RX_STATE"], 0x7124905C)
            self.assertEqual(o["L1C_RF_CUR_NF"], 0x7124908C)
            self.assertEqual(o["rxst_1"], 0x73018210)
            self.assertEqual(o["rxst_2"], 0x73018298)
            self.assertEqual(o["rxst_3"], 0x73018360)
            self.assertEqual(o["rxst_4"], 0x73018390)
            self.assertEqual(o["dsp_ipc_bl"], 0x73018500)
            self.assertEqual(res["patches"]["rxst_2"]["patch_word_0"], "0xf04f1012")
            self.assertEqual(res["patches"]["rxst_2"]["patch_word_1"], "0x98260a02")
            self.assertEqual(res["patches"]["rxst_4"]["patch_word"], "0xd10fa00e")
            self.assertEqual(res["patches"]["rxst_4"]["already_patched"], patched)

    def test_ap_finder_synthetic(self) -> None:
        blob = bytearray(0x2000)
        blob[0x1800:0x1809] = b"omc_init\x00"
        struct.pack_into("<I", blob, 0x898, 0x00001235)  # STOCK_OMC_INIT
        struct.pack_into("<I", blob, 0x89C, 0x00001800)  # pointer to "omc_init"
        blob[0x1820:0x182A] = b"<%u.%03u>\x00"
        blob[0x400:0x404] = bytes.fromhex("0fb42de9")
        struct.pack_into("<I", blob, 0x480, 0x00001820)
        blob[0x600:0x60C] = bytes.fromhex("2de9f04106000fd00a4f0024")
        blob[0x650:0x654] = bytes.fromhex("70b50d46")
        blob[0x680:0x692] = bytes.fromhex("30b46ff47a7570b1448a4cb15ab14468a468")
        blob[0x700:0x712] = bytes.fromhex("30b46ff47a7570b1448a4cb15ab14468e468")
        blob[0x800:0x806] = bytes.fromhex("0148c0687047")
        blob[0x80C:0x80E] = bytes.fromhex("10b5")
        blob[0x812:0x818] = bytes.fromhex("0148c06810bd")
        blob[0x900:0x906] = bytes.fromhex("10b5040013d0")
        blob[0xA00:0xA08] = bytes.fromhex("2de9f04f5fea000b")
        blob[0x1840:0x184B] = b"usb0bulk10\x00"
        res = fof.analyze_ap(bytes(blob))
        o = res["offsets"]
        self.assertEqual(o["OMC_CHECK_ADDR"], 0x894)
        self.assertEqual(o["OMC_SLOT"], 0x898)
        self.assertEqual(o["STOCK_OMC_INIT"], 0x1235)
        self.assertEqual(o["AP_LOG"], 0x401)
        self.assertEqual(o["DEV_FIND_NAME"], 0x601)
        self.assertEqual(o["DEV_OPEN_ID"], 0x651)
        self.assertEqual(o["DEV_READ"], 0x681)
        self.assertEqual(o["DEV_WRITE"], 0x701)
        self.assertEqual(o["XTASK_GET_TICK"], 0x801)
        self.assertEqual(o["VTASK_DELAY"], 0x901)
        self.assertEqual(o["KAL_TASK_CREATE"], 0xA01)
        self.assertTrue(res["checks"]["has_usb0bulk10"])
        self.assertTrue(res["checks"]["hook_0x51000_free"])

    def test_za530_lite_diagnosis_detects_non_o4_lite_aircraft_pairing(self) -> None:
        inv = {
            "files": {
                "bootarea.img": {"md5": "000ef178fc76a6ef0a7dce285d8feb6b"},
                "ap.img": {"md5": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},  # e.g., O4 Pro active!
                "za530_pro/ap.img": {"md5": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
                "za530_lite/ap.img": {"md5": "249906dccd4c0ed89625fafa3d93d1a0"},
                "za530_lite/cp.img": {"md5": "9748e6d2c824e9e11263d0e8c1a5a9d0"},
                "za530_lite/l1c.img": {"md5": "6a19b475a2ab1162c427152bae67b5b4"},
            }
        }
        diag = fof._diagnose_modem_inventory(inv)
        self.assertEqual(diag["verdict"], "READY_VIA_ZA530_LITE")
        self.assertEqual(diag["active_aircraft_sets"], ["za530_pro"])

    def test_bundle_path_safety_filter_blocks_cali_and_traversal(self) -> None:
        self.assertTrue(fof.is_safe_bundle_path("report.json"))
        self.assertTrue(fof.is_safe_bundle_path("modem/za530_lite/ap.img"))
        self.assertFalse(fof.is_safe_bundle_path("/cali/sdr/nvram/rf_nvram.bin"))
        self.assertFalse(fof.is_safe_bundle_path("modem/cali/rf_nvram.bin"))
        self.assertFalse(fof.is_safe_bundle_path("modem/amt.bin"))
        self.assertFalse(fof.is_safe_bundle_path("../etc/passwd"))
        self.assertFalse(fof.is_safe_bundle_path("wifi/wpa_supplicant.conf"))

    def test_analyze_tarball_bundle_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tar_p = Path(td) / "bundle.tar.gz"
            cp_blob = bytearray(0x6E490)
            cp_blob[0x4118:0x411C] = bytes.fromhex("30bffde7")
            with tarfile.open(tar_p, "w:gz") as tf:
                fof._tar_add_bytes(tf, "cp.bin", bytes(cp_blob))
            rep = fof.analyze_path(tar_p)
            self.assertEqual(rep["components"]["cp"]["offsets"]["CP_IDLE_WFI"], 0x70004118)
            self.assertEqual(rep["components"]["cp"]["offsets"]["CP_HOOK_LOAD"], 0x7006E500)
            self.assertEqual(rep["components"]["cp"]["offsets"]["CP_HOOK_BRANCH_WORD"], 0xB9F2F06A)
            code = fof.emit_code_snippets(rep)
            self.assertIn("0xb9f2f06a", code)


    def test_online_adb_devices_serial_filter(self) -> None:
        orig = fof.subprocess.check_output
        fof.subprocess.check_output = lambda *a, **k: (
            "List of devices attached\nSERIALA\tdevice\nSERIALB\tunauthorized\nSERIALC\tdevice\n"
        )
        try:
            self.assertEqual(fof._online_adb_devices(None), ["SERIALA", "SERIALC"])
            self.assertEqual(fof._online_adb_devices("SERIALC"), ["SERIALC"])
            self.assertEqual(fof._online_adb_devices("SERIALB"), [])   # present but not "device"
            self.assertEqual(fof._online_adb_devices("NOPE"), [])
        finally:
            fof.subprocess.check_output = orig

    def test_ensure_adb_online_no_device_without_auto_root(self) -> None:
        orig = fof.subprocess.check_output
        fof.subprocess.check_output = lambda *a, **k: "List of devices attached\n"
        try:
            with self.assertRaises(RuntimeError):
                fof._ensure_adb_online(None, auto_root=False)
        finally:
            fof.subprocess.check_output = orig


if __name__ == "__main__":
    unittest.main(verbosity=2)
