#!/usr/bin/env python3
"""
AnalG3N Automated Firmware Offset Finder & Community Bundle Collector.

Helps diagnose firmware / MD5 mismatches on DJI Goggles 3 (e3t_zv902) and
Goggles N3 (e3t_zv300), automatically recover every AnalG3N UI and receive-only
Sparrow2 SDR offset from firmware binaries, and package privacy-safe bundles
so new firmware builds can be supported quickly.

Strictly scoped to AnalG3N UI mods (libew_gls.so, gps.default.so) and
receive-only Sparrow2 radio offsets (lk_bllk, ap, cp, l1c_bllk, l1c2).
Never collects /cali/ factory calibration, serial numbers, MAC addresses,
Wi-Fi configs, or flight logs.

Subcommands:
  collect   Inspect a connected goggles over ADB (100% read-only):
              - Checks device model, firmware build, and every Sparrow2
                aircraft modem set (immediately detects the common case where
                za530_lite/ap.img already matches 01.00.1600 even when paired
                to O4 Pro / Avata 2 / O3 / Neo).
              - Pulls libew_gls.so & gps.default.so to a temp dir and resolves
                all UI/boot-hook offsets locally.
              - Optionally packages a privacy-safe .tar.gz bundle (--bundle)
                for sharing with maintainers.
  analyze   Analyze a local directory or .tar.gz/.zip archive of firmware
            binaries (libew_gls.so, gps.default.so, lk_bllk.bin, ap.bin,
            cp.bin, l1c_bllk.bin, l1c2.bin, *.img) and compare every offset
            against the verified 01.00.1600 baseline. Use --emit-code to
            generate ready-to-paste C #defines and s2_rf_switch.sh snippets.

Examples:
  # End user hitting an MD5 mismatch (read-only diagnosis + privacy-safe bundle):
  python3 tools/fw_offset_finder.py collect --bundle g3_fw_bundle.tar.gz

  # One-shot on Goggles 3 (no ADB up yet): trigger the DUML root-ADB enable first:
  python3 tools/fw_offset_finder.py collect --auto-root --bundle g3_fw_bundle.tar.gz

  # Also include the small Sparrow2 modem .img files (still zero /cali/ or PII):
  python3 tools/fw_offset_finder.py collect --bundle g3_fw_bundle.tar.gz --include-modem-imgs

  # Maintainer analyzing a user's bundle or local dump folder:
  python3 tools/fw_offset_finder.py analyze g3_fw_bundle.tar.gz --emit-code
  python3 tools/fw_offset_finder.py analyze ./fw_dumps --json-out offsets.json --emit-code

Zero external dependencies (Python 3.9+ standard library only).
License: GPL-3.0-or-later.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import time
import tempfile
import zipfile
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

# ---- Verified Goggles 3 (e3t_zv902, fw 01.00.1600 / 10.00.67.17) baseline ----

BASELINE_G3_1600: dict[str, Any] = {
    "name": "Goggles 3 (e3t_zv902, fw 01.00.1600 / 10.00.67.17)",
    "hashes": {
        "bootarea.img": "000ef178fc76a6ef0a7dce285d8feb6b",
        "za530_lite/ap.img": "249906dccd4c0ed89625fafa3d93d1a0",
        "za530_lite/cp.img": "9748e6d2c824e9e11263d0e8c1a5a9d0",
        "za530_lite/l1c.img": "6a19b475a2ab1162c427152bae67b5b4",
        "libew_gls.so": "6f9dbbb92ca4dc56c1e877283b8c3190",
    },
    "libew_gls": {
        "vmt_uav_switch": 0x6C94EC0,
        "vmt_slot_size": 11,
        "vmt_slot_at": 12,
        "got_get_uav": 0x6CC0A38,
        "got_set_uav": 0x6CC0A40,
        "got_get_delta": 0x2BB78,
        "got_set_delta": 0x2BB80,
        "ds_off_cur_idx": 0x230,
        "ds_off_lut_count": 0x26C,
        "ds_off_syncing": 0x271,
        "item_size": 0x98,
        "battery_pct_off": 0x2C,
    },
    "lk_bllk": {
        "tbb_table": 0x6110BCC8,
        "dump_enable_addr": 0x6110BCC9,
        "dump_val": 0x57,
        "boot_val": 0x06,
        "boot_bypass_addrs": [
            0x6110BCCA, 0x6110BCCB, 0x6110BCCC, 0x6110BCCD,
            0x6110BCCE, 0x6110BCD0, 0x6110BCD1,
        ],
    },
    "ap": {
        "OMC_CHECK_ADDR": 0x00000894,
        "OMC_SLOT": 0x00000898,
        "STOCK_OMC_INIT": 0x0000A625,
        "AP_LOG": 0x00006409,
        "KAL_TASK_CREATE": 0x0001E3D1,
        "VTASK_DELAY": 0x00031809,
        "XTASK_GET_TICK": 0x000350ED,
        "DEV_FIND_NAME": 0x0000E311,
        "DEV_OPEN_ID": 0x0000E36D,
        "DEV_READ": 0x0000E399,
        "DEV_WRITE": 0x0000E425,
    },
    "cp": {
        "CP_IDLE_WFI": 0x70004118,
        "CP_HOOK_LOAD": 0x7006E500,
        "CP_HOOK_BRANCH_WORD": 0xB9F2F06A,
    },
    "l1c_bllk": {
        "L1C_CHECK_ADDR": 0x71047084,
        "band4_pri_0": 0x71047078,
        "band4_pri_1": 0x71047084,
        "band4_pri_2": 0x71047088,
        "band4_pri_3": 0x71047090,
        "band4_sec_0": 0x710493F4,
        "band4_sec_1": 0x710493F8,
        "band4_sec_2": 0x71049408,
        "band4_sec_3": 0x7104940C,
        "g_link_ctx": 0x71286028,
        "G3_SCAN_SLOT0_A": 0x71286AB0,
        "G3_SCAN_SLOT1_A": 0x71286AB8,
        "G3_SCAN_SLOT1_BW": 0x71286ABC,
        "G3_SCAN_SLOT0_B": 0x71286AC4,
        "G3_SCAN_SLOT1_B": 0x71286AC8,
    },
    "l1c2": {
        "L1C_DUMP_BASE_PTR": 0x71202780,
        "L1C_RXDFE_DUMP_CTL": 0x71203634,
        "L1C_RF_DWELL_MS": 0x71248F48,
        "L1C_RF_RX_STATE": 0x71248F4C,
        "L1C_RF_CUR_NF": 0x71248F7C,
        "rxst_1": 0x7302A710,
        "rxst_2": 0x7302A798,
        "rxst_3": 0x7302A860,
        "rxst_4": 0x7302A890,
        "dsp_ipc_bl": 0x730572E4,
    },
}

# Verified Goggles N3 (e3t_zv300, fw 01.00.0900) reference subset
BASELINE_N3_0900: dict[str, Any] = {
    "name": "Goggles N3 (e3t_zv300, fw 01.00.0900)",
    "libew_gls": {
        "vmt_uav_switch": 0x61F6500,
        "vmt_slot_size": 0xB,
        "vmt_slot_at": 0xC,
        "got_get_uav": 0x6318B08,
        "got_set_uav": 0x6318B10,
        "got_get_delta": 0x122608,
        "got_set_delta": 0x122610,
        "ds_off_cur_idx": 0x230,
        "ds_off_lut_count": 0x26C,
        "ds_off_syncing": 0x271,
        "item_size": 0x98,
        "battery_pct_off": 0x2C,
    },
    "ap": {
        "OMC_CHECK_ADDR": 0x0000088C,
        "OMC_SLOT": 0x00000890,
        "STOCK_OMC_INIT": 0x00028781,
        "AP_LOG": 0x0000587D,
        "KAL_TASK_CREATE": 0x00023391,
        "VTASK_DELAY": 0x0003A7D9,
        "XTASK_GET_TICK": 0x0003F6E9,
        "DEV_FIND_NAME": 0x0000E4CD,
        "DEV_OPEN_ID": 0x0000E529,
        "DEV_READ": 0x0000E555,
        "DEV_WRITE": 0x0000E5E1,
    },
    "l1c_bllk": {
        "L1C_CHECK_ADDR": 0x71047E3C,
    },
}

# Non-identifying Android build properties safe to collect for firmware matching
SAFE_BUILD_PROPS = (
    "ro.product.device",
    "ro.product.model",
    "ro.product.name",
    "ro.product.board",
    "ro.dji.build.version",
    "ro.build.version.incremental",
    "ro.build.display.id",
    "ro.build.fingerprint",
    "ro.build.date",
    "ro.build.type",
    "ro.build.version.release",
    "ro.build.version.sdk",
    "ro.product.cpu.abi",
    "ro.boot.hardware",
    "ro.hardware",
    "ro.product.locale",
    "persist.sys.country",
    "ro.dji.region",
)

# Strict allowlist of filenames permitted in a privacy-safe bundle
ALLOWED_MODEM_FILENAMES = {
    "bootarea.img",
    "ap.img",
    "cp.img",
    "l1c.img",
    "dsp.img",
    "scp.img",
    "ipc.bin",
    "pwr.bin",
}

FORBIDDEN_BUNDLE_PATH_TOKENS = (
    "/cali/",
    "nvram",
    "amt.bin",
    "share_info.bin",
    "wpa_supplicant",
    "wifi",
    "flight",
    "serial",
    "persist",
    "keystore",
)

# ELF / Android relocation constants
SHT_DYNSYM = 11
SHT_RELA = 4
SHT_ANDROID_RELA = 0x60000002
PT_LOAD = 1
PT_DYNAMIC = 2
DT_NEEDED = 1
DT_STRTAB = 5
DT_SYMTAB = 6
DT_STRSZ = 10
R_AARCH64_ABS64 = 257
R_AARCH64_GLOB_DAT = 1025

OLD_GPS_NEEDED = b"libandroid_net.so\x00"
NEW_GPS_NEEDED = b"/vendor/odji/b.so\x00"


# ---- Small binary helpers ----

def md5_bytes(data: bytes) -> str:
    return hashlib.md5(data).hexdigest()


def md5_file(path: Path) -> str:
    h = hashlib.md5()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def u32_at(buf: bytes, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def u16_at(buf: bytes, off: int) -> int:
    return struct.unpack_from("<H", buf, off)[0]


def find_all(buf: bytes, needle: bytes, start: int = 0, end: int | None = None) -> list[int]:
    if end is None:
        end = len(buf)
    hits: list[int] = []
    pos = start
    while pos < end:
        idx = buf.find(needle, pos, end)
        if idx < 0:
            break
        hits.append(idx)
        pos = idx + 1
    return hits


def encode_thumb2_bw(src_addr: int, dst_addr: int) -> int:
    """Encode a Thumb-2 unconditional branch b.w (T4 encoding) as a LE u32 word.

    Matches ARMv7-M Architecture Reference Manual T4 encoding:
      offset = dst - (src + 4), range [-16 MiB, +16 MiB - 2], even.
      Returns (hw1 << 16) | hw0 so `mw <src_addr> 0x<ret>` writes bytes hw0 then hw1.
    """
    diff = dst_addr - (src_addr + 4)
    if (diff & 1) != 0 or diff < -(1 << 24) or diff > (1 << 24) - 2:
        raise ValueError(f"Thumb-2 b.w out of range: 0x{src_addr:x} -> 0x{dst_addr:x}")
    imm = diff & 0x1FFFFFF
    s = (imm >> 24) & 1
    i1 = (imm >> 23) & 1
    i2 = (imm >> 22) & 1
    imm10 = (imm >> 12) & 0x3FF
    imm11 = (imm >> 1) & 0x7FF
    j1 = (i1 ^ 1) ^ s
    j2 = (i2 ^ 1) ^ s
    hw0 = 0xF000 | (s << 10) | imm10
    hw1 = 0x9000 | (j1 << 13) | (1 << 12) | (j2 << 11) | imm11
    return (hw1 << 16) | hw0


def decode_sleb128(buf: bytes, pos: int) -> tuple[int, int]:
    res = 0
    shift = 0
    n = len(buf)
    while pos < n:
        b = buf[pos]
        pos += 1
        res |= (b & 0x7F) << shift
        shift += 7
        if (b & 0x80) == 0:
            if b & 0x40:
                res |= -(1 << shift)
            return res, pos
    return res, pos


def decode_aps2_relocations(buf: bytes, wanted_sidxs: set[int]) -> list[tuple[int, int, int, int]]:
    """Decode Android APS2 packed .rela.dyn, returning (r_offset, r_type, sym_idx, r_addend)
    for every relocation referencing a symbol index in wanted_sidxs."""
    if len(buf) < 6 or buf[:4] != b"APS2":
        return []
    pos = 4
    total, pos = decode_sleb128(buf, pos)
    offset, pos = decode_sleb128(buf, pos)
    addend = 0
    done = 0
    out: list[tuple[int, int, int, int]] = []
    while done < total and pos < len(buf):
        g_size, pos = decode_sleb128(buf, pos)
        g_flags, pos = decode_sleb128(buf, pos)
        if g_size <= 0 or g_size > total - done:
            break
        grouped_info = bool(g_flags & 1)
        grouped_delta = bool(g_flags & 2)
        grouped_addend = bool(g_flags & 4)
        has_addend = bool(g_flags & 8)

        g_delta = 0
        g_info = 0
        if grouped_delta:
            g_delta, pos = decode_sleb128(buf, pos)
        if grouped_info:
            g_info, pos = decode_sleb128(buf, pos)
        if has_addend and grouped_addend:
            delta_a, pos = decode_sleb128(buf, pos)
            addend += delta_a
        elif not has_addend:
            addend = 0

        for _ in range(g_size):
            if grouped_delta:
                offset += g_delta
            else:
                d_off, pos = decode_sleb128(buf, pos)
                offset += d_off
            if grouped_info:
                info = g_info
            else:
                info, pos = decode_sleb128(buf, pos)
            if has_addend and not grouped_addend:
                d_add, pos = decode_sleb128(buf, pos)
                addend += d_add
            info_u = info & 0xFFFFFFFFFFFFFFFF
            r_type = info_u & 0xFFFFFFFF
            s_idx = (info_u >> 32) & 0xFFFFFFFF
            if s_idx in wanted_sidxs:
                out.append((offset & 0xFFFFFFFFFFFFFFFF, r_type, s_idx, addend))
            done += 1
    return out


# ---- 1. IM*H container header parser (Sparrow2 *.img files) ----

def parse_imh_header(data: bytes) -> dict[str, Any]:
    """Parse DJI Sparrow2 IM*H container header (first 256+ bytes suffice)."""
    if len(data) < 0xE0 or data[:4] != b"IM*H":
        return {"is_imh": False, "magic_hex": data[:4].hex()}

    hdr_ver = u32_at(data, 0x04)
    img_size = u32_at(data, 0x08)
    hdr_size = u32_at(data, 0x10)
    payload_size = u32_at(data, 0x18)
    crypto_tag = data[0x28:0x30].decode("ascii", "ignore").rstrip("\x00")
    img_name = data[0x40:0x60].split(b"\x00", 1)[0].decode("ascii", "ignore")
    part_tag = data[0x60:0x68].split(b"\x00", 1)[0].decode("ascii", "ignore")
    plain_cksum = u32_at(data, 0x98)
    digest_hex = data[0xA0:0xC0].hex()
    sec_tag = data[0xC0:0xC8].split(b"\x00", 1)[0].decode("ascii", "ignore")
    sec_size = u32_at(data, 0xC8)
    sec_load = u32_at(data, 0xCC)

    return {
        "is_imh": True,
        "header_version": hdr_ver,
        "image_size": img_size,
        "header_size": hdr_size,
        "payload_size": payload_size,
        "crypto_tag": crypto_tag,
        "name": img_name,
        "part_tag": part_tag,
        "plain_cksum": f"0x{plain_cksum:08x}",
        "payload_digest": digest_hex,
        "section_tag": sec_tag,
        "section_size": sec_size,
        "section_load": f"0x{sec_load:08x}",
    }


# ---- 2. libew_gls.so analyzer (AArch64 ELF64 + Android APS2 + prologue decode) ----

REQUIRED_EW_SYMBOLS: dict[str, list[str]] = {
    "switch_aircraft": [
        "__vmt_DuStatusMenuUavSwitchItemMenuDataSource",
        "DuStatusMenuUavSwitchItemMenuDataSource_Size",
        "DuStatusMenuUavSwitchItemMenuDataSource_At",
        "DuStatusMenuUavSwitchDataSource_OnGetToSetUavType",
        "DuStatusMenuUavSwitchDataSource_OnSetToSetUavType",
        "DuStatusMenuUavSwitchDataSource_DismissCurrentMenu",
        "__vmt_MxBindableMenuItemData",
    ],
    "sdr_view_battery": [
        "EwGetAutoObject",
        "EwLockObject",
        "DeviceMiscgGlassBattery",
        "__vmt_DeviceMiscGlassBattery",
        "DeviceMiscGlassBattery_OnGetPercent",
    ],
    "display_hook": [
        "DeviceDisplayBackLightControlMode_set_func",
    ],
    "cal_hide": [
        "DuStringshms_capsule_camera_calibration_abnormal",
        "DuStringshms_capsule_camera_not_calibration",
    ],
}


def analyze_libew_gls(path: Path) -> dict[str, Any]:
    """Resolve every UI/switch-aircraft/battery offset from libew_gls.so."""
    data = path.read_bytes()
    res: dict[str, Any] = {
        "file": path.name,
        "size": len(data),
        "md5": md5_bytes(data),
        "symbols": {},
        "missing_symbols": {},
        "offsets": {},
        "warnings": [],
    }
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        res["error"] = "Not a 64-bit little-endian ELF"
        return res

    e_machine = u16_at(data, 18)
    if e_machine != 183:  # EM_AARCH64
        res["warnings"].append(f"Unexpected ELF machine {e_machine} (expected 183 AArch64)")

    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", data, 54)

    loads: list[tuple[int, int, int]] = []
    for i in range(e_phnum):
        p_type, _p_flags, p_off, p_vaddr, _p_paddr, p_filesz, _p_memsz, _p_align = struct.unpack_from(
            "<IIQQQQQQ", data, e_phoff + i * e_phentsize
        )
        if p_type == PT_LOAD:
            loads.append((p_vaddr, p_off, p_filesz))

    def vaddr_to_off(va: int) -> int | None:
        for v, o, s in loads:
            if v <= va < v + s:
                return o + (va - v)
        return None

    sections: list[tuple[str, int, int, int, int]] = []
    shstr_sec = struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + e_shstrndx * e_shentsize)
    shstr = data[shstr_sec[4]: shstr_sec[4] + shstr_sec[5]]
    sec_by_name: dict[str, tuple[int, int, int]] = {}
    for i in range(e_shnum):
        sh_name, sh_type, _sh_flags, sh_addr, sh_offset, sh_size, *_ = struct.unpack_from(
            "<IIQQQQIIQQ", data, e_shoff + i * e_shentsize
        )
        end = shstr.find(b"\x00", sh_name)
        nm = shstr[sh_name:end].decode("utf-8", "ignore")
        sections.append((nm, sh_type, sh_addr, sh_offset, sh_size))
        sec_by_name[nm] = (sh_type, sh_offset, sh_size)

    if ".dynsym" not in sec_by_name or ".dynstr" not in sec_by_name:
        res["error"] = "Missing .dynsym or .dynstr section"
        return res

    _, dynsym_off, dynsym_sz = sec_by_name[".dynsym"]
    _, dynstr_off, dynstr_sz = sec_by_name[".dynstr"]
    dynstr = data[dynstr_off: dynstr_off + dynstr_sz]

    all_wanted: set[str] = set()
    for syms in REQUIRED_EW_SYMBOLS.values():
        all_wanted.update(syms)

    sym_vaddr: dict[str, int] = {}
    sym_idx_by_name: dict[str, int] = {}
    name_by_sidx: dict[int, str] = {}

    nsyms = dynsym_sz // 24
    for idx in range(nsyms):
        st_name, _st_info, _st_other, _st_shndx, st_value, _st_size = struct.unpack_from(
            "<IBBHQQ", data, dynsym_off + idx * 24
        )
        if st_name >= dynstr_sz:
            continue
        end = dynstr.find(b"\x00", st_name)
        nm = dynstr[st_name:end].decode("utf-8", "ignore")
        if nm in all_wanted:
            sym_vaddr[nm] = st_value
            sym_idx_by_name[nm] = idx
            name_by_sidx[idx] = nm

    for group, syms in REQUIRED_EW_SYMBOLS.items():
        missing = [
            s for s in syms
            if (s not in sym_idx_by_name)
            or (s not in ("EwGetAutoObject", "EwLockObject") and not sym_vaddr.get(s))
        ]
        if missing:
            res["missing_symbols"][group] = missing

    res["symbols"] = {k: f"0x{v:x}" for k, v in sorted(sym_vaddr.items())}
    offsets: dict[str, int] = {}

    vmt_va = sym_vaddr.get("__vmt_DuStatusMenuUavSwitchItemMenuDataSource")
    if vmt_va:
        offsets["vmt_uav_switch"] = vmt_va

    # Decode .rela.dyn (Android APS2 packed OR standard ELF64 Rela) for VMT + GOT slots
    reloc_syms = {
        "DuStatusMenuUavSwitchItemMenuDataSource_Size",
        "DuStatusMenuUavSwitchItemMenuDataSource_At",
        "DuStatusMenuUavSwitchDataSource_OnGetToSetUavType",
        "DuStatusMenuUavSwitchDataSource_OnSetToSetUavType",
    }
    wanted_sidxs = {sym_idx_by_name[s] for s in reloc_syms if s in sym_idx_by_name}
    found_relocs: list[tuple[int, int, int, int]] = []

    for nm, sh_type, _sh_addr, sh_off, sh_sz in sections:
        if sh_type == SHT_ANDROID_RELA:
            found_relocs.extend(decode_aps2_relocations(data[sh_off: sh_off + sh_sz], wanted_sidxs))
        elif sh_type == SHT_RELA and nm in (".rela.dyn", ".rela.plt"):
            for roff in range(sh_off, sh_off + sh_sz, 24):
                r_offset, r_info, r_addend = struct.unpack_from("<QQq", data, roff)
                s_idx = (r_info >> 32) & 0xFFFFFFFF
                if s_idx in wanted_sidxs:
                    found_relocs.append((r_offset, r_info & 0xFFFFFFFF, s_idx, r_addend))

    for r_off, r_type, s_idx, _r_add in found_relocs:
        nm = name_by_sidx.get(s_idx, "")
        if r_type == R_AARCH64_ABS64 and vmt_va and vmt_va <= r_off < vmt_va + 0x200 and ((r_off - vmt_va) % 8 == 0):
            slot = (r_off - vmt_va) // 8
            if nm == "DuStatusMenuUavSwitchItemMenuDataSource_Size":
                offsets["vmt_slot_size"] = slot
            elif nm == "DuStatusMenuUavSwitchItemMenuDataSource_At":
                offsets["vmt_slot_at"] = slot
        elif r_type == R_AARCH64_GLOB_DAT:
            if nm == "DuStatusMenuUavSwitchDataSource_OnGetToSetUavType":
                offsets["got_get_uav"] = r_off
                if vmt_va:
                    offsets["got_get_delta"] = r_off - vmt_va
            elif nm == "DuStatusMenuUavSwitchDataSource_OnSetToSetUavType":
                offsets["got_set_uav"] = r_off
                if vmt_va:
                    offsets["got_set_delta"] = r_off - vmt_va

    # Decode AArch64 struct field offsets from exported getters/setters
    def read_words(sym: str, count: int) -> list[int]:
        va = sym_vaddr.get(sym)
        if not va:
            return []
        fo = vaddr_to_off(va)
        if fo is None or fo + count * 4 > len(data):
            return []
        return list(struct.unpack_from(f"<{count}I", data, fo))

    for w in read_words("DuStatusMenuUavSwitchDataSource_OnGetToSetUavType", 4):
        if (w & 0xFFC003FF) == 0xB9400000:  # ldr w0, [x0, #imm*4]
            imm = ((w >> 10) & 0xFFF) * 4
            if 0x40 <= imm <= 0x800:
                offsets["ds_off_cur_idx"] = imm
                break

    for w in read_words("DuStatusMenuUavSwitchItemMenuDataSource_Size", 12):
        if (w & 0xFFC00000) == 0xB9400000:  # ldr wN, [xM, #imm*4]
            imm = ((w >> 10) & 0xFFF) * 4
            if 0x100 <= imm <= 0x800:
                offsets["ds_off_lut_count"] = imm
                break

    for w in read_words("DuStatusMenuUavSwitchDataSource_OnSetToSetUavType", 20):
        if (w & 0xFFC00000) == 0x39400000:  # ldrb wN, [xM, #imm]
            imm = (w >> 10) & 0xFFF
            if 0x100 <= imm <= 0x800:
                offsets["ds_off_syncing"] = imm
                break

    for w in read_words("DeviceMiscGlassBattery_OnGetPercent", 4):
        if (w & 0xFFC003FF) == 0xB9400000:  # ldr w0, [x0, #imm*4]
            imm = ((w >> 10) & 0xFFF) * 4
            if 0x08 <= imm <= 0x200:
                offsets["battery_pct_off"] = imm
                break

    item_vmt_words = read_words("__vmt_MxBindableMenuItemData", 10)
    if len(item_vmt_words) >= 9 and item_vmt_words[0] == 0x434C4153:  # "CLAS"
        sz = item_vmt_words[8]
        if 0x40 <= sz <= 0xF8 and (sz & 7) == 0:
            offsets["item_size"] = sz

    res["offsets"] = offsets
    return res


# ---- 3. gps.default.so analyzer (reversible 18-byte DT_NEEDED boot-hook check) ----

def analyze_gps_default(path: Path) -> dict[str, Any]:
    data = path.read_bytes()
    res: dict[str, Any] = {
        "file": path.name,
        "size": len(data),
        "md5": md5_bytes(data),
        "compatible": False,
        "already_patched": False,
        "has_hmi_symbol": False,
        "dt_needed": [],
        "warnings": [],
    }
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        res["error"] = "Not a 64-bit little-endian ELF"
        return res

    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
    shstr_sec = struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + e_shstrndx * e_shentsize)
    shstr = data[shstr_sec[4]: shstr_sec[4] + shstr_sec[5]]
    sec_by_name: dict[str, tuple[int, int, int]] = {}
    for i in range(e_shnum):
        sh_name, sh_type, _flags, _addr, sh_off, sh_sz, *_ = struct.unpack_from(
            "<IIQQQQIIQQ", data, e_shoff + i * e_shentsize
        )
        end = shstr.find(b"\x00", sh_name)
        sec_by_name[shstr[sh_name:end].decode("utf-8", "ignore")] = (sh_type, sh_off, sh_sz)

    if ".dynstr" in sec_by_name:
        _, ds_off, ds_sz = sec_by_name[".dynstr"]
        dynstr = data[ds_off: ds_off + ds_sz]
        if ".dynamic" in sec_by_name:
            _, dyn_off, dyn_sz = sec_by_name[".dynamic"]
            for o in range(dyn_off, dyn_off + dyn_sz, 16):
                tag, val = struct.unpack_from("<qQ", data, o)
                if tag == 0:
                    break
                if tag == DT_NEEDED and val < ds_sz:
                    end = dynstr.find(b"\x00", val)
                    res["dt_needed"].append(dynstr[val:end].decode("utf-8", "ignore"))
        if ".dynsym" in sec_by_name:
            _, sym_off, sym_sz = sec_by_name[".dynsym"]
            for o in range(sym_off, sym_off + sym_sz, 24):
                st_name = u32_at(data, o)
                if st_name < ds_sz:
                    end = dynstr.find(b"\x00", st_name)
                    if dynstr[st_name:end] == b"HMI":
                        res["has_hmi_symbol"] = True
                        break

    old_hits = find_all(data, OLD_GPS_NEEDED)
    new_hits = find_all(data, NEW_GPS_NEEDED)
    if new_hits:
        res["already_patched"] = True
        res["hook_offset"] = f"0x{new_hits[0]:x}"
        res["compatible"] = bool(res["has_hmi_symbol"])
    elif old_hits:
        res["hook_offset"] = f"0x{old_hits[0]:x}"
        res["compatible"] = bool(res["has_hmi_symbol"] and "libandroid_net.so" in res["dt_needed"])
    else:
        res["warnings"].append("libandroid_net.so DT_NEEDED slot not found; check alternative >=18B DT_NEEDED entry")

    return res


# ---- 4. Sparrow2 lk_bllk.bin analyzer (base 0x61100000) ----

def analyze_lk_bllk(data: bytes, base: int = 0x61100000) -> dict[str, Any]:
    res: dict[str, Any] = {
        "size": len(data),
        "md5": md5_bytes(data),
        "base": f"0x{base:08x}",
        "offsets": {},
        "warnings": [],
    }
    # Match Thumb-2 `cmp rX, #10; bhi ...; tbb [pc, rX]` followed by 11-byte table
    # where entry[1] is the boot-branch value (0x06) and >=5 entries share the dump-park value (0x57).
    candidates: list[tuple[int, bytes]] = []
    for m in re.finditer(b"\x0a[\x28-\x2f].\xd8\xdf\xe8[\x00-\x0f]\xf0", data, re.DOTALL):
        tbl_off = m.end()
        if tbl_off + 11 > len(data):
            continue
        tbl = data[tbl_off: tbl_off + 11]
        counts = Counter(tbl)
        top_val, top_cnt = counts.most_common(1)[0]
        if top_cnt >= 5 and tbl[1] != top_val:
            candidates.append((tbl_off, tbl))
    # Fallback: scan for tbb [pc, rX] directly if cmp/bhi register allocation changed
    if not candidates:
        for m in re.finditer(b"\xdf\xe8[\x00-\x0f]\xf0", data):
            tbl_off = m.end()
            if tbl_off + 11 > len(data):
                continue
            tbl = data[tbl_off: tbl_off + 11]
            counts = Counter(tbl)
            top_val, top_cnt = counts.most_common(1)[0]
            if top_cnt >= 6 and tbl[1] != top_val and tbl[0] != top_val and tbl[10] != top_val:
                candidates.append((tbl_off, tbl))

    if len(candidates) == 1:
        tbl_off, tbl = candidates[0]
        dump_val = Counter(tbl).most_common(1)[0][0]
        boot_val = tbl[1]
        bypass = [base + tbl_off + i for i in range(len(tbl)) if tbl[i] == dump_val]
        res["offsets"] = {
            "tbb_table": base + tbl_off,
            "dump_enable_addr": base + tbl_off + 1,
            "dump_val": dump_val,
            "boot_val": boot_val,
            "boot_bypass_addrs": bypass,
        }
        res["table_bytes"] = tbl.hex()
    elif len(candidates) > 1:
        res["warnings"].append(f"Multiple lk_bllk tbb candidates ({len(candidates)})")
    else:
        res["warnings"].append("Could not locate lk_bllk partition dispatch tbb table")
    return res


# ---- 5. Sparrow2 ap.bin analyzer (base 0x00000000) ----

def _find_unique_pattern(data: bytes, pattern: bytes) -> int | None:
    hits = find_all(data, pattern)
    return hits[0] if len(hits) == 1 else None


def analyze_ap(data: bytes, base: int = 0x00000000) -> dict[str, Any]:
    res: dict[str, Any] = {
        "size": len(data),
        "md5": md5_bytes(data),
        "base": f"0x{base:08x}",
        "offsets": {},
        "checks": {},
        "warnings": [],
    }
    offsets: dict[str, int] = {}

    # 1. OMC_SLOT & STOCK_OMC_INIT via "omc_init\0" string table pointer
    str_off = _find_unique_pattern(data, b"omc_init\x00")
    if str_off is not None:
        str_ptr = struct.pack("<I", base + str_off)
        refs = [o for o in find_all(data, str_ptr) if (o & 3) == 0 and o >= 8]
        if len(refs) == 1:
            slot_off = refs[0] - 4
            check_off = slot_off - 4
            omc_val = u32_at(data, slot_off)
            offsets["OMC_CHECK_ADDR"] = base + check_off
            offsets["OMC_SLOT"] = base + slot_off
            if omc_val == 0x00051001:
                res["warnings"].append(
                    "ap.bin is an already-hooked dump (OMC_SLOT == 0x00051001); dump stock AP before hook to read STOCK_OMC_INIT"
                )
            elif (omc_val & 1) == 1 and base < omc_val < base + len(data):
                offsets["STOCK_OMC_INIT"] = omc_val
        else:
            res["warnings"].append(f"Expected 1 pointer ref to 'omc_init', got {len(refs)}")
    else:
        res["warnings"].append("Could not locate unique 'omc_init' string")

    # 2. AP_LOG via "<%u.%03u>\0" literal reference + scan back for push {r0-r3}; push.w
    fmt_off = _find_unique_pattern(data, b"<%u.%03u>\x00")
    if fmt_off is not None:
        fmt_ptr = struct.pack("<I", base + fmt_off)
        refs = [o for o in find_all(data, fmt_ptr) if (o & 3) == 0]
        if refs:
            ref = refs[0]
            scan_start = max(0, ref - 0x200)
            prologues = find_all(data, bytes.fromhex("0fb42de9"), scan_start, ref)
            if prologues:
                offsets["AP_LOG"] = base + prologues[-1] + 1
    if "AP_LOG" not in offsets:
        res["warnings"].append("Could not locate AP_LOG")

    # 3. DEV_READ & DEV_WRITE (unique RT-Thread / DJI dev-layer prologues)
    dr_off = _find_unique_pattern(data, bytes.fromhex("30b46ff47a7570b1448a4cb15ab14468a468"))
    if dr_off is not None:
        offsets["DEV_READ"] = base + dr_off + 1
    dw_off = _find_unique_pattern(data, bytes.fromhex("30b46ff47a7570b1448a4cb15ab14468e468"))
    if dw_off is not None:
        offsets["DEV_WRITE"] = base + dw_off + 1

    # 4. DEV_OPEN_ID (immediately precedes DEV_READ within -0x80)
    if dr_off is not None:
        open_hits = find_all(data, bytes.fromhex("70b50d46"), max(0, dr_off - 0x80), dr_off)
        if open_hits:
            offsets["DEV_OPEN_ID"] = base + open_hits[-1] + 1
    if "DEV_OPEN_ID" not in offsets:
        res["warnings"].append("Could not locate DEV_OPEN_ID")

    # 5. DEV_FIND_NAME
    dfn_hits = find_all(data, bytes.fromhex("2de9f04106000fd00a4f0024"))
    if len(dfn_hits) == 1:
        offsets["DEV_FIND_NAME"] = base + dfn_hits[0] + 1
    elif dfn_hits and "DEV_OPEN_ID" in offsets:
        # Pick the closest one preceding DEV_OPEN_ID
        open_off = offsets["DEV_OPEN_ID"] - base - 1
        near = [h for h in dfn_hits if 0 < open_off - h < 0x100]
        if len(near) == 1:
            offsets["DEV_FIND_NAME"] = base + near[0] + 1
    if "DEV_FIND_NAME" not in offsets:
        res["warnings"].append("Could not locate DEV_FIND_NAME")

    # 6. XTASK_GET_TICK (ldr r0,[pc,#4]; ldr r0,[r0]; bx lr ... followed at +12 by push {r4,lr} ... +18 by ISR variant)
    tick_hits: list[int] = []
    for o in find_all(data, bytes.fromhex("0148c0687047")):
        if o + 24 <= len(data) and data[o + 12: o + 14] == b"\x10\xb5" and data[o + 18: o + 24] == bytes.fromhex("0148c06810bd"):
            tick_hits.append(o)
    if len(tick_hits) == 1:
        offsets["XTASK_GET_TICK"] = base + tick_hits[0] + 1
    else:
        res["warnings"].append(f"Could not uniquely locate XTASK_GET_TICK (hits={len(tick_hits)})")

    # 7. VTASK_DELAY
    vtd_hits = find_all(data, bytes.fromhex("10b5040013d0"))
    if len(vtd_hits) == 1:
        offsets["VTASK_DELAY"] = base + vtd_hits[0] + 1
    elif vtd_hits:
        # Filter for FreeRTOS tasks.c string ref nearby
        tasks_off = data.find(b"tasks.c\x00")
        if tasks_off >= 0:
            tptr = struct.pack("<I", base + tasks_off)
            near = [o for o in vtd_hits if tptr in data[o: o + 0x120]]
            if len(near) == 1:
                offsets["VTASK_DELAY"] = base + near[0] + 1
    if "VTASK_DELAY" not in offsets:
        res["warnings"].append(f"Could not uniquely locate VTASK_DELAY (raw hits={len(vtd_hits)})")

    # 8. KAL_TASK_CREATE
    ktc_off = _find_unique_pattern(data, bytes.fromhex("2de9f04f5fea000b"))
    if ktc_off is not None:
        offsets["KAL_TASK_CREATE"] = base + ktc_off + 1
    else:
        res["warnings"].append("Could not uniquely locate KAL_TASK_CREATE")

    # Sanity checks: usb0bulk10 device name & ITCM hook window (0x51000..0x55000)
    usb_off = data.find(b"usb0bulk10\x00")
    res["checks"]["has_usb0bulk10"] = usb_off >= 0
    if usb_off >= 0:
        res["checks"]["usb0bulk10_addr"] = f"0x{base + usb_off:08x}"
    itcm_limit = 0x51000
    res["checks"]["ap_end_addr"] = f"0x{base + len(data):08x}"
    res["checks"]["hook_0x51000_free"] = (base + len(data)) <= itcm_limit
    if (base + len(data)) > itcm_limit:
        res["warnings"].append(
            f"ap.bin ends at 0x{base + len(data):x} (> 0x51000); adjust s2_ap_hook.ld load address!"
        )

    res["offsets"] = offsets
    return res


# ---- 6. Sparrow2 cp.bin analyzer (base 0x70000000, ITCM limit 0x70070000) ----

def analyze_cp(data: bytes, base: int = 0x70000000, itcm_end: int = 0x70070000) -> dict[str, Any]:
    res: dict[str, Any] = {
        "size": len(data),
        "md5": md5_bytes(data),
        "base": f"0x{base:08x}",
        "offsets": {},
        "checks": {},
        "warnings": [],
    }
    offsets: dict[str, int] = {}

    wfi_hits = find_all(data, bytes.fromhex("30bffde7"))
    if len(wfi_hits) == 1:
        idle_addr = base + wfi_hits[0]
        offsets["CP_IDLE_WFI"] = idle_addr
    else:
        res["warnings"].append(f"Expected 1 `wfi; b .-2` (30bffde7) in cp.bin, found {len(wfi_hits)}")

    hook_load = base + ((len(data) + 0xFF) & ~0xFF)
    free_bytes = max(0, itcm_end - hook_load)
    offsets["CP_HOOK_LOAD"] = hook_load
    res["checks"]["cp_itcm_free_bytes"] = free_bytes
    if free_bytes < 4096:
        res["warnings"].append(f"Small CP ITCM tail headroom ({free_bytes} B < 4096 B)")

    if "CP_IDLE_WFI" in offsets:
        offsets["CP_HOOK_BRANCH_WORD"] = encode_thumb2_bw(offsets["CP_IDLE_WFI"], hook_load)

    res["offsets"] = offsets
    return res


# ---- 7. Sparrow2 l1c_bllk.bin analyzer (base 0x71000000) ----

def analyze_l1c_bllk(data: bytes, base: int = 0x71000000) -> dict[str, Any]:
    res: dict[str, Any] = {
        "size": len(data),
        "md5": md5_bytes(data),
        "base": f"0x{base:08x}",
        "offsets": {},
        "checks": {},
        "warnings": [],
    }
    offsets: dict[str, int] = {}

    # Primary Band 4 table: stock 0x0a8009eb flanked at -12 by 0x09ea08ec and +12 by 0x0ab30a81
    pri_hits = [o for o in find_all(data, struct.pack("<I", 0x0A8009EB)) if (o & 3) == 0]
    patched_pri = False
    if not pri_hits:
        # Already-patched fallback: 0x0adf08ec followed immediately by 0x00537924
        pri_hits = [o for o in find_all(data, struct.pack("<II", 0x0ADF08EC, 0x00537924)) if (o & 3) == 0]
        patched_pri = bool(pri_hits)

    if len(pri_hits) == 1:
        po = pri_hits[0]
        offsets["L1C_CHECK_ADDR"] = base + po
        offsets["band4_pri_0"] = base + po - 12
        offsets["band4_pri_1"] = base + po
        offsets["band4_pri_2"] = base + po + 4
        offsets["band4_pri_3"] = base + po + 12
        if not patched_pri and po >= 12 and po + 16 <= len(data):
            w_prev = u32_at(data, po - 12)
            w_next = u32_at(data, po + 12)
            res["checks"]["band4_pri_neighbors_ok"] = (w_prev == 0x09EA08EC and w_next == 0x0AB30A81)
        elif patched_pri:
            res["warnings"].append("l1c_bllk.bin has Band 4 already expanded (patched dump)")
    else:
        res["warnings"].append(f"Could not uniquely locate Band 4 primary table (hits={len(pri_hits)})")

    # Secondary Band 4 table: stock <II (0x08ec0888, 0x0a8109eb)
    sec_hits = [o for o in find_all(data, struct.pack("<II", 0x08EC0888, 0x0A8109EB)) if (o & 3) == 0]
    if not sec_hits:
        sec_hits = [o for o in find_all(data, struct.pack("<II", 0x00000888, 0x000008EC)) if (o & 3) == 0]
    if len(sec_hits) == 1:
        so = sec_hits[0]
        offsets["band4_sec_0"] = base + so
        offsets["band4_sec_1"] = base + so + 4
        offsets["band4_sec_2"] = base + so + 20
        offsets["band4_sec_3"] = base + so + 24
    else:
        res["warnings"].append(f"Could not uniquely locate Band 4 secondary table (hits={len(sec_hits)})")

    # g_link_ctx -> G3_SCAN_SLOT0_A..B (most referenced 0x2008xxxx DTCM struct base in l1c_bllk)
    dtcm_counts: Counter[int] = Counter()
    for o in range(0, len(data) - 3, 4):
        w = u32_at(data, o)
        if 0x20080000 <= w < 0x20090000 and (w & 3) == 0:
            dtcm_counts[w] += 1
    if dtcm_counts:
        top_dtcm, top_hits = dtcm_counts.most_common(1)[0]
        if top_hits >= 20:
            ap_view = 0x71200000 + (top_dtcm - 0x20000000)
            offsets["g_link_ctx"] = ap_view
            offsets["G3_SCAN_SLOT0_A"] = ap_view + 0xA88
            offsets["G3_SCAN_SLOT1_A"] = ap_view + 0xA90
            offsets["G3_SCAN_SLOT1_BW"] = ap_view + 0xA94
            offsets["G3_SCAN_SLOT0_B"] = ap_view + 0xA9C
            offsets["G3_SCAN_SLOT1_B"] = ap_view + 0xAA0
            res["checks"]["g_link_ctx_refs"] = top_hits
        else:
            res["warnings"].append(f"Weak g_link_ctx candidate 0x{top_dtcm:08x} (only {top_hits} refs)")
    else:
        res["warnings"].append("No 0x2008xxxx DTCM literals found for g_link_ctx (normal on N3)")

    res["offsets"] = offsets
    return res


# ---- 8. Sparrow2 l1c2.bin analyzer (base 0x73018000) ----

def analyze_l1c2(data: bytes, base: int = 0x73018000) -> dict[str, Any]:
    res: dict[str, Any] = {
        "size": len(data),
        "md5": md5_bytes(data),
        "base": f"0x{base:08x}",
        "offsets": {},
        "patches": {},
        "warnings": [],
    }
    offsets: dict[str, int] = {}
    patches: dict[str, Any] = {}

    # 1. L1C_RXDFE_DUMP_CTL & L1C_DUMP_BASE_PTR via "[CRC ERR DUMP] RXDFE DUMP" string
    crc_str = _find_unique_pattern(data, b"[CRC ERR DUMP] RXDFE DUMP")
    if crc_str is not None:
        dtcm_lits: list[int] = []
        scan_start = (crc_str + 25 + 3) & ~3
        for o in range(scan_start, min(len(data) - 3, scan_start + 0x80), 4):
            w = u32_at(data, o)
            if 0x20000000 <= w < 0x20010000 and (w & 3) == 0:
                dtcm_lits.append(w)
                if len(dtcm_lits) == 2:
                    break
        if len(dtcm_lits) == 2:
            # First literal after "[CRC ERR DUMP] RXDFE DUMP" is RXDFE_DUMP_CTL, second is DUMP_BASE_PTR
            offsets["L1C_RXDFE_DUMP_CTL"] = 0x71200000 + (dtcm_lits[0] - 0x20000000)
            offsets["L1C_DUMP_BASE_PTR"] = 0x71200000 + (dtcm_lits[1] - 0x20000000)
        else:
            res["warnings"].append("Found CRC ERR DUMP string but could not locate 2 DTCM literals after it")
    else:
        res["warnings"].append("Could not locate '[CRC ERR DUMP] RXDFE DUMP' string")

    # 2. rx_state=2 continuous RX lock sites (works on BOTH stock and already-patched dumps!)
    r3_hits = find_all(data, bytes.fromhex("b0f5b46f06d9002000e0"))
    if len(r3_hits) == 1 and r3_hits[0] >= 4:
        r3_off = r3_hits[0] - 4
        offsets["rxst_3"] = base + r3_off
        w3 = u32_at(data, r3_off)
        patches["rxst_3"] = {
            "addr": f"0x{base + r3_off:08x}",
            "orig_word": f"0x{w3:08x}",
            "patch_word": "0x0a02f04f",
            "already_patched": (w3 == 0x0A02F04F),
        }

        # rxst_1 within [-0x200, 0] of rxst_3: 00fb1c22 <4 bytes> 96f82220
        win_lo = max(0, r3_off - 0x200)
        r1_hits = [
            o + 4 for o in find_all(data, bytes.fromhex("00fb1c22"), win_lo, r3_off)
            if o + 12 <= len(data) and data[o + 8: o + 12] == bytes.fromhex("96f82220")
        ]
        if len(r1_hits) == 1:
            r1_off = r1_hits[0]
            offsets["rxst_1"] = base + r1_off
            w1 = u32_at(data, r1_off)
            patches["rxst_1"] = {
                "addr": f"0x{base + r1_off:08x}",
                "orig_word": f"0x{w1:08x}",
                "patch_word": "0x0a02f04f",
                "already_patched": (w1 == 0x0A02F04F),
            }

            # Derive L1C_RF_DWELL_MS / RX_STATE / CUR_NF from first 0x2004xxxx literal before rxst_1
            rf_base = None
            for o in range(max(0, (r1_off - 0x60) & ~3), r1_off, 4):
                w = u32_at(data, o)
                if 0x20020000 <= w < 0x20080000 and (w & 3) == 0:
                    rf_base = 0x71200000 + (w - 0x20000000)
                    break
            if rf_base is not None:
                offsets["L1C_RF_DWELL_MS"] = rf_base + 0x58
                offsets["L1C_RF_RX_STATE"] = rf_base + 0x5C
                offsets["L1C_RF_CUR_NF"] = rf_base + 0x8C
        else:
            res["warnings"].append(f"Could not uniquely locate rxst_1 (hits={len(r1_hits)})")

        # rxst_2 within [-0x180, 0] of rxst_3: b1fbf9f209fb1210
        r2_hits = find_all(data, bytes.fromhex("b1fbf9f209fb1210"), win_lo, r3_off)
        if len(r2_hits) == 1:
            insn_off = r2_hits[0] + 8  # start of 4-byte instruction (halfword-aligned)
            aligned_off = insn_off & ~3
            offsets["rxst_2"] = base + aligned_off
            if (insn_off & 3) == 2:
                hw_before = u16_at(data, aligned_off)
                hw_after = u16_at(data, aligned_off + 6)
                pw0 = (0xF04F << 16) | hw_before
                pw1 = (hw_after << 16) | 0x0A02
                patches["rxst_2"] = {
                    "addr": f"0x{base + aligned_off:08x}",
                    "addr_hi": f"0x{base + aligned_off + 4:08x}",
                    "patch_word_0": f"0x{pw0:08x}",
                    "patch_word_1": f"0x{pw1:08x}",
                    "already_patched": (u32_at(data, aligned_off) == pw0 and u32_at(data, aligned_off + 4) == pw1),
                }
            else:
                patches["rxst_2"] = {
                    "addr": f"0x{base + aligned_off:08x}",
                    "patch_word_0": "0x0a02f04f",
                    "already_patched": (u32_at(data, aligned_off) == 0x0A02F04F),
                }
        else:
            res["warnings"].append(f"Could not uniquely locate rxst_2 (hits={len(r2_hits)})")
    else:
        res["warnings"].append(f"Could not uniquely locate rxst_3 (hits={len(r3_hits)})")

    # rxst_4: b9f1000f84f80e [90|a0] 0fd1e07b80f00100e073
    r4_matches = list(re.finditer(b"\xb9\xf1\x00\x0f\x84\xf8\x0e[\x90\xa0]\x0f\xd1\xe0\x7b\x80\xf0\x01\x00\xe0\x73", data))
    if len(r4_matches) == 1:
        r4_off = r4_matches[0].start() + 6
        offsets["rxst_4"] = base + r4_off
        aligned = r4_off & ~3
        w_cur = u32_at(data, aligned)
        reg_byte_pos = (r4_off + 1) - aligned  # byte index holding 0x90 (r9) or 0xa0 (r10)
        w_patched = (w_cur & ~(0xFF << (8 * reg_byte_pos))) | (0xA0 << (8 * reg_byte_pos))
        patches["rxst_4"] = {
            "addr": f"0x{base + aligned:08x}",
            "orig_word": f"0x{w_cur:08x}",
            "patch_word": f"0x{w_patched:08x}",
            "already_patched": (w_cur == w_patched),
        }
    else:
        res["warnings"].append(f"Could not uniquely locate rxst_4 (hits={len(r4_matches)})")

    # 3. Eagle DSP 6 ms seize-suppression bl -> nop; nop
    dsp_hits = find_all(data, bytes.fromhex("17b0bde8f08f80f81bb371e7"))
    if len(dsp_hits) == 1 and dsp_hits[0] >= 6:
        bl_off = dsp_hits[0] - 4
        hw0 = u16_at(data, bl_off)
        hw1 = u16_at(data, bl_off + 2)
        w_cur = u32_at(data, bl_off)
        is_bl = ((hw0 & 0xF800) == 0xF000) and ((hw1 & 0xD000) == 0xD000)
        is_nop = (w_cur == 0xBF00BF00)
        if is_bl or is_nop:
            offsets["dsp_ipc_bl"] = base + bl_off
            patches["dsp_ipc_bl"] = {
                "addr": f"0x{base + bl_off:08x}",
                "orig_word": f"0x{w_cur:08x}",
                "patch_word": "0xbf00bf00",
                "already_patched": is_nop,
            }
        else:
            res["warnings"].append(f"Word at 0x{base + bl_off:08x} (0x{w_cur:08x}) is neither Thumb-2 BL nor NOP")
    else:
        res["warnings"].append(f"Could not uniquely locate dsp_ipc_bl (hits={len(dsp_hits)})")

    res["offsets"] = offsets
    res["patches"] = patches
    return res


# ---- Comparison & code emitter ----

def pick_baseline(report: dict[str, Any]) -> dict[str, Any]:
    """Compare N3 dumps against the N3 baseline, everything else against G3 1600."""
    if report.get("device", {}).get("ro.product.device") == "e3t_zv300":
        return BASELINE_N3_0900
    return BASELINE_G3_1600


def compare_against_baseline(report: dict[str, Any], baseline: dict[str, Any] | None = None) -> dict[str, Any]:
    if baseline is None:
        baseline = pick_baseline(report)
    diff: dict[str, Any] = {"baseline": baseline["name"], "sections": {}, "all_match_baseline": True}
    for sec in ("libew_gls", "lk_bllk", "ap", "cp", "l1c_bllk", "l1c2"):
        if sec not in report.get("components", {}):
            continue
        found = report["components"][sec].get("offsets", {})
        base_sec = baseline.get(sec, {})
        sec_diff: dict[str, Any] = {}
        for key, exp in base_sec.items():
            got = found.get(key)
            if got is None:
                sec_diff[key] = {"status": "MISSING", "expected": _fmt_val(exp)}
                diff["all_match_baseline"] = False
            elif got == exp:
                sec_diff[key] = {"status": "MATCH", "value": _fmt_val(got)}
            else:
                entry: dict[str, Any] = {
                    "status": "SHIFTED",
                    "value": _fmt_val(got),
                    "expected": _fmt_val(exp),
                }
                if isinstance(got, int) and isinstance(exp, int):
                    delta = got - exp
                    sign = "+" if delta >= 0 else "-"
                    entry["delta"] = f"{sign}0x{abs(delta):x}"
                sec_diff[key] = entry
                diff["all_match_baseline"] = False
        diff["sections"][sec] = sec_diff
    return diff


def _fmt_val(v: Any) -> Any:
    if isinstance(v, int):
        return f"0x{v:x}"
    if isinstance(v, list):
        return [f"0x{x:x}" if isinstance(x, int) else x for x in v]
    return v


def emit_code_snippets(report: dict[str, Any]) -> str:
    """Generate ready-to-paste C #defines and s2_rf_switch.sh profile lines."""
    comps = report.get("components", {})
    lines: list[str] = []
    lines.append("/* =========================================================================")
    lines.append(" * Auto-generated by tools/fw_offset_finder.py")
    lines.append(" * ========================================================================= */")

    if "libew_gls" in comps:
        o = comps["libew_gls"].get("offsets", {})
        lines.append("\n/* --- mods/mods/switch-aircraft/switch_aircraft.c (note: auto-resolved at runtime!) --- */")
        if "vmt_slot_size" in o:
            lines.append(f"#define SA_VMT_SLOT_SIZE        {o['vmt_slot_size']}")
        if "vmt_slot_at" in o:
            lines.append(f"#define SA_VMT_SLOT_AT          {o['vmt_slot_at']}")
        if "vmt_uav_switch" in o:
            lines.append(f"#define SA_VMT_ELF_VADDR        0x{o['vmt_uav_switch']:x}UL")
        if "got_get_delta" in o:
            lines.append(f"#define SA_GOT_GET_DELTA        0x{o['got_get_delta']:x}UL  /* got=0x{o.get('got_get_uav', 0):x} */")
        if "got_set_delta" in o:
            lines.append(f"#define SA_GOT_SET_DELTA        0x{o['got_set_delta']:x}UL  /* got=0x{o.get('got_set_uav', 0):x} */")
        if "ds_off_cur_idx" in o:
            lines.append(f"#define SA_DS_OFF_CUR_IDX       0x{o['ds_off_cur_idx']:x}")
        if "ds_off_lut_count" in o:
            lines.append(f"#define SA_DS_OFF_LUT_COUNT     0x{o['ds_off_lut_count']:x}")
        if "ds_off_syncing" in o:
            lines.append(f"#define SA_DS_OFF_SYNCING       0x{o['ds_off_syncing']:x}")
        if "item_size" in o:
            lines.append(f"#define SA_ITEM_SIZE            0x{o['item_size']:x}")
        if "battery_pct_off" in o:
            lines.append(f"/* DeviceMiscGlassBattery_OnGetPercent field offset: 0x{o['battery_pct_off']:x} */")

    if "ap" in comps:
        o = comps["ap"].get("offsets", {})
        lines.append("\n/* --- sdr/s2_ap_hook.c (AP Thumb-2 symbols, bit0 = 1) --- */")
        for sym, ctype in (
            ("STOCK_OMC_INIT", "omc_init_fn"),
            ("AP_LOG", "ap_log_fn"),
            ("KAL_TASK_CREATE", "kal_task_create_fn"),
            ("VTASK_DELAY", "vtask_delay_fn"),
            ("XTASK_GET_TICK", "xtask_tick_fn"),
            ("DEV_FIND_NAME", "dev_find_name_fn"),
            ("DEV_OPEN_ID", "dev_open_id_fn"),
            ("DEV_READ", "dev_read_fn"),
            ("DEV_WRITE", "dev_write_fn"),
        ):
            if sym in o:
                lines.append(f"#define {sym:<16s} (({ctype})0x{o[sym]:08x}u)")

    if "l1c2" in comps or "l1c_bllk" in comps:
        o2 = comps.get("l1c2", {}).get("offsets", {})
        o1 = comps.get("l1c_bllk", {}).get("offsets", {})
        lines.append("\n/* --- sdr/s2_ap_hook.c (L1C DTCM addresses, AP view) --- */")
        for k in (
            "L1C_DUMP_BASE_PTR",
            "L1C_RXDFE_DUMP_CTL",
            "G3_SCAN_SLOT0_A",
            "G3_SCAN_SLOT1_A",
            "G3_SCAN_SLOT1_BW",
            "G3_SCAN_SLOT0_B",
            "G3_SCAN_SLOT1_B",
            "L1C_RF_CUR_NF",
            "L1C_RF_DWELL_MS",
            "L1C_RF_RX_STATE",
        ):
            val = o2.get(k, o1.get(k))
            if val is not None:
                lines.append(f"#define {k:<20s} 0x{val:08x}u")

    if any(k in comps for k in ("lk_bllk", "ap", "cp", "l1c_bllk", "l1c2")):
        lines.append("\n# --- sdr/s2_rf_switch.sh volatile RAM patch snippet ---")
        if "ap" in comps:
            o = comps["ap"].get("offsets", {})
            if "OMC_CHECK_ADDR" in o:
                lines.append(f'OMC_CHECK_ADDR="0x{o["OMC_CHECK_ADDR"]:x}"')
            if "OMC_SLOT" in o:
                lines.append(f'OMC_SLOT="0x{o["OMC_SLOT"]:x}"')
            if "STOCK_OMC_INIT" in o:
                lines.append(f'EXPECTED_OMC="{o["STOCK_OMC_INIT"]:08x}"')
        if "lk_bllk" in comps:
            o = comps["lk_bllk"].get("offsets", {})
            if "dump_enable_addr" in o:
                lines.append(f'lk_send_cmd "mb 0x{o["dump_enable_addr"]:08x} 0x{o["dump_val"]:02x}" 200000 >/dev/null')
            if "boot_bypass_addrs" in o:
                addrs = " ".join(f"0x{a:08x}" for a in o["boot_bypass_addrs"])
                lines.append(f'for addr in {addrs}; do lk_send_cmd "mb $addr 0x{o["boot_val"]:02x}" 60000 >/dev/null; done')
        if "l1c_bllk" in comps:
            o = comps["l1c_bllk"].get("offsets", {})
            if "L1C_CHECK_ADDR" in o:
                lines.append(f'L1C_CHECK_ADDR="0x{o["L1C_CHECK_ADDR"]:08x}"')
            pri_vals = ("0x00000000", "0x0adf08ec", "0x00537924", "0x00000000")
            for idx, val in enumerate(pri_vals):
                k = f"band4_pri_{idx}"
                if k in o:
                    lines.append(f'lk_send_cmd "mw 0x{o[k]:08x} {val}" 60000 >/dev/null')
            sec_vals = ("0x00000888", "0x000008ec", "0x01f40000", "0x02270000")
            for idx, val in enumerate(sec_vals):
                k = f"band4_sec_{idx}"
                if k in o:
                    lines.append(f'lk_send_cmd "mw 0x{o[k]:08x} {val}" 60000 >/dev/null')
        if "l1c2" in comps:
            p = comps["l1c2"].get("patches", {})
            if "rxst_3" in p:
                lines.append(f'# Verify rxst_3 @ {p["rxst_3"]["addr"]} (stock word {p["rxst_3"]["orig_word"]})')
            if "rxst_1" in p:
                lines.append(f'lk_send_cmd "mw {p["rxst_1"]["addr"]} {p["rxst_1"]["patch_word"]}" 60000 >/dev/null')
            if "rxst_2" in p:
                lines.append(f'lk_send_cmd "mw {p["rxst_2"]["addr"]} {p["rxst_2"]["patch_word_0"]}" 60000 >/dev/null')
                if "addr_hi" in p["rxst_2"]:
                    lines.append(f'lk_send_cmd "mw {p["rxst_2"]["addr_hi"]} {p["rxst_2"]["patch_word_1"]}" 60000 >/dev/null')
            if "rxst_3" in p:
                lines.append(f'lk_send_cmd "mw {p["rxst_3"]["addr"]} {p["rxst_3"]["patch_word"]}" 60000 >/dev/null')
            if "rxst_4" in p:
                lines.append(f'lk_send_cmd "mw {p["rxst_4"]["addr"]} {p["rxst_4"]["patch_word"]}" 60000 >/dev/null')
            if "dsp_ipc_bl" in p:
                lines.append(f'lk_send_cmd "mw {p["dsp_ipc_bl"]["addr"]} {p["dsp_ipc_bl"]["patch_word"]}" 60000 >/dev/null  # orig {p["dsp_ipc_bl"]["orig_word"]}')
        if "cp" in comps:
            o = comps["cp"].get("offsets", {})
            if "CP_HOOK_LOAD" in o and "CP_IDLE_WFI" in o and "CP_HOOK_BRANCH_WORD" in o:
                lines.append(f'lk_send_cmd "mc 0x61128000 0x{o["CP_HOOK_LOAD"]:08x} $cp_copy_hex" 250000 >/dev/null')
                lines.append(f'lk_send_cmd "mw 0x{o["CP_IDLE_WFI"]:08x} 0x{o["CP_HOOK_BRANCH_WORD"]:08x}" 150000 >/dev/null')
                lines.append(f'# Update sdr/s2_cp_hook.ld ORIGIN to 0x{o["CP_HOOK_LOAD"]:08x} (free={comps["cp"]["checks"].get("cp_itcm_free_bytes", 0)} B)')

    return "\n".join(lines) + "\n"


# ---- Bundle / directory analysis ----

def is_safe_bundle_path(rel_path: str) -> bool:
    """Enforce privacy & safety policy: never bundle /cali/, NVRAM, or PII."""
    low = rel_path.replace("\\", "/").lower()
    if low.startswith("/") or ".." in low.split("/"):
        return False
    for tok in FORBIDDEN_BUNDLE_PATH_TOKENS:
        if tok in low:
            return False
    return True


def _locate_files(root: Path) -> dict[str, Path]:
    """Find known firmware binary filenames anywhere inside root."""
    wanted = {
        "libew_gls.so": "libew_gls",
        "gps.default.so": "gps_default",
        "gps.default.so.stock": "gps_default",
        "lk_bllk.bin": "lk_bllk",
        "ap.bin": "ap",
        "cp.bin": "cp",
        "l1c_bllk.bin": "l1c_bllk",
        "l1c2.bin": "l1c2",
    }
    found: dict[str, Path] = {}
    for p in sorted(root.rglob("*")):
        if not p.is_file():
            continue
        key = wanted.get(p.name)
        if key and key not in found:
            found[key] = p
    return found


def analyze_directory(root: Path) -> dict[str, Any]:
    report: dict[str, Any] = {
        "tool": "AnalG3N fw_offset_finder",
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "source": str(root),
        "components": {},
        "imh_images": [],
    }

    # Include pre-collected report.json metadata if analyzing a user bundle
    bundle_meta = root / "report.json"
    if bundle_meta.is_file():
        try:
            prev = json.loads(bundle_meta.read_text(encoding="utf-8"))
            if "device" in prev:
                report["device"] = prev["device"]
            if "modem_inventory" in prev:
                report["modem_inventory"] = prev["modem_inventory"]
            if "diagnosis" in prev:
                report["diagnosis"] = prev["diagnosis"]
            if "components" in prev:
                # Keep already-computed UI offsets if libew_gls.so wasn't bundled
                for k, v in prev["components"].items():
                    report["components"][k] = v
        except (OSError, ValueError):
            pass

    files = _locate_files(root)
    if "libew_gls" in files:
        report["components"]["libew_gls"] = analyze_libew_gls(files["libew_gls"])
    if "gps_default" in files:
        report["components"]["gps_default"] = analyze_gps_default(files["gps_default"])
    if "lk_bllk" in files:
        report["components"]["lk_bllk"] = analyze_lk_bllk(files["lk_bllk"].read_bytes())
    if "ap" in files:
        report["components"]["ap"] = analyze_ap(files["ap"].read_bytes())
    if "cp" in files:
        report["components"]["cp"] = analyze_cp(files["cp"].read_bytes())
    if "l1c_bllk" in files:
        report["components"]["l1c_bllk"] = analyze_l1c_bllk(files["l1c_bllk"].read_bytes())
    if "l1c2" in files:
        report["components"]["l1c2"] = analyze_l1c2(files["l1c2"].read_bytes())

    for p in sorted(root.rglob("*.img")):
        if not p.is_file():
            continue
        with p.open("rb") as f:
            head = f.read(512)
        imh = parse_imh_header(head)
        imh["path"] = str(p.relative_to(root))
        imh["size"] = p.stat().st_size
        imh["md5"] = md5_file(p)
        report["imh_images"].append(imh)

    report["comparison"] = compare_against_baseline(report)
    return report


def analyze_path(target: Path) -> dict[str, Any]:
    if target.is_dir():
        return analyze_directory(target)
    if target.is_file():
        if target.suffix == ".json":
            data = json.loads(target.read_text(encoding="utf-8"))
            if "comparison" not in data and "components" in data:
                data["comparison"] = compare_against_baseline(data)
            return data
        if target.name.endswith((".tar.gz", ".tgz", ".tar")):
            with tempfile.TemporaryDirectory(prefix="analg3n_fw_") as td:
                td_path = Path(td)
                with tarfile.open(target, "r:*") as tf:
                    for member in tf.getmembers():
                        if not member.isfile() or not is_safe_bundle_path(member.name):
                            continue
                        dst = td_path / member.name
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        src_f = tf.extractfile(member)
                        if src_f is not None:
                            dst.write_bytes(src_f.read())
                rep = analyze_directory(td_path)
                rep["source"] = str(target)
                return rep
        if target.suffix == ".zip":
            with tempfile.TemporaryDirectory(prefix="analg3n_fw_") as td:
                td_path = Path(td)
                with zipfile.ZipFile(target, "r") as zf:
                    for info in zf.infolist():
                        if info.is_dir() or not is_safe_bundle_path(info.filename):
                            continue
                        dst = td_path / info.filename
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        dst.write_bytes(zf.read(info.filename))
                rep = analyze_directory(td_path)
                rep["source"] = str(target)
                return rep
        # Single binary file analysis
        with tempfile.TemporaryDirectory(prefix="analg3n_fw_") as td:
            dst = Path(td) / target.name
            shutil.copy2(target, dst)
            rep = analyze_directory(Path(td))
            rep["source"] = str(target)
            return rep
    raise FileNotFoundError(f"Path not found: {target}")


# ---- Live ADB collector (100% read-only on goggles) ----

def _adb_cmd(serial: str | None, *args: str) -> list[str]:
    cmd = ["adb"]
    if serial:
        cmd += ["-s", serial]
    cmd += list(args)
    return cmd


def _adb_shell(serial: str | None, cmd: str, timeout: int = 30) -> str:
    r = subprocess.run(_adb_cmd(serial, "shell", cmd), capture_output=True, text=True, timeout=timeout)
    if r.returncode != 0 and not r.stdout:
        raise RuntimeError(f"adb shell failed: {r.stderr.strip() or r.stdout.strip()}")
    return r.stdout


def _adb_pull(serial: str | None, remote: str, local: Path, timeout: int = 120) -> None:
    local.parent.mkdir(parents=True, exist_ok=True)
    r = subprocess.run(_adb_cmd(serial, "pull", remote, str(local)), capture_output=True, text=True, timeout=timeout)
    if r.returncode != 0:
        raise RuntimeError(f"adb pull {remote} failed: {r.stderr.strip() or r.stdout.strip()}")


def _adb_read_head(serial: str | None, remote: str, nbytes: int = 256) -> bytes:
    r = subprocess.run(
        _adb_cmd(serial, "exec-out", f"dd if={remote} bs=1 count={nbytes} 2>/dev/null"),
        capture_output=True,
        timeout=20,
    )
    return r.stdout if r.returncode == 0 else b""


def _diagnose_modem_inventory(inventory: dict[str, Any]) -> dict[str, Any]:
    base_hashes = BASELINE_G3_1600["hashes"]
    files = inventory.get("files", {})
    top_ap = files.get("ap.img", {}).get("md5", "")
    lite_ap = files.get("za530_lite/ap.img", {}).get("md5", "")
    lite_cp = files.get("za530_lite/cp.img", {}).get("md5", "")
    lite_l1c = files.get("za530_lite/l1c.img", {}).get("md5", "")
    bootarea = files.get("bootarea.img", {}).get("md5", "")

    matching_ap_sets = [
        k for k, v in sorted(files.items())
        if k.endswith("/ap.img") and v.get("md5") == base_hashes["za530_lite/ap.img"]
    ]
    active_aircraft_matches = [
        k.split("/")[0] for k, v in sorted(files.items())
        if k.endswith("/ap.img") and top_ap and v.get("md5") == top_ap
    ]

    verdict = "UNKNOWN"
    message = ""
    if lite_ap == base_hashes["za530_lite/ap.img"] and lite_cp == base_hashes["za530_lite/cp.img"] and lite_l1c == base_hashes["za530_lite/l1c.img"]:
        if top_ap and top_ap != lite_ap:
            verdict = "READY_VIA_ZA530_LITE"
            ac_str = ", ".join(active_aircraft_matches) or "non-O4-Lite"
            message = (
                f"GOOD NEWS: Top-level ap.img points to your paired aircraft ({ac_str}), "
                "but za530_lite/{ap,cp,l1c}.img ALREADY MATCH the verified 01.00.1600 hashes! "
                "No new Sparrow2 offsets are required; just update to the latest AnalG3N installer/s2_rf_switch.sh."
            )
        else:
            verdict = "EXACT_MATCH_01_00_1600"
            message = "All Sparrow2 modem hashes (za530_lite + bootarea) match verified Goggles 3 01.00.1600!"
    elif matching_ap_sets:
        verdict = "MATCH_IN_OTHER_SET"
        message = f"Verified ap.img MD5 found in {', '.join(matching_ap_sets)}."
    else:
        verdict = "NEW_SPARROW2_FIRMWARE"
        message = (
            "Sparrow2 modem images differ from 01.00.1600 (new firmware or different model). "
            "Share the generated report.json (and optional --bundle) with the AnalG3N maintainers "
            "or run sdr/sparrow2_lk_dump.py + `fw_offset_finder.py analyze --emit-code`."
        )

    return {
        "verdict": verdict,
        "message": message,
        "bootarea_matches_1600": (bootarea == base_hashes["bootarea.img"]),
        "za530_lite_ap_matches_1600": (lite_ap == base_hashes["za530_lite/ap.img"]),
        "za530_lite_cp_matches_1600": (lite_cp == base_hashes["za530_lite/cp.img"]),
        "za530_lite_l1c_matches_1600": (lite_l1c == base_hashes["za530_lite/l1c.img"]),
        "active_aircraft_sets": active_aircraft_matches,
    }


def _online_adb_devices(serial: str | None) -> list[str]:
    devs_out = subprocess.check_output(["adb", "devices"], text=True, timeout=15)
    online = [
        line.split()[0]
        for line in devs_out.splitlines()[1:]
        if len(line.split()) >= 2 and line.split()[1] == "device"
    ]
    return [serial] if (serial and serial in online) else ([] if serial else online)


def _ensure_adb_online(serial: str | None, auto_root: bool) -> str:
    """Return a usable ADB serial, optionally bringing up root ADB first.

    collect is read-only; enabling ADB is the one state change, so it happens
    only with --auto-root. G3 (e3t_zv902) is a one-shot DUML command
    (tools/root/adb_enable.py). N3 (e3t_zv300) root needs the sudo/RNDIS
    blackbox daemon (tools/root/n3_auto_root.sh), which this does NOT run.
    """
    online = _online_adb_devices(serial)
    if online:
        return online[0]
    if serial:
        raise RuntimeError(f"Requested ADB serial '{serial}' not online.")
    if not auto_root:
        raise RuntimeError(
            "No ADB device connected. Enable ADB on the goggles first, or pass "
            "--auto-root for a one-shot G3 DUML enable (N3: see tools/root/n3_auto_root.sh)."
        )

    enabler = Path(__file__).resolve().parent / "root" / "adb_enable.py"
    print(f"[INFO] --auto-root: no ADB device; sending G3 DUML enable via {enabler.name} ...")
    try:
        subprocess.run([sys.executable, str(enabler), "--send", "--yes"], timeout=60, check=False)
    except Exception as exc:  # pyusb missing, no DUML iface, etc.
        print(f"[WARN] {enabler.name} failed: {exc}")

    print("[INFO] Waiting up to 25 s for the goggles to re-enumerate with root ADB ...")
    for _ in range(25):
        time.sleep(1)
        online = _online_adb_devices(None)
        if online:
            print(f"[OK] ADB up: {online[0]}")
            return online[0]

    raise RuntimeError(
        "ADB still down after the DUML enable. On Goggles N3 (e3t_zv300) root ADB needs "
        "the RNDIS/blackbox chain with passwordless sudo — run it first, then re-collect:\n"
        "  N3_ADB_SERIAL=<your-n3-serial> ./tools/root/n3_auto_root.sh"
    )


def collect_from_adb(
    serial: str | None,
    bundle_out: Path | None,
    json_out: Path | None,
    include_modem_imgs: bool,
    include_ui_bins: bool,
    sparrow2_dumps_dir: Path | None,
    auto_root: bool = False,
) -> dict[str, Any]:
    use_serial = _ensure_adb_online(serial, auto_root)

    print(f"[INFO] Inspecting goggles via ADB (read-only, serial={use_serial})...")

    # 1. Safe non-identifying build properties
    prop_cmd = "; ".join(f'printf "%s=%s\\n" "{p}" "$(getprop {p})"' for p in SAFE_BUILD_PROPS)
    raw_props = _adb_shell(use_serial, prop_cmd)
    props: dict[str, str] = {}
    for line in raw_props.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            if v.strip():
                props[k.strip()] = v.strip()

    # 2. Scan /vendor/modem_firmware/sparrow2/ (MD5 + size + IM*H header metadata)
    modem_root = "/vendor/modem_firmware/sparrow2"
    scan_cmd = (
        f'cd {modem_root} 2>/dev/null && '
        'for f in *.img *.bin */*.img */*.bin; do '
        '[ -f "$f" ] || continue; '
        'sz=$(stat -c %s "$f" 2>/dev/null || echo 0); '
        'md=$(md5sum "$f" 2>/dev/null | cut -d" " -f1); '
        'printf "%s|%s|%s\\n" "$f" "$sz" "$md"; '
        'done'
    )
    raw_modem = _adb_shell(use_serial, scan_cmd, timeout=45)
    modem_files: dict[str, dict[str, Any]] = {}
    for line in raw_modem.splitlines():
        parts = line.strip().split("|")
        if len(parts) == 3 and parts[0]:
            rel, sz_s, md = parts
            modem_files[rel] = {"size": int(sz_s) if sz_s.isdigit() else 0, "md5": md}

    # Parse IM*H header on top-level + za530_lite *.img files (just 256 B each!)
    for rel in sorted(modem_files):
        if rel.endswith(".img") and ("/" not in rel or rel.startswith("za530_lite/")):
            head = _adb_read_head(use_serial, f"{modem_root}/{rel}", 256)
            if head:
                modem_files[rel]["imh"] = parse_imh_header(head)

    modem_inventory = {"root": modem_root, "file_count": len(modem_files), "files": modem_files}
    diagnosis = _diagnose_modem_inventory(modem_inventory)

    report: dict[str, Any] = {
        "tool": "AnalG3N fw_offset_finder",
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "device": props,
        "modem_inventory": modem_inventory,
        "diagnosis": diagnosis,
        "components": {},
    }

    with tempfile.TemporaryDirectory(prefix="analg3n_collect_") as td:
        td_path = Path(td)

        # 3. Pull & locally analyze /vendor/lib64/gps.default.so and /system/lib64/libew_gls.so
        print("[INFO] Pulling /vendor/lib64/gps.default.so for local ELF check...")
        gps_local = td_path / "gps.default.so"
        try:
            _adb_pull(use_serial, "/vendor/lib64/gps.default.so", gps_local, timeout=30)
            report["components"]["gps_default"] = analyze_gps_default(gps_local)
        except Exception as exc:
            report["components"]["gps_default"] = {"error": str(exc)}

        print("[INFO] Pulling /system/lib64/libew_gls.so (~111 MB) for local offset analysis...")
        ew_local = td_path / "libew_gls.so"
        try:
            _adb_pull(use_serial, "/system/lib64/libew_gls.so", ew_local, timeout=120)
            report["components"]["libew_gls"] = analyze_libew_gls(ew_local)
        except Exception as exc:
            report["components"]["libew_gls"] = {"error": str(exc)}

        # 4. Optionally analyze existing Sparrow2 plaintext RAM dumps if provided
        if sparrow2_dumps_dir and sparrow2_dumps_dir.is_dir():
            print(f"[INFO] Analyzing Sparrow2 plaintext dumps in {sparrow2_dumps_dir}...")
            s2_rep = analyze_directory(sparrow2_dumps_dir)
            for k in ("lk_bllk", "ap", "cp", "l1c_bllk", "l1c2"):
                if k in s2_rep.get("components", {}):
                    report["components"][k] = s2_rep["components"][k]

        report["comparison"] = compare_against_baseline(report)

        if json_out is not None:
            json_out.parent.mkdir(parents=True, exist_ok=True)
            json_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print(f"[OK]   Wrote JSON report: {json_out}")

        if bundle_out is not None:
            bundle_out.parent.mkdir(parents=True, exist_ok=True)
            summary_txt = format_human_summary(report)
            with tarfile.open(bundle_out, "w:gz") as tf:
                _tar_add_bytes(tf, "report.json", (json.dumps(report, indent=2) + "\n").encode("utf-8"))
                _tar_add_bytes(tf, "SUMMARY.txt", summary_txt.encode("utf-8"))

                if include_modem_imgs:
                    print("[INFO] Pulling allowlisted Sparrow2 modem images (zero /cali/ or NVRAM)...")
                    pull_list = ["bootarea.img"]
                    subdir = "za530_lite" if "za530_lite/ap.img" in modem_files else ""
                    for fn in ("ap.img", "cp.img", "l1c.img", "dsp.img", "scp.img", "ipc.bin", "pwr.bin"):
                        rel = f"{subdir}/{fn}" if subdir else fn
                        if rel in modem_files:
                            pull_list.append(rel)
                    for rel in pull_list:
                        arc = f"modem/{rel}"
                        if not is_safe_bundle_path(arc) or Path(rel).name not in ALLOWED_MODEM_FILENAMES:
                            continue
                        local_p = td_path / "modem" / rel
                        try:
                            _adb_pull(use_serial, f"{modem_root}/{rel}", local_p, timeout=60)
                            tf.add(local_p, arcname=arc)
                        except Exception as exc:
                            print(f"[WARN] Skipped {rel}: {exc}")

                if include_ui_bins:
                    if gps_local.is_file():
                        tf.add(gps_local, arcname="ui/gps.default.so")
                    if ew_local.is_file():
                        tf.add(ew_local, arcname="ui/libew_gls.so")

            sz_kb = bundle_out.stat().st_size / 1024.0
            print(f"[OK]   Wrote privacy-safe firmware bundle: {bundle_out} ({sz_kb:.1f} KiB)")

    return report


def _tar_add_bytes(tf: tarfile.TarFile, arcname: str, payload: bytes) -> None:
    if not is_safe_bundle_path(arcname):
        raise ValueError(f"Refusing unsafe bundle path: {arcname}")
    ti = tarfile.TarInfo(name=arcname)
    ti.size = len(payload)
    ti.mode = 0o644
    tf.addfile(ti, io.BytesIO(payload))


# ---- Pretty console printer ----

def format_human_summary(report: dict[str, Any]) -> str:
    lines: list[str] = []
    lines.append("=" * 72)
    lines.append("AnalG3N Firmware Offset & Compatibility Report")
    lines.append("=" * 72)

    dev = report.get("device")
    if dev:
        lines.append(f"  Device      : {dev.get('ro.product.device', '?')} ({dev.get('ro.product.model', '?')})")
        lines.append(f"  DJI Build   : {dev.get('ro.dji.build.version', '?')} (inc {dev.get('ro.build.version.incremental', '?')})")
        lines.append(f"  Fingerprint : {dev.get('ro.build.fingerprint', '?')}")

    diag = report.get("diagnosis")
    if diag:
        lines.append("")
        lines.append(f"  Verdict     : [{diag['verdict']}]")
        lines.append(f"  Summary     : {diag['message']}")
        lines.append(
            f"  01.00.1600  : bootarea={'OK' if diag['bootarea_matches_1600'] else 'DIFF'}  "
            f"za530_lite/ap={'OK' if diag['za530_lite_ap_matches_1600'] else 'DIFF'}  "
            f"cp={'OK' if diag['za530_lite_cp_matches_1600'] else 'DIFF'}  "
            f"l1c={'OK' if diag['za530_lite_l1c_matches_1600'] else 'DIFF'}"
        )

    comps = report.get("components", {})
    comp_diff = report.get("comparison", {}).get("sections", {})
    base_tag = "N3 0900" if report.get("device", {}).get("ro.product.device") == "e3t_zv300" else "1600"

    if "gps_default" in comps:
        g = comps["gps_default"]
        lines.append("")
        lines.append("[gps.default.so]")
        if "error" in g:
            lines.append(f"  ERROR: {g['error']}")
        else:
            status = "COMPATIBLE" if g.get("compatible") else "CHECK_NEEDED"
            patched = " (already patched with /vendor/odji/b.so)" if g.get("already_patched") else ""
            lines.append(f"  Status : {status}{patched}  md5={g.get('md5')}  HMI={g.get('has_hmi_symbol')}")
            if "hook_offset" in g:
                lines.append(f"  Slot   : {g['hook_offset']}  DT_NEEDED={', '.join(g.get('dt_needed', []))}")

    for sec in ("libew_gls", "lk_bllk", "ap", "cp", "l1c_bllk", "l1c2"):
        if sec not in comps:
            continue
        c = comps[sec]
        lines.append("")
        lines.append(f"[{sec}]  size={c.get('size', '?')}  md5={c.get('md5', '?')}")
        if "error" in c:
            lines.append(f"  ERROR: {c['error']}")
            continue
        if sec == "libew_gls" and c.get("missing_symbols"):
            lines.append(f"  MISSING SYMBOLS: {c['missing_symbols']}")
        sec_cmp = comp_diff.get(sec, {})
        for k, info in sec_cmp.items():
            st = info["status"]
            if st == "MATCH":
                lines.append(f"  [MATCH]   {k:<22s} = {info['value']}")
            elif st == "SHIFTED":
                d_str = f" ({info['delta']})" if "delta" in info else ""
                lines.append(f"  [SHIFTED] {k:<22s} = {info['value']}  ({base_tag} baseline: {info['expected']}{d_str})")
            else:
                lines.append(f"  [MISSING] {k:<22s}   ({base_tag} baseline: {info['expected']})")
        for w in c.get("warnings", []):
            lines.append(f"  [WARN]    {w}")

    imhs = report.get("imh_images", [])
    if imhs:
        lines.append("")
        lines.append(f"[IM*H Images ({len(imhs)})]")
        for im in imhs:
            if im.get("is_imh"):
                lines.append(
                    f"  {im['path']:<30s} md5={im['md5']}  name={im['name']:<6s} "
                    f"sec={im['section_tag']}({im['section_size']} B) cksum={im['plain_cksum']}"
                )
            else:
                lines.append(f"  {im['path']:<30s} md5={im['md5']}  size={im['size']} B (raw/non-IM*H)")

    lines.append("=" * 72)
    return "\n".join(lines) + "\n"


def has_missing_offsets(report: dict[str, Any]) -> bool:
    for sec_cmp in report.get("comparison", {}).get("sections", {}).values():
        for info in sec_cmp.values():
            if info.get("status") == "MISSING":
                return True
    g = report.get("components", {}).get("gps_default")
    if g and not g.get("compatible"):
        return True
    return False


# ---- CLI entry point ----

def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="AnalG3N Automated Firmware Offset Finder & Community Bundle Collector"
    )
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_col = sub.add_parser("collect", help="Inspect connected goggles over ADB (100% read-only)")
    p_col.add_argument("--serial", help="ADB device serial (auto-detect if omitted)")
    p_col.add_argument("--out", type=Path, help="Write JSON offset report to this path")
    p_col.add_argument("--bundle", type=Path, help="Write privacy-safe .tar.gz bundle to this path")
    p_col.add_argument(
        "--include-modem-imgs",
        action="store_true",
        help="Include allowlisted Sparrow2 modem .img/.bin files in --bundle (never /cali/ or NVRAM)",
    )
    p_col.add_argument(
        "--include-ui-bins",
        action="store_true",
        help="Also include libew_gls.so & gps.default.so in --bundle (adds ~30 MB; offsets are already in report.json)",
    )
    p_col.add_argument(
        "--sparrow2-dumps",
        type=Path,
        help="Optional directory of decrypted Sparrow2 .bin dumps (ap.bin, cp.bin, l1c_bllk.bin, l1c2.bin, lk_bllk.bin)",
    )
    p_col.add_argument(
        "--auto-root",
        action="store_true",
        help="If no ADB device is up, first trigger a one-shot G3 DUML root-ADB enable "
             "(tools/root/adb_enable.py) and wait for re-enumeration. N3 needs n3_auto_root.sh.",
    )
    p_col.add_argument("--emit-code", action="store_true", help="Print generated C / shell offset snippets")

    p_ana = sub.add_parser("analyze", help="Analyze a local directory, tarball, zip, or single binary")
    p_ana.add_argument("target", type=Path, help="Directory, .tar.gz/.zip bundle, report.json, or binary file")
    p_ana.add_argument("--json-out", type=Path, help="Write full JSON analysis report to this path")
    p_ana.add_argument("--emit-code", action="store_true", help="Print ready-to-paste C #defines & s2_rf_switch.sh snippet")
    p_ana.add_argument("--strict", action="store_true", help="Exit non-zero if any required offset is MISSING")

    args = parser.parse_args(argv)

    if args.cmd == "collect":
        report = collect_from_adb(
            serial=args.serial,
            bundle_out=args.bundle,
            json_out=args.out,
            include_modem_imgs=args.include_modem_imgs,
            include_ui_bins=args.include_ui_bins,
            sparrow2_dumps_dir=args.sparrow2_dumps,
            auto_root=args.auto_root,
        )
        print(format_human_summary(report), end="")
        if args.emit_code:
            print(emit_code_snippets(report), end="")
        return 0

    if args.cmd == "analyze":
        report = analyze_path(args.target)
        print(format_human_summary(report), end="")
        if args.json_out:
            args.json_out.parent.mkdir(parents=True, exist_ok=True)
            args.json_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print(f"[OK] Wrote JSON report: {args.json_out}")
        if args.emit_code:
            print(emit_code_snippets(report), end="")
        if args.strict and has_missing_offsets(report):
            return 2
        return 0

    return 1


if __name__ == "__main__":
    sys.exit(main())
