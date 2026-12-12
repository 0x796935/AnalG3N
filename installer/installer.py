#!/usr/bin/env python3
"""
AnalG3N - One-Click Permanent Analog FPV & QoL Installer
(version: payload/VERSION, generated from mods/analg3n_version.h)
https://codeberg.org/yi5/AnalG3N (based on OpenDJI, MIT License)
for DJI Goggles 3 (e3t_zv902, Firmware 01.00.1600 / 10.00.67.17).

Features:
  1. Waits automatically for USB-C / OTG connection (DUML 2ca3:0020 or ADB).
  2. Reads live firmware version via read-only DUML before rooting and checks
     compatibility (01.00.1600); warns safely if a DJI Assistant 2 update is needed.
  3. Automatically enables session ADB Root Shell (DUML 0x1b / 07 / 60..6f)
     and waits for ADB root re-enumeration.
  4. Runs a pre-flight /vendor write check and AUTO-SELECTS the writable domain:
     su can remount /vendor rw but a neverallow blocks su from writing vendor_file,
     so writes are routed through the dji_services domain (blackbox RCE, the same
     two-domain path as tools/root/vendor_push.py) with no manual steps. Remounts
     /vendor back to ro and aborts only if neither domain can write.
  5. Upgrades or freshly installs the complete permanent /vendor/odji
     AnalG3N Analog FPV & QoL stack (zero /system writes, zero proprietary DJI blobs shipped):
       - Full local + on-device backup of stock /vendor/lib64/gps.default.so
       - Surgical 18-byte DT_NEEDED patch (libandroid_net.so -> /vendor/odji/b.so)
       - Live dlopen() + HMI pre-flight verification BEFORE touching gps.default.so
       - Full MD5 + SELinux (u:object_r:vendor_file:s0) verification
       - Native dji_services live launch + black-screen self-healing watchdog
  6. Built-in interactive maintenance menu (--menu): Uninstall, Reinstall/Repair,
     4-tier Emergency Backup Restore (including bit-exact 18-byte inverse), Status.

License: GPL-3.0-or-later. Strictly RX-only. Own hardware only.
"""
from __future__ import annotations

import argparse
import glob
import hashlib
import os
import platform
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
import zipfile
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PAYLOAD_DIR = ROOT / "payload"
BACKUPS_DIR = ROOT / "backups"
TOOLS_DIR = ROOT / "tools" if (ROOT / "tools" / "duml").is_dir() else (ROOT.parent / "tools" / "duml")


def read_analg3n_version(payload_dir: Path = PAYLOAD_DIR, repo_root: Path = ROOT.parent) -> str:
    """Release version of the payload being installed.

    Only payload/VERSION counts: build_payload.sh writes it next to the binaries it
    built. Without it the payload is a prebuilt of unknown build, so it is reported as
    9.1-unversioned rather than borrowing the source header's number. repo_root is kept
    for callers/tests. The value is written on the goggles through a shell command, so
    only [0-9A-Za-z.-] is accepted.
    """
    _ = repo_root
    ok_ver = re.compile(r"[0-9][0-9A-Za-z.\-]{0,31}")
    try:
        v = (payload_dir / "VERSION").read_text(encoding="utf-8").strip()
        if ok_ver.fullmatch(v):
            return v
    except OSError:
        pass
    return "9.1-unversioned"


VERSION = read_analg3n_version()

# Verified Goggles 3 (e3t_zv902) target signature
EXPECTED_DEVICE = "e3t_zv902"
VERIFIED_DJI_BUILDS = {"10.00.67.17", "10.00.62.24"}  # 01.00.1600 / 10.00.62.24
VERIFIED_INCREMENTALS = {"38460", "32055"}  # 01.00.1600 / 01.00.1400 & 10.00.62.24
VERIFIED_AP_IMG_MD5 = {
    "249906dccd4c0ed89625fafa3d93d1a0",  # za530_lite/ap.img, 01.00.1600
    "5f2bf1723ffc1a56eeb5e62e3e5dcae0",  # za530_lite/ap.img, 10.00.62.24
}
VERIFIED_EW_GLS_MD5 = {
    "6f9dbbb92ca4dc56c1e877283b8c3190",  # libew_gls.so, 01.00.1600
    "83d4fa08421cf230c44b8a086b39c6da",  # libew_gls.so, 10.00.62.24
}

# Recognized but UNTESTED Goggles N3 (e3t_zv300) target, firmware 01.00.0900
# (10.00.59.41 / 29024). AnalG3N is a first-class device on N3 everywhere except
# here (s2_rf_switch.sh, odji_analog_start.sh, s2_ap_bringup.py all branch on
# e3t_zv300, and the payload ships the N3 hook s2_ap_hook.bin), but no end-to-end
# install has been validated on N3, so this still requires an explicit opt-in.
N3_DEVICE = "e3t_zv300"
N3_DJI_BUILDS = {"10.00.59.41"}
N3_INCREMENTALS = {"29024"}
N3_AP_IMG_MD5 = "90e8a2fbdc59ce95a6c4c76f1f221ade"  # za530_lite/ap.img, 01.00.0900
N3_EW_GLS_MD5 = "7d3cbbefcdeddc8863127bf3b2bfac67"

# DUML constants (byte-identical to OpenDJI tools/root/adb_enable.py)
VENDOR_ID = 0x2CA3
PRODUCT_ID = 0x0020
HOST_ADDR = 0x2A
ADB_TARGET = 0x1B
ADB_CMD_SET = 0x07
ACK_REQ = 0x40
IFACE_TRIPLE = (0xFF, 0x43, 0x01)
EP_OUT, EP_IN = 0x04, 0x85

OLD_NEEDED = b"libandroid_net.so\x00"
NEW_NEEDED = b"/vendor/odji/b.so\x00"
assert len(OLD_NEEDED) == len(NEW_NEEDED) == 18

_T8 = bytes.fromhex(
    "005ebce2613fdd83c29c7e20a3fd1f419dc3217ffca2401e5f01e3bd3e6082dc237d9fc1421cfea0e1bf5d0380de3c62"
    "bee0025cdf81633d7c22c09e1d43a1ff4618faa427799bc584da3866e5bb5907db856739bae406581947a5fb7826c49a"
    "653bd987045ab8e6a7f91b45c6987a24f8a6441a99c7257b3a6486d85b05e7b98cd2306eedb3510f4e10f2ac2f7193cd"
    "114fadf3702ecc92d38d6f31b2ec0e50aff1134dce90722c6d33d18f0c52b0ee326c8ed0530defb1f0ae4c1291cf2d73"
    "ca947628abf517490856b4ea6937d58b5709ebb536688ad495cb2977f4aa4816e9b7550b88d6346a2b7597c94a14f6a8"
    "742ac896154ba9f7b6e80a54d7896b35"
)
_T16 = [
    0x0000, 0x1189, 0x2312, 0x329B, 0x4624, 0x57AD, 0x6536, 0x74BF, 0x8C48, 0x9DC1, 0xAF5A, 0xBED3, 0xCA6C, 0xDBE5, 0xE97E, 0xF8F7,
    0x1081, 0x0108, 0x3393, 0x221A, 0x56A5, 0x472C, 0x75B7, 0x643E, 0x9CC9, 0x8D40, 0xBFDB, 0xAE52, 0xDAED, 0xCB64, 0xF9FF, 0xE876,
    0x2102, 0x308B, 0x0210, 0x1399, 0x6726, 0x76AF, 0x4434, 0x55BD, 0xAD4A, 0xBCC3, 0x8E58, 0x9FD1, 0xEB6E, 0xFAE7, 0xC87C, 0xD9F5,
    0x3183, 0x200A, 0x1291, 0x0318, 0x77A7, 0x662E, 0x54B5, 0x453C, 0xBDCB, 0xAC42, 0x9ED9, 0x8F50, 0xFBEF, 0xEA66, 0xD8FD, 0xC974,
    0x4204, 0x538D, 0x6116, 0x709F, 0x0420, 0x15A9, 0x2732, 0x36BB, 0xCE4C, 0xDFC5, 0xED5E, 0xFCD7, 0x8868, 0x99E1, 0xAB7A, 0xBAF3,
    0x5285, 0x430C, 0x7197, 0x601E, 0x14A1, 0x0528, 0x37B3, 0x263A, 0xDECD, 0xCF44, 0xFDDF, 0xEC56, 0x98E9, 0x8960, 0xBBFB, 0xAA72,
    0x6306, 0x728F, 0x4014, 0x519D, 0x2522, 0x34AB, 0x0630, 0x17B9, 0xEF4E, 0xFEC7, 0xCC5C, 0xDDD5, 0xA96A, 0xB8E3, 0x8A78, 0x9BF1,
    0x7387, 0x620E, 0x5095, 0x411C, 0x35A3, 0x242A, 0x16B1, 0x0738, 0xFFCF, 0xEE46, 0xDCDD, 0xCD54, 0xB9EB, 0xA862, 0x9AF9, 0x8B70,
    0x8408, 0x9581, 0xA71A, 0xB693, 0xC22C, 0xD3A5, 0xE13E, 0xF0B7, 0x0840, 0x19C9, 0x2B52, 0x3ADB, 0x4E64, 0x5FED, 0x6D76, 0x7CFF,
    0x9489, 0x8500, 0xB79B, 0xA612, 0xD2AD, 0xC324, 0xF1BF, 0xE036, 0x18C1, 0x0948, 0x3BD3, 0x2A5A, 0x5EE5, 0x4F6C, 0x7DF7, 0x6C7E,
    0xA50A, 0xB483, 0x8618, 0x9791, 0xE32E, 0xF2A7, 0xC03C, 0xD1B5, 0x2942, 0x38CB, 0x0A50, 0x1BD9, 0x6F66, 0x7EEF, 0x4C74, 0x5DFD,
    0xB58B, 0xA402, 0x9699, 0x8710, 0xF3AF, 0xE226, 0xD0BD, 0xC134, 0x39C3, 0x284A, 0x1AD1, 0x0B58, 0x7FE7, 0x6E6E, 0x5CF5, 0x4D7C,
    0xC60C, 0xD785, 0xE51E, 0xF497, 0x8028, 0x91A1, 0xA33A, 0xB2B3, 0x4A44, 0x5BCD, 0x6956, 0x78DF, 0x0C60, 0x1DE9, 0x2F72, 0x3EFB,
    0xD68D, 0xC704, 0xF59F, 0xE416, 0x90A9, 0x8120, 0xB3BB, 0xA232, 0x5AC5, 0x4B4C, 0x79D7, 0x685E, 0x1CE1, 0x0D68, 0x3FF3, 0x2E7A,
    0xE70E, 0xF687, 0xC41C, 0xD595, 0xA12A, 0xB0A3, 0x8238, 0x93B1, 0x6B46, 0x7ACF, 0x4854, 0x59DD, 0x2D62, 0x3CEB, 0x0E70, 0x1FF9,
    0xF78F, 0xE606, 0xD49D, 0xC514, 0xB1AB, 0xA022, 0x92B9, 0x8330, 0x7BC7, 0x6A4E, 0x58D5, 0x495C, 0x3DE3, 0x2C6A, 0x1EF1, 0x0F78,
]

USE_COLOR = sys.stdout.isatty() and os.environ.get("NO_COLOR") is None


def c(code: str, text: str) -> str:
    return f"\033[{code}m{text}\033[0m" if USE_COLOR else text


def info(msg: str) -> None:
    print(f"{c('36;1', '[INFO]')} {msg}", flush=True)


def ok(msg: str) -> None:
    print(f"{c('32;1', '[ OK ]')} {msg}", flush=True)


def warn(msg: str) -> None:
    print(f"{c('33;1', '[WARN]')} {msg}", flush=True)


def fail(msg: str) -> None:
    print(f"{c('31;1', '[FAIL]')} {msg}", file=sys.stderr, flush=True)


def banner() -> None:
    print(c("36;1", "=" * 68))
    print(c("36;1", f"   AnalG3N - DJI Goggles 3 Analog FPV & QoL Installer (v{VERSION})"))
    print(c("36;1", "   https://codeberg.org/yi5/AnalG3N | Based on OpenDJI | RX-Only"))
    print(c("36;1", "=" * 68))
    print()


# ---- DUML CRC & Frame helpers ----

def crc8(data: bytes) -> int:
    v = 0x77
    for b in data:
        v = _T8[(v ^ b) & 0xFF]
    return v


def crc16(data: bytes) -> int:
    v = 0x3692
    for b in data:
        v = _T16[(v ^ b) & 0xFF] ^ (v >> 8)
    return v & 0xFFFF


def duml_frame(dst: int, cmd_set: int, cmd_id: int, payload: bytes, ack: int, seq: int) -> bytes:
    body = bytes([HOST_ADDR, dst, seq & 0xFF, (seq >> 8) & 0xFF, ack, cmd_set, cmd_id]) + payload
    n = len(body) + 6
    hdr = bytes([0x55, n & 0xFF, ((n >> 8) & 0x03) | 0x04])
    hdr += bytes([crc8(hdr)])
    f = hdr + body
    c16 = crc16(f)
    return f + bytes([c16 & 0xFF, (c16 >> 8) & 0xFF])


def duml_selftest() -> None:
    want = "550e04662a1b112740076401349d"
    got = duml_frame(ADB_TARGET, ADB_CMD_SET, 0x64, b"\x01", ACK_REQ, 0x2711).hex()
    if got != want:
        raise RuntimeError(f"DUML CRC selftest failed: {got} != {want}")


# ---- Host tools discovery (ADB + PyUSB/libusb) ----

def find_adb() -> str | None:
    adb_name = "adb.exe" if platform.system() == "Windows" else "adb"
    local_adb = ROOT / "platform-tools" / adb_name
    if local_adb.is_file():
        return str(local_adb)
    adb = shutil.which("adb")
    if adb:
        return adb
    candidates = [
        Path("/opt/homebrew/bin/adb"),
        Path("/usr/local/bin/adb"),
        Path.home() / "Library/Android/sdk/platform-tools/adb",
        Path.home() / "Android/Sdk/platform-tools/adb",
        Path("/usr/bin/adb"),
    ]
    if platform.system() == "Windows":
        la = os.environ.get("LOCALAPPDATA", "")
        if la:
            candidates.insert(0, Path(la) / "Android/Sdk/platform-tools/adb.exe")
    for p in candidates:
        if p.is_file():
            return str(p)
    return None


def _pe_dll_bits(path: str) -> int | None:
    """Return 64 or 32 for a Windows PE DLL, or None if unreadable."""
    try:
        with open(path, "rb") as f:
            f.seek(0x3C)
            off = struct.unpack("<I", f.read(4))[0]
            f.seek(off + 4)
            mach = struct.unpack("<H", f.read(2))[0]
        return {0x8664: 64, 0x014C: 32}.get(mach)
    except Exception:
        return None


def _find_windows_libusb0_dll() -> str | None:
    """Find a bitness-matching libusb0.dll (installer folder, DJI Assistant 2,
    or Windows System32/SysWOW64 where DJI's .sys driver installs it)."""
    proc_bits = struct.calcsize("P") * 8
    sys_root = os.environ.get("SystemRoot", r"C:\Windows")
    candidates = [str(ROOT / "libusb0.dll")]
    candidates += glob.glob(r"C:\Program Files (x86)\DJI Product\*\DJIEngine\libusb0.dll")
    candidates += glob.glob(r"C:\Program Files\DJI Product\*\DJIEngine\libusb0.dll")
    candidates += glob.glob(r"C:\Program Files (x86)\DJI Product\*\*\libusb0.dll")
    candidates += glob.glob(r"C:\Program Files\DJI Product\*\*\libusb0.dll")
    if proc_bits == 64:
        candidates.append(os.path.join(sys_root, "System32", "libusb0.dll"))
    else:
        candidates.append(os.path.join(sys_root, "SysWOW64", "libusb0.dll"))
        candidates.append(os.path.join(sys_root, "System32", "libusb0.dll"))
    for path in candidates:
        if os.path.isfile(path) and _pe_dll_bits(path) == proc_bits:
            return path
    return None


_USB_BACKEND_KIND: str | None = None


def get_usb_backend():
    """Return a PyUSB backend.

    On Windows, prefer libusb0 (DJI's signed .sys driver + libusb0.dll shipped
    with DJI Assistant 2) so users do not need Zadig/WinUSB driver swaps.
    Fall back to libusb_package or system/Homebrew libusb-1.0.
    """
    global _USB_BACKEND_KIND
    if platform.system() == "Windows":
        try:
            import usb.backend.libusb0 as libusb0
            dll = _find_windows_libusb0_dll()
            if dll:
                be = libusb0.get_backend(find_library=lambda _name, p=dll: p)
                if be is not None:
                    _USB_BACKEND_KIND = "libusb0"
                    return be
            be = libusb0.get_backend()
            if be is not None:
                _USB_BACKEND_KIND = "libusb0"
                return be
        except Exception:
            pass

    try:
        import libusb_package
        be = libusb_package.get_libusb1_backend()
        if be is not None:
            _USB_BACKEND_KIND = "libusb1"
            return be
    except Exception:
        pass

    try:
        import usb.backend.libusb1 as libusb1
    except ImportError:
        _USB_BACKEND_KIND = None
        return None
    be = libusb1.get_backend()
    if be is not None:
        _USB_BACKEND_KIND = "libusb1"
        return be
    lib_candidates = [
        "/opt/homebrew/lib/libusb-1.0.dylib",
        "/usr/local/lib/libusb-1.0.dylib",
        "/usr/lib/x86_64-linux-gnu/libusb-1.0.so.0",
        "/usr/lib/aarch64-linux-gnu/libusb-1.0.so.0",
        "/usr/lib64/libusb-1.0.so.0",
    ]
    for path in lib_candidates:
        if os.path.exists(path):
            be = libusb1.get_backend(find_library=lambda _name, p=path: p)
            if be is not None:
                _USB_BACKEND_KIND = "libusb1"
                return be
    _USB_BACKEND_KIND = None
    return None


def _has_pyusb() -> bool:
    try:
        import usb.core  # noqa: F401
        return True
    except ImportError:
        return False


def _platform_tools_url() -> str:
    sys_name = platform.system()
    if sys_name == "Darwin":
        return "https://dl.google.com/android/repository/platform-tools-latest-darwin.zip"
    if sys_name == "Windows":
        return "https://dl.google.com/android/repository/platform-tools-latest-windows.zip"
    return "https://dl.google.com/android/repository/platform-tools-latest-linux.zip"


def _download_platform_tools() -> bool:
    url = _platform_tools_url()
    info(f"Downloading official Android Platform-Tools ({url})...")
    try:
        with tempfile.TemporaryDirectory() as tmp:
            zip_path = Path(tmp) / "platform-tools.zip"
            urllib.request.urlretrieve(url, zip_path)
            with zipfile.ZipFile(zip_path, "r") as zf:
                zf.extractall(ROOT)
        adb_name = "adb.exe" if platform.system() == "Windows" else "adb"
        adb_path = ROOT / "platform-tools" / adb_name
        if adb_path.is_file() and platform.system() != "Windows":
            adb_path.chmod(adb_path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        return adb_path.is_file()
    except Exception as exc:  # noqa: BLE001
        warn(f"Could not download Android Platform-Tools: {exc}")
        return False


def _install_adb_auto() -> bool:
    sys_name = platform.system()
    if sys_name == "Darwin" and shutil.which("brew"):
        info("Installing android-platform-tools via Homebrew...")
        r = subprocess.run(["brew", "install", "android-platform-tools"], check=False)
        if r.returncode == 0 and find_adb():
            return True
    elif sys_name == "Linux":
        for mgr, cmd in (
            ("apt-get", ["sudo", "apt-get", "update"]),
            ("dnf", ["sudo", "dnf", "install", "-y", "android-tools"]),
            ("pacman", ["sudo", "pacman", "-S", "--noconfirm", "android-tools"]),
        ):
            if shutil.which(mgr):
                if mgr == "apt-get":
                    info("Installing android-tools-adb via apt-get...")
                    subprocess.run(cmd, check=False)
                    r = subprocess.run(["sudo", "apt-get", "install", "-y", "android-tools-adb"], check=False)
                else:
                    info(f"Installing android-tools via {mgr}...")
                    r = subprocess.run(cmd, check=False)
                if r.returncode == 0 and find_adb():
                    return True
                break
    return _download_platform_tools()


def _install_python_packages_auto(pkgs: list[str]) -> tuple[bool, str | None]:
    """Install Python packages into the current interpreter, or a local .venv on PEP 668."""
    info(f"Installing Python package(s): {', '.join(pkgs)}...")
    r = subprocess.run([sys.executable, "-m", "pip", "install", *pkgs], check=False)
    if r.returncode == 0:
        return True, None

    venv_dir = ROOT / ".venv"
    venv_py = venv_dir / ("Scripts/python.exe" if platform.system() == "Windows" else "bin/python3")
    venv_pip = venv_dir / ("Scripts/pip.exe" if platform.system() == "Windows" else "bin/pip")
    info(f"System pip declined; setting up local virtual environment in {venv_dir}...")
    if not venv_py.is_file():
        vr = subprocess.run([sys.executable, "-m", "venv", str(venv_dir)], check=False)
        if vr.returncode != 0 or not venv_pip.is_file():
            return False, None
    pr = subprocess.run([str(venv_pip), "install", *pkgs], check=False)
    if pr.returncode == 0 and venv_py.is_file():
        return True, str(venv_py)
    return False, None


def _install_libusb_auto() -> tuple[bool, str | None]:
    sys_name = platform.system()
    if sys_name == "Darwin" and shutil.which("brew"):
        info("Installing libusb via Homebrew...")
        r = subprocess.run(["brew", "install", "libusb"], check=False)
        if r.returncode == 0:
            return True, None
    elif sys_name == "Linux":
        for mgr, cmd in (
            ("apt-get", ["sudo", "apt-get", "install", "-y", "libusb-1.0-0"]),
            ("dnf", ["sudo", "dnf", "install", "-y", "libusb1"]),
            ("pacman", ["sudo", "pacman", "-S", "--noconfirm", "libusb"]),
        ):
            if shutil.which(mgr):
                info(f"Installing libusb via {mgr}...")
                r = subprocess.run(cmd, check=False)
                if r.returncode == 0:
                    return True, None
                break
    # Fallback on Windows (or macOS/Linux without brew/apt): bundled libusb wheel
    return _install_python_packages_auto(["libusb-package"])


def _adb_manual_hint() -> str:
    sys_name = platform.system()
    if sys_name == "Darwin":
        return "brew install android-platform-tools"
    if sys_name == "Linux":
        return "sudo apt install android-tools-adb"
    return "Download Android Platform-Tools into ./platform-tools/ or add adb.exe to PATH"


def _libusb_manual_hint() -> str:
    sys_name = platform.system()
    if sys_name == "Darwin":
        return "brew install libusb"
    if sys_name == "Linux":
        return "sudo apt install libusb-1.0-0"
    return "Install DJI Assistant 2 (provides DJI's .sys driver + libusb0.dll), or pip install libusb-package"


def detect_missing_dependencies() -> list[dict[str, object]]:
    """Return a list of missing host dependencies with metadata for interactive setup."""
    missing: list[dict[str, object]] = []
    if not find_adb():
        missing.append({
            "name": "adb",
            "required": True,
            "reason": "Required to communicate with the goggles over USB.",
            "manual": _adb_manual_hint(),
        })
    has_pyusb = _has_pyusb()
    if not has_pyusb:
        missing.append({
            "name": "pyusb",
            "required": False,
            "reason": "Needed to automatically enable session ADB root over USB-OTG (DUML).",
            "manual": "pip3 install pyusb",
        })
    if has_pyusb and get_usb_backend() is None:
        missing.append({
            "name": "libusb",
            "required": False,
            "reason": "Native USB backend needed by pyusb for automatic USB-OTG root.",
            "manual": _libusb_manual_hint(),
        })
    return missing


def ensure_host_dependencies(assume_yes: bool = False) -> str:
    """Verify host dependencies upfront. Stop and ask the user to install any
    missing tools before touching the goggles. Returns the resolved adb path."""
    missing = detect_missing_dependencies()
    if not missing:
        adb_bin = find_adb()
        assert adb_bin is not None
        ok(f"Host dependencies OK (adb: {adb_bin}, pyusb + libusb ready).")
        return adb_bin

    print()
    warn("Missing host dependencies detected:")
    for dep in missing:
        tag = "REQUIRED" if dep["required"] else "RECOMMENDED"
        print(f"    - {dep['name']} [{tag}]: {dep['reason']}")
        print(f"      Manual install: {dep['manual']}")
    print()

    do_install = assume_yes
    if not assume_yes:
        ans = input("  Install missing dependencies automatically now? [Y/n]: ").strip().lower()
        do_install = ans in ("", "y", "yes")

    reexec_py: str | None = None
    if do_install:
        names = {str(d["name"]) for d in missing}
        if "adb" in names:
            if _install_adb_auto():
                ok("Android 'adb' installed.")
            else:
                warn("Automatic 'adb' installation did not succeed.")
        if "pyusb" in names:
            pkgs = ["pyusb"]
            if platform.system() == "Windows" and not _find_windows_libusb0_dll():
                pkgs.append("libusb-package")
            ok_py, venv_py = _install_python_packages_auto(pkgs)
            if ok_py:
                ok("Python package 'pyusb' installed.")
                if venv_py:
                    reexec_py = venv_py
                elif get_usb_backend() is None:
                    ok_usb, venv_py2 = _install_libusb_auto()
                    if ok_usb:
                        ok("USB backend 'libusb' installed.")
                        if venv_py2:
                            reexec_py = venv_py2
                    else:
                        warn("Automatic 'libusb' installation did not succeed.")
            else:
                warn("Automatic 'pyusb' installation did not succeed.")
        elif "libusb" in names:
            ok_usb, venv_py = _install_libusb_auto()
            if ok_usb:
                ok("USB backend 'libusb' installed.")
                if venv_py:
                    reexec_py = venv_py
            else:
                warn("Automatic 'libusb' installation did not succeed.")

        if reexec_py and os.path.abspath(reexec_py) != os.path.abspath(sys.executable):
            info(f"Restarting installer inside local virtual environment ({reexec_py})...")
            # O06: on Windows os.execv spawns a new, detached process and returns, so the
            # install.bat launcher would read the dead parent's exit code and "pause" while
            # the real install runs on. Keep the launcher waiting on the right process there.
            if platform.system() == "Windows":
                raise SystemExit(subprocess.run(
                    [reexec_py, str(Path(__file__).resolve()), *sys.argv[1:]]).returncode)
            os.execv(reexec_py, [reexec_py, str(Path(__file__).resolve()), *sys.argv[1:]])

    # Re-check after attempted install (or if user declined).
    still_missing = detect_missing_dependencies()
    adb_bin = find_adb()
    if not adb_bin:
        fail("Android 'adb' is still missing and is required to continue.")
        print(f"    Manual install: {_adb_manual_hint()}")
        raise SystemExit(1)

    non_adb_missing = [d for d in still_missing if d["name"] != "adb"]
    if non_adb_missing:
        names_str = ", ".join(str(d["name"]) for d in non_adb_missing)
        warn(f"Optional USB-OTG root dependencies still missing: {names_str}")
        if not assume_yes:
            ans = input(
                "  Continue anyway (only works if ADB root is already active on the goggles)? [y/N]: "
            ).strip().lower()
            if ans not in ("y", "yes"):
                raise SystemExit("Cancelled. Please install the missing dependencies and run again.")

    ok(f"ADB found: {adb_bin}")
    return adb_bin


def find_duml_usb_device():
    """Find DJI Goggles 3 (2ca3:0020) presenting DUML interface MI04 (ff/43/01, 0x04/0x85)."""
    try:
        import usb.core
    except ImportError:
        return None, None, "pyusb_missing"

    backend = get_usb_backend()
    if backend is None:
        return None, None, "libusb_missing"

    try:
        devs = list(usb.core.find(find_all=True, idVendor=VENDOR_ID, idProduct=PRODUCT_ID, backend=backend) or [])
    except Exception as exc:
        return None, None, f"usb_error:{exc}"

    fallback_match = None
    for dev in devs:
        try:
            cfg = dev.get_active_configuration()
        except Exception:
            try:
                cfg = next(iter(dev), None)
            except Exception:
                cfg = None
        if cfg is None:
            continue
        for itf in cfg:
            eps = {ep.bEndpointAddress for ep in itf}
            if EP_OUT in eps and EP_IN in eps:
                if (itf.bInterfaceClass, itf.bInterfaceSubClass, itf.bInterfaceProtocol) == IFACE_TRIPLE:
                    return dev, itf, "ok"
                if fallback_match is None and itf.bInterfaceNumber == 4:
                    fallback_match = (dev, itf)
    if fallback_match is not None:
        return fallback_match[0], fallback_match[1], "ok"
    return None, None, "not_found"


def query_duml_firmware_version() -> tuple[str | None, str | None]:
    """Read-only DUML query (00/4F identity XML) to detect model & firmware before ADB root."""
    if not (TOOLS_DIR / "duml").is_dir():
        return None, None
    sys.path.insert(0, str(TOOLS_DIR))
    try:
        from duml.client import DumlClient
        from duml.transport import UsbTransport
    except Exception:
        return None, None

    t = None
    try:
        be = get_usb_backend()
        if be is not None and not os.environ.get("DYLD_LIBRARY_PATH"):
            os.environ["DYLD_LIBRARY_PATH"] = "/opt/homebrew/lib:/usr/local/lib"
        t = UsbTransport.find()
        cli = DumlClient(t, source=HOST_ADDR, reply_timeout=1.2)
        xml_bytes = cli.identity_xml()
        if not xml_bytes:
            return None, None
        text = xml_bytes.decode("latin-1", "replace")
        m_dev = re.search(r"<device[^>]*id=\"([^\"]+)\"", text)
        m_fw = re.search(r"formal=\"([0-9.]+)\"", text)
        if not m_fw:
            m_fw = re.search(r"<version>([0-9.]+)</version>", text)
        return (m_dev.group(1) if m_dev else None, m_fw.group(1) if m_fw else None)
    except Exception:
        return None, None
    finally:
        if t is not None:
            try:
                t.close()
            except Exception:
                pass


def enable_adb_root_via_duml(dev, itf) -> bool:
    """Send verified DUML 0x1b / 07 / 60..6f ADB root enable sequence."""
    import usb.util

    info(f"Enabling ADB root shell via DUML (USB {dev.idVendor:04x}:{dev.idProduct:04x})...")
    try:
        if platform.system() == "Linux":
            try:
                if dev.is_kernel_driver_active(itf.bInterfaceNumber):
                    dev.detach_kernel_driver(itf.bInterfaceNumber)
            except Exception:
                pass
        usb.util.claim_interface(dev, itf.bInterfaceNumber)
    except Exception as exc:
        if _USB_BACKEND_KIND == "libusb0":
            # Under Windows libusb0 (DJI's .sys driver), each interface is a
            # standalone device node and claim_interface may return a benign error
            # even though bulk writes on EP_OUT/EP_IN succeed.
            info(f"libusb0 claim_interface note ({exc}); continuing on DJI .sys driver...")
        else:
            fail(f"Could not claim DUML USB interface: {exc}")
            if platform.system() == "Darwin":
                warn("macOS tip: make sure DJI Assistant 2 is closed.")
            elif platform.system() == "Linux":
                warn("Linux tip: run with sudo or add a udev rule for 2ca3:0020.")
            elif platform.system() == "Windows":
                warn("Windows tip: install DJI Assistant 2 (provides DJI's .sys driver + libusb0.dll) and close the Assistant app before running.")
            return False

    disconnected = False
    try:
        for n, cid in enumerate(range(0x60, 0x70)):
            pkt = duml_frame(ADB_TARGET, ADB_CMD_SET, cid, b"\x01", ACK_REQ, 0x2711 + n)
            try:
                dev.write(EP_OUT, pkt, timeout=1000)
                print(f"    -> sent DUML 07/{cid:02x}", flush=True)
            except Exception as exc:
                ok(f"USB reconnect detected after cmd_id 0x{cid:02x} ({type(exc).__name__}) -> ADB root enabled!")
                disconnected = True
                break
            time.sleep(0.2)
            try:
                dev.read(EP_IN, 512, timeout=250)
            except Exception:
                pass
    finally:
        try:
            usb.util.dispose_resources(dev)
        except Exception:
            pass

    if not disconnected:
        warn("DUML scan finished without immediate USB disconnect — checking ADB anyway...")
    return True


# ---- ADB wrapper ----

class Adb:
    def __init__(
        self,
        adb_bin: str,
        serial: str | None = None,
        *,
        selinux_bypass: bool | None = None,
        assume_yes: bool = False,
    ):
        self.adb_bin = adb_bin
        self.serial = serial
        self.selinux_bypass = selinux_bypass
        self.assume_yes = assume_yes

    def _base(self) -> list[str]:
        cmd = [self.adb_bin]
        if self.serial:
            cmd += ["-s", self.serial]
        return cmd

    def devices(self) -> list[str]:
        r = subprocess.run([self.adb_bin, "devices"], capture_output=True, text=True, timeout=15)
        out = []
        for line in r.stdout.splitlines()[1:]:
            parts = line.strip().split()
            if len(parts) >= 2 and parts[1] == "device":
                out.append(parts[0])
        return out

    def shell(self, cmd: str, check: bool = True, timeout: int = 60) -> subprocess.CompletedProcess:
        r = subprocess.run(self._base() + ["shell", cmd], capture_output=True, text=True, timeout=timeout)
        if check and r.returncode != 0:
            raise RuntimeError(f"adb shell failed (rc={r.returncode}): {cmd}\n{r.stdout}{r.stderr}")
        return r

    def push(self, src: Path, dst: str, timeout: int = 60) -> None:
        r = subprocess.run(self._base() + ["push", str(src), dst], capture_output=True, text=True, timeout=timeout)
        if r.returncode != 0:
            raise RuntimeError(f"adb push failed ({src} -> {dst}):\n{r.stdout}{r.stderr}")

    def pull(self, src: str, dst: Path, timeout: int = 60) -> None:
        dst.parent.mkdir(parents=True, exist_ok=True)
        r = subprocess.run(self._base() + ["pull", src, str(dst)], capture_output=True, text=True, timeout=timeout)
        if r.returncode != 0:
            raise RuntimeError(f"adb pull failed ({src} -> {dst}):\n{r.stdout}{r.stderr}")


def is_script(path: Path) -> bool:
    """Shell scripts run on the goggles (Android mksh) and break on CRLF line endings."""
    if path.suffix in (".sh", ".command"):
        return True
    try:
        with path.open("rb") as f:
            return f.read(2) == b"#!"
    except OSError:
        return False


def payload_bytes(path: Path) -> bytes:
    """Exact bytes deployed to the goggles: scripts with LF endings, everything else as-is.

    A Windows checkout with core.autocrlf=true gives .sh files CRLF endings; pushed as-is,
    s2_rf_switch.sh fails with "syntax error: unexpected 'do'" and analog never starts.
    """
    data = path.read_bytes()
    return data.replace(b"\r\n", b"\n") if is_script(path) else data


def push_payload_file(adb, src: Path, dst: str) -> None:
    """adb push, normalizing scripts to LF through a temp copy (source is never modified)."""
    data = payload_bytes(src)
    if data == src.read_bytes():
        adb.push(src, dst)
        return
    with tempfile.TemporaryDirectory() as tmp:
        norm = Path(tmp) / src.name
        norm.write_bytes(data)
        adb.push(norm, dst)


def file_md5(path: Path) -> str:
    h = hashlib.md5()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


# ---- Connection & Root Acquisition ----

# Guarded devmem SELinux permissive flip for DJI Goggles 3 (v01.00.1600),
# oriented on OpenGoggles (https://github.com/morrob955/OpenGoggles).
# Reads 32-bit sentinel at 0x17B6648 first and ONLY clears 0x17B6649 when the
# exact expected value (0x01000100) is present, so other builds are never poked.
G3_SELINUX_DEVMEM_GUARD_ADDR = "0x17B6648"
G3_SELINUX_DEVMEM_GUARD_VAL = "0x01000100"
G3_SELINUX_DEVMEM_POKE_ADDR = "0x17B6649"


def ensure_selinux_permissive_via_devmem(adb: Adb) -> bool:
    """Flip SELinux Permissive directly over ADB via guarded busybox devmem.

    Works on DJI Goggles 3 firmware v01.00.1600 with zero external dependencies
    and without bouncing the ADB server. Safe no-op (returns False) on any
    kernel/firmware where the 32-bit guard sentinel does not match.
    """
    info("Attempting built-in guarded devmem SELinux bypass (Goggles 3 v01.00.1600)...")
    probe = adb.shell(
        f"busybox devmem {G3_SELINUX_DEVMEM_GUARD_ADDR} 32 2>/dev/null || true",
        check=False,
        timeout=15,
    ).stdout.strip().lower()
    if probe != G3_SELINUX_DEVMEM_GUARD_VAL.lower():
        info(
            f"Built-in devmem guard mismatch (got '{probe or 'unavailable'}', "
            f"expected {G3_SELINUX_DEVMEM_GUARD_VAL}); skipping direct devmem poke."
        )
        return False

    adb.shell(
        f"busybox devmem {G3_SELINUX_DEVMEM_POKE_ADDR} 8 0x00",
        check=False,
        timeout=15,
    )
    enf = adb.shell(
        "getenforce 2>/dev/null || cat /sys/fs/selinux/enforce 2>/dev/null || true",
        check=False,
        timeout=10,
    ).stdout.strip().lower()
    if enf in ("permissive", "0"):
        ok("SELinux set Permissive via built-in guarded devmem!")
        return True
    warn(f"Guarded devmem poke ran, but getenforce still reports '{enf or 'unknown'}'.")
    return False


def wait_for_goggles_adb_root(adb_bin: str, serial: str | None, skip_fw_check: bool, assume_yes: bool) -> Adb:
    adb = Adb(adb_bin, serial)
    info("Waiting for DJI Goggles 3 over USB-C / OTG (ADB or standard DJI mode)...")
    print("    -> Power on the goggles and connect them with a USB-C data cable.", flush=True)
    print("    -> Press Ctrl+C to cancel.\n", flush=True)

    warned_usb_deps = False
    spinner = "|/-\\"
    tick = 0

    while True:
        # 1. Check if ADB device is already online
        devs = adb.devices()
        if serial and serial in devs:
            target_serial = serial
        elif not serial and devs:
            target_serial = devs[0]
        else:
            target_serial = None

        if target_serial:
            adb.serial = target_serial
            r = adb.shell("id", check=False, timeout=10)
            if r.returncode == 0 and "uid=0" in r.stdout:
                print("\r" + " " * 70 + "\r", end="", flush=True)
                ok(f"ADB root shell connected! (serial={target_serial}, {r.stdout.strip()})")
                return adb
            elif r.returncode == 0:
                warn(f"ADB device found ({target_serial}) without root ({r.stdout.strip()}). Trying adb root...")
                subprocess.run([adb_bin, "-s", target_serial, "root"], capture_output=True, timeout=10)
                time.sleep(2)
                continue

        # 2. Check if Goggles 3 is connected in standard USB/OTG DUML mode (2ca3:0020)
        dev, itf, st = find_duml_usb_device()
        if st == "ok" and dev is not None and itf is not None:
            print("\r" + " " * 70 + "\r", end="", flush=True)
            ok("DJI Goggles detected in USB-OTG / DUML mode (2ca3:0020)!")

            info("Reading model & firmware version via DUML (read-only)...")
            duml_dev, duml_fw = query_duml_firmware_version()
            if duml_dev or duml_fw:
                info(f"DUML identity: device={duml_dev or 'unknown'}, firmware={duml_fw or 'unknown'}")
                if duml_fw and duml_fw not in ("01.00.1600", "01.00.1400") and not skip_fw_check:
                    warn(f"Detected firmware '{duml_fw}' differs from verified firmware '01.00.1600'!")
                    print()
                    print(c("33;1", "  RECOMMENDATION: Update DJI Goggles 3 to firmware 01.00.1600 first"))
                    print(c("33;1", "  using 'DJI Assistant 2 (Consumer Drones Series)'."))
                    print(c("33;1", "  (This open-source installer intentionally ships zero proprietary"))
                    print(c("33;1", "   DJI firmware images.)"))
                    print()
                    if not assume_yes:
                        ans = input("  Continue enabling ADB root / checking device anyway? [y/N]: ").strip().lower()
                        if ans not in ("y", "yes"):
                            raise SystemExit("Cancelled — please update to firmware 01.00.1600 via DJI Assistant 2 first.")
            dev, itf, st = find_duml_usb_device()
            if st == "ok" and dev is not None and itf is not None:
                enable_adb_root_via_duml(dev, itf)
                info("Waiting up to 30 s for ADB root re-enumeration after USB reconnect...")
                for _ in range(30):
                    time.sleep(1)
                    devs = adb.devices()
                    if devs:
                        adb.serial = serial if (serial and serial in devs) else devs[0]
                        r = adb.shell("id", check=False, timeout=10)
                        if r.returncode == 0 and "uid=0" in r.stdout:
                            ok(f"ADB root shell active! (serial={adb.serial}, {r.stdout.strip()})")
                            return adb
                warn("ADB not online yet — continuing to wait for USB-C / OTG...")
        elif st in ("pyusb_missing", "libusb_missing") and not warned_usb_deps:
            print("\r" + " " * 70 + "\r", end="", flush=True)
            if st == "pyusb_missing":
                warn("Python package 'pyusb' not found (only needed if ADB is not already active).")
                warn("Install: pip3 install pyusb")
            else:
                warn("'libusb' not found (only needed if ADB is not already active).")
                if platform.system() == "Darwin":
                    warn("macOS fix: brew install libusb")
            warned_usb_deps = True

        print(f"\r  [{spinner[tick % 4]}] Waiting for DJI Goggles 3 (USB-C / OTG or ADB)... ", end="", flush=True)
        tick += 1
        time.sleep(0.8)


# ---- Payload & Device Verification ----

REQUIRED_PAYLOAD = [
    "s2_ap_hook_g3.bin",
    "s2_cp_hook_g3.bin",
    "s2_ap_hook.bin",
    "s2_sdr_daemon",
    "s2_usb3_ctl",
    "s2_tg_radio",
    "tg_radio_hook.bin",
    "die_probe",
    "b.so",
    "libodji_loader.so",
    "s2_rf_switch.sh",
    "odji_boot.sh",
    "uninstall.sh",
    "test_dlopen_gps",
    "mods/mod_display_hook.so",
    "mods/mod_input_guard.so",
    "mods/mod_analog_menu.so",
    "mods/mod_sdr_view.so",
    "mods/mod_switch_aircraft.so",
    "mods/mod_sounds.so",
    "mods/mod_background.so",
    "mods/mod_cal_hide.so",
]


def verify_local_payload() -> dict[str, str]:
    info(f"Verifying local v{VERSION} AnalG3N installer payload...")
    hashes: dict[str, str] = {}
    for rel in REQUIRED_PAYLOAD:
        p = PAYLOAD_DIR / rel
        if not p.is_file():
            raise SystemExit(f"ERROR: Missing payload file: {p}")
        hashes[rel] = hashlib.md5(payload_bytes(p)).hexdigest()
    hook_sz = (PAYLOAD_DIR / "s2_ap_hook_g3.bin").stat().st_size
    # 24 KiB = HOOK_ITCM in s2_ap_hook.ld and the on-device loader's check (s2_rf_switch.sh)
    if hook_sz > 24576:
        raise SystemExit(f"ERROR: s2_ap_hook_g3.bin exceeds 24 KiB ITCM limit ({hook_sz} > 24576 B)")
    cp_sz = (PAYLOAD_DIR / "s2_cp_hook_g3.bin").stat().st_size
    if cp_sz > 6912:
        raise SystemExit(f"ERROR: s2_cp_hook_g3.bin exceeds 6912 B CP ITCM limit ({cp_sz} > 6912 B)")
    ok(f"All {len(REQUIRED_PAYLOAD)} payload files verified (AP hook: {hook_sz} B <= 24576 B, CP DSP hook: {cp_sz} B <= 6912 B).")
    if VERSION.endswith("-unversioned"):
        warn("payload/VERSION is missing: these binaries were not built by build_payload.sh,"
             " so they may not match the current source. Run installer/build_payload.sh first.")
    return hashes


SUPPORT_CONTACT = "yi5 on Discord (@yi5)"


def collect_fw_report(adb: Adb) -> Path | None:
    """Unverified firmware: save the read-only, privacy-safe report of tools/fw_offset_finder.py
    next to the installer, so the user can send it in. Returns its path, or None."""
    import importlib.util
    finder = ROOT.parent / "tools" / "fw_offset_finder.py"
    if not finder.is_file():
        return None
    out = ROOT / f"firmware_report_{datetime.now():%Y%m%d_%H%M%S}.tar.gz"
    info("Saving a firmware report (read-only, nothing is written to the goggles)...")
    os.environ["PATH"] = str(Path(adb.adb_bin).parent) + os.pathsep + os.environ.get("PATH", "")
    try:
        spec = importlib.util.spec_from_file_location("odji_fw_offset_finder", finder)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        mod.collect_from_adb(adb.serial, out, None, False, False, None)
    except Exception as exc:  # noqa: BLE001 - the report is a courtesy, never block on it
        warn(f"Could not save the firmware report: {exc}")
    return out if out.is_file() else None


def check_device_compatibility(adb: Adb, skip_fw_check: bool, assume_yes: bool) -> dict[str, str]:
    info("Checking goggles model, firmware version, and partitions...")
    prod = adb.shell("getprop ro.product.device").stdout.strip()
    dji_ver = adb.shell("getprop ro.dji.build.version").stdout.strip()
    inc = adb.shell("getprop ro.build.version.incremental").stdout.strip()
    ap_md5 = adb.shell("md5sum /vendor/modem_firmware/sparrow2/ap.img 2>/dev/null || true").stdout.strip().split()
    lite_md5 = adb.shell("md5sum /vendor/modem_firmware/sparrow2/za530_lite/ap.img 2>/dev/null || true").stdout.strip().split()
    ew_md5 = adb.shell("md5sum /system/lib64/libew_gls.so 2>/dev/null || true").stdout.strip().split()
    ap_hash = ap_md5[0] if ap_md5 else ""
    lite_hash = lite_md5[0] if lite_md5 else ""
    ew_hash = ew_md5[0] if ew_md5 else ""
    # s2_rf_switch.sh always stages za530_lite/ on G3 so users paired to O4 Pro,
    # Avata 2, O3, or Neo still use the verified Analog RX modem image.
    eff_ap_hash = lite_hash or ap_hash

    vendor_mount = adb.shell("mount | grep ' /vendor ' || true").stdout.strip()
    vendor_avail_kb = adb.shell("df -k /vendor | tail -n 1").stdout.strip().split()

    print(f"    Device           : {prod}")
    print(f"    DJI Build        : {dji_ver} (incremental {inc})")
    if lite_hash and ap_hash and lite_hash != ap_hash:
        print(f"    Sparrow2 ap.img  : {lite_hash} (za530_lite; active aircraft={ap_hash[:12]}...)")
    else:
        print(f"    Sparrow2 ap.img  : {eff_ap_hash or 'unknown'}")
    print(f"    libew_gls.so     : {ew_hash or 'unknown'}")
    print(f"    /vendor Mount    : {vendor_mount}")

    is_n3 = prod == N3_DEVICE
    if prod != EXPECTED_DEVICE and not is_n3:
        raise SystemExit(
            f"ABORT: This installer supports DJI Goggles 3 ({EXPECTED_DEVICE}) and "
            f"Goggles N3 ({N3_DEVICE}); detected '{prod}'."
        )
    if "/dev/block/dm-" in vendor_mount or "/vendor" not in vendor_mount:
        raise SystemExit(f"ABORT: Unexpected /vendor mount (dm-verity?): {vendor_mount}")

    try:
        avail_kb = int(vendor_avail_kb[3])
        if avail_kb < 5120:
            raise SystemExit(f"ABORT: Insufficient free space on /vendor ({avail_kb} KB < 5 MB).")
    except (IndexError, ValueError):
        pass

    fw_exact = (
        dji_ver in VERIFIED_DJI_BUILDS
        and inc in VERIFIED_INCREMENTALS
        and (not eff_ap_hash or eff_ap_hash in VERIFIED_AP_IMG_MD5)
        and (not ew_hash or ew_hash in VERIFIED_EW_GLS_MD5)
    )
    n3_match = (
        is_n3
        and dji_ver in N3_DJI_BUILDS
        and inc in N3_INCREMENTALS
        and (not eff_ap_hash or eff_ap_hash == N3_AP_IMG_MD5)
        and (not ew_hash or ew_hash == N3_EW_GLS_MD5)
    )
    if fw_exact:
        ok(f"Verified DJI Goggles 3 firmware confirmed ({dji_ver} / {inc})!")
    elif n3_match:
        warn("Recognized DJI Goggles N3 firmware 01.00.0900 (10.00.59.41 / 29024) — UNTESTED.")
        print()
        print(c("33;1", "  WARNING: AnalG3N has NOT been tested on Goggles N3 (e3t_zv300) hardware."))
        print(c("33;1", "  The firmware is recognized, but installing is unproven and may cause"))
        print(c("33;1", "  problems. Recovering could require restoring your firmware backup"))
        print(c("33;1", "  (dump one first with tools/safe-restore/safe_restore.py) or a factory"))
        print(c("33;1", "  reset with DJI Assistant 2. Proceed only if you accept that risk."))
        print()
        if not skip_fw_check:
            if assume_yes:
                raise SystemExit("ABORT: Goggles N3 is untested (use --skip-fw-check to install anyway).")
            ans = input("  Install on untested Goggles N3 at your own risk? [y/N]: ").strip().lower()
            if ans not in ("y", "yes"):
                raise SystemExit("Safely cancelled — no changes were written to the goggles.")
    else:
        warn("Installed firmware differs from the verified 01.00.1600 (10.00.67.17 / 38460) build!")
        report = collect_fw_report(adb)
        print()
        print(c("33;1", "  Your goggles run firmware AnalG3N has not been verified on yet."))
        if report:
            print(c("33;1", f"  A firmware report was saved to: {report}"))
        else:
            print(c("33;1", "  Create a firmware report with:"))
            print(c("33;1", "    python3 tools/fw_offset_finder.py collect --bundle fw_bundle.tar.gz"))
        print(c("33;1", f"  Please send that file to {SUPPORT_CONTACT} so support for your firmware can be added."))
        print(c("33;1", "  (It holds no serial numbers, calibration data or DJI firmware files.)"))
        print(c("33;1", "  Or update the goggles to 01.00.1600 with DJI Assistant 2 and run the installer again."))
        print()
        if not skip_fw_check:
            if assume_yes:
                raise SystemExit("ABORT due to firmware mismatch (use --skip-fw-check to override).")
            ans = input("  Continue installation at your own risk anyway? [y/N]: ").strip().lower()
            if ans not in ("y", "yes"):
                raise SystemExit("Safely cancelled — no changes were written to the goggles.")

    return {"prod": prod, "dji_ver": dji_ver, "inc": inc}


def _su_can_write_vendor(adb: Adb) -> tuple[bool, str]:
    """su: remount rw and try to create+delete a flat probe file in /vendor root."""
    probe = adb.shell(
        "mount -o remount,rw /vendor && "
        "touch /vendor/.odji_rw_probe && rm -f /vendor/.odji_rw_probe",
        check=False,
    )
    return probe.returncode == 0, (probe.stdout + probe.stderr).strip()


def _load_rce():
    """Import the dji_services blackbox-RCE runner from tools/root/vendor_push.py.

    That runner (DUML 0x5d / 0x19 / 0x31) executes commands inside the
    u:r:dji_services:s0 domain, which — unlike su — is permitted to write
    vendor_file. Returns the rce_cmd callable, or None if it can't be loaded.
    """
    import importlib.util
    vp = ROOT.parent / "tools" / "root" / "vendor_push.py"
    if not vp.is_file():
        return None
    try:
        spec = importlib.util.spec_from_file_location("odji_vendor_push", vp)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return getattr(mod, "rce_cmd", None)
    except Exception:  # noqa: BLE001 - optional dependency; fall back to su path
        return None


def _dji_can_write_vendor(adb: Adb) -> tuple[bool, str]:
    """dji_services (via blackbox RCE): remount rw as su, then write+verify+rm a
    flat probe file in /vendor root from the dji_services domain."""
    if adb._rce is None:
        return False, "blackbox RCE runner unavailable (tools/root/vendor_push.py or duml transport missing)"
    adb.shell("mount -o remount,rw /vendor", check=False)
    rc, out, err = adb._rce("touch /vendor/.odji_rw_probe", serial=adb.serial, timeout=30)
    if rc != 0:
        return False, f"dji_services RCE not reachable ({err or out})"
    seen = adb.shell("[ -e /vendor/.odji_rw_probe ] && echo YES || echo NO", check=False).stdout.strip()
    adb._rce("rm -f /vendor/.odji_rw_probe", serial=adb.serial, timeout=30)
    return seen == "YES", "" if seen == "YES" else "dji_services could not create a file in /vendor root"


def vendor_write(adb: Adb, body: str, *, keep_ro: bool = True) -> None:
    """Run a /vendor write script in the domain that can actually write vendor_file.

    su owns `mount -o remount` but a neverallow blocks su from writing vendor_file;
    dji_services can write vendor_file but can't remount. So: su remounts rw, the
    file ops run in the domain the pre-flight selected (dji_services via RCE when
    su can't write), then su remounts ro. Verify the result afterwards with su
    (su CAN read vendor_file) — the RCE reply only carries a status byte.
    """
    adb.shell("mount -o remount,rw /vendor", check=False)
    try:
        if getattr(adb, "vendor_via_rce", False):
            oneline = " && ".join(
                ln.strip() for ln in body.strip().splitlines()
                if ln.strip() and ln.strip() != "set -e"
            )
            rc, out, err = adb._rce(oneline, serial=adb.serial, timeout=180)
            if rc != 0:
                raise RuntimeError(f"dji_services /vendor write failed (rc={rc}): {err}\n{out}")
        else:
            adb.shell("set -e\n" + body)
    finally:
        if keep_ro:
            adb.shell("sync; mount -o remount,ro /vendor 2>/dev/null || true", check=False)
        else:
            adb.shell("sync", check=False)


def check_vendor_writable(adb: Adb) -> None:
    """
    Pre-flight: ensure /vendor is writable, prompting interactively before
    applying the session-only SELinux Permissive bypass unless --selinux-bypass,
    --no-selinux-bypass, or --yes was specified.

    Order when SELinux is Enforcing:
      1. If su can already write (Permissive), use it directly.
      2. If SELinux bypass is allowed (via --selinux-bypass, --yes, or user
         confirming the interactive prompt): run built-in guarded busybox
         devmem flip (G3 v01.00.1600, zero external dependencies).
      3. Fallback: two-domain dji_services blackbox RCE (if available).
      4. Otherwise remount /vendor ro and abort cleanly with actionable instructions.
    """
    if not hasattr(adb, "_rce"):
        adb._rce = _load_rce()
    adb.vendor_via_rce = False

    info("Checking /vendor write permissions (SELinux pre-flight)...")

    # 1. Does su already have vendor_file write? (true when SELinux is Permissive.)
    su_ok, su_err = _su_can_write_vendor(adb)
    if su_ok:
        adb.shell("mount -o remount,ro /vendor 2>/dev/null || true", check=False)
        ok("/vendor write pre-flight passed (SELinux Permissive, su writes vendor_file).")
        return

    # 2. Enforcing: decide whether to run the session-only SELinux Permissive bypass.
    selinux_bypass = getattr(adb, "selinux_bypass", None)
    assume_yes = getattr(adb, "assume_yes", False)

    if selinux_bypass is False:
        warn("/vendor is blocked by SELinux Enforcing and --no-selinux-bypass was specified.")
    else:
        if selinux_bypass is None and not assume_yes:
            print()
            warn("/vendor is currently write-protected because SELinux is Enforcing.")
            print("    To install, repair, or uninstall AnalG3N on /vendor, the installer")
            print("    needs to apply a session-only SELinux Permissive bypass (built-in")
            print("    guarded devmem on Goggles 3 v01.00.1600).")
            print("    This is temporary in RAM and resets automatically on reboot.")
            print("    Tip: pass --selinux-bypass next time to skip this prompt.")
            print()
            ans = input("  Root with SELinux bypass now to unlock /vendor? [Y/n]: ").strip().lower()
            if ans not in ("", "y", "yes"):
                adb.shell("mount -o remount,ro /vendor 2>/dev/null || true", check=False)
                raise SystemExit(
                    "Cancelled: SELinux bypass declined (remounted /vendor back to ro).\n"
                    "  Re-run with --selinux-bypass when ready, or use session-only volatile mode:\n"
                    "    ../sdr/odji_analog_start.sh"
                )
            adb.selinux_bypass = True

        # Built-in guarded devmem SELinux flip (zero external dependencies on G3 v01.00.1600).
        if ensure_selinux_permissive_via_devmem(adb):
            su_ok, su_err = _su_can_write_vendor(adb)
            if su_ok:
                adb.shell("mount -o remount,ro /vendor 2>/dev/null || true", check=False)
                ok("/vendor write pre-flight passed (SELinux set Permissive via built-in devmem).")
                return

    # 3. Fallback: write via the dji_services domain (blackbox RCE).
    info("su still cannot write; trying the dji_services RCE write path as a fallback...")
    dji_ok, dji_err = _dji_can_write_vendor(adb)
    adb.shell("sync; mount -o remount,ro /vendor 2>/dev/null || true", check=False)
    if dji_ok:
        adb.vendor_via_rce = True
        ok("/vendor write pre-flight passed (two-domain: su remount + dji_services write).")
        return

    # Neither domain can write: restore ro and abort with clear guidance.
    ctx = adb.shell("id -Z 2>/dev/null || id", check=False).stdout.strip()
    extra_hint = (
        "  Note     : You passed --no-selinux-bypass. Re-run with --selinux-bypass\n"
        "             (or without --no-selinux-bypass) to unlock /vendor.\n\n"
        if selinux_bypass is False
        else ""
    )
    raise SystemExit(
        "ABORT: /vendor is not writable because SELinux is still Enforcing (remounted back to ro).\n"
        f"  Context  : {ctx}\n"
        f"  su write : denied ({su_err or 'neverallow on vendor_file'})\n"
        f"{extra_hint}"
        "  Reason   : Permanent /vendor writes require SELinux Permissive. The built-in\n"
        "             guarded devmem bypass targets DJI Goggles 3 firmware v01.00.1600.\n\n"
        "  Fix      : 1. Update goggles to firmware v01.00.1600 via DJI Assistant 2.\n"
        "             2. Re-run:  ./install.sh --selinux-bypass --reinstall\n\n"
        "  Alternative (no /vendor writes, session-only volatile Analog FPV):\n"
        "    ../sdr/odji_analog_start.sh"
    )


def is_valid_stock_gps(raw: bytes) -> bool:
    """Validate that raw bytes are an unpatched 64-bit ELF with the original libandroid_net.so slot."""
    return len(raw) >= 4096 and raw[:4] == b"\x7fELF" and OLD_NEEDED in raw and NEW_NEEDED not in raw


def find_existing_stock_backup(adb: Adb, tmp_pull: Path) -> tuple[bytes, str] | None:
    """Search local backups/ and on-device backup locations for a verified unpatched stock gps.default.so."""
    local_baks = sorted(BACKUPS_DIR.glob("*/gps.default.so.stock"), reverse=True)
    for p in local_baks:
        if "restore_tmp_" in str(p):
            continue
        try:
            raw = p.read_bytes()
            if is_valid_stock_gps(raw):
                return raw, f"Local backup ({p})"
        except OSError:
            continue

    for dev_bak in (
        "/data/local/tmp/odji_backup/gps.default.so.stock",
        "/vendor/odji/gps.default.so.stock",
        "/data/local/tmp/odji_v71_bak/gps.default.so.stock",
    ):
        if adb.shell(f"[ -f {dev_bak} ] && echo YES || echo NO", check=False).stdout.strip() == "YES":
            try:
                adb.pull(dev_bak, tmp_pull)
                raw = tmp_pull.read_bytes()
                if is_valid_stock_gps(raw):
                    return raw, f"On-device backup ({dev_bak})"
            except Exception:
                continue
    return None


def prepare_gps_hook(adb: Adb, backup_dir: Path, force_reinstall: bool = False) -> tuple[Path, Path, bool]:
    """
    Pull /vendor/lib64/gps.default.so, save verified stock backup, and produce
    the surgically patched copy (ONLY 18 bytes in .dynstr: libandroid_net.so -> /vendor/odji/b.so).
    Returns (stock_path, patched_path, already_patched).
    """
    info("Backing up /vendor/lib64/gps.default.so and validating ELF structure...")
    pulled = backup_dir / "gps.default.so.current"
    adb.pull("/vendor/lib64/gps.default.so", pulled)
    raw = pulled.read_bytes()

    if NEW_NEEDED in raw:
        ok("Existing OpenDJI boot hook detected in /vendor/lib64/gps.default.so (upgrade/repair mode)!")
        stock_path = backup_dir / "gps.default.so.stock"
        found = find_existing_stock_backup(adb, backup_dir / "gps.default.so.probe")
        (backup_dir / "gps.default.so.probe").unlink(missing_ok=True)
        if found:
            stock_bytes, bak_src = found
            stock_path.write_bytes(stock_bytes)
            ok(f"Verified stock backup found: {bak_src}")
        else:
            idx = raw.index(NEW_NEEDED)
            restored = bytearray(raw)
            restored[idx : idx + 18] = OLD_NEEDED
            stock_path.write_bytes(restored)
            ok(f"Stock backup reconstructed via bit-exact 18-byte inverse (offset 0x{idx:x}).")

        (backup_dir / "SHA256SUMS.txt").write_text(
            f"{file_sha256(stock_path)}  gps.default.so.stock\n"
            f"MD5: {file_md5(stock_path)}\n",
            encoding="utf-8",
        )
        s_raw = stock_path.read_bytes()
        s_idx = s_raw.index(OLD_NEEDED)
        rebuilt_patched = bytearray(s_raw)
        rebuilt_patched[s_idx : s_idx + 18] = NEW_NEEDED
        patched_path = backup_dir / "gps.default.so.patched"
        patched_path.write_bytes(rebuilt_patched)
        ok(f"Stock backup saved: {stock_path} (MD5={file_md5(stock_path)})")
        return stock_path, patched_path, True

    if OLD_NEEDED not in raw:
        if force_reinstall:
            found = find_existing_stock_backup(adb, backup_dir / "gps.default.so.probe")
            (backup_dir / "gps.default.so.probe").unlink(missing_ok=True)
            if found:
                raw, bak_src = found
                warn(f"Live /vendor/lib64/gps.default.so has unexpected format — repairing from {bak_src}!")
            else:
                raise SystemExit(
                    "ABORT: Expected unused DT_NEEDED slot 'libandroid_net.so' not found in "
                    "/vendor/lib64/gps.default.so and no valid stock backup is available!"
                )
        else:
            raise SystemExit(
                "ABORT: Expected unused DT_NEEDED slot 'libandroid_net.so' not found in "
                "/vendor/lib64/gps.default.so — aborting safely!"
            )

    stock_path = backup_dir / "gps.default.so.stock"
    stock_path.write_bytes(raw)
    (backup_dir / "SHA256SUMS.txt").write_text(
        f"{file_sha256(stock_path)}  gps.default.so.stock\n"
        f"MD5: {file_md5(stock_path)}\n",
        encoding="utf-8",
    )

    idx = raw.index(OLD_NEEDED)
    patched = bytearray(raw)
    patched[idx : idx + 18] = NEW_NEEDED
    assert len(patched) == len(raw)
    patched_path = backup_dir / "gps.default.so.patched"
    patched_path.write_bytes(patched)
    ok(f"Original stock backup saved: {stock_path} (MD5={file_md5(stock_path)})")
    ok(f"Surgical 18-byte patch built (offset 0x{idx:x}, identical size {len(patched)} B).")
    return stock_path, patched_path, False


def stop_existing_analog_safely(adb: Adb) -> None:
    """NEVER pkill s2_sdr_daemon mid-fieldfm: revert to digital first!"""
    running = adb.shell("pidof s2_sdr_daemon 2>/dev/null || true").stdout.strip()
    if not running:
        return
    info("Running s2_sdr_daemon detected — reverting cleanly to stock digital mode first...")
    adb.shell(
        "echo 'set-mode digital' >> /data/local/tmp/odji/analog.cmd 2>/dev/null || true; "
        "sleep 5.5; pkill -x s2_sdr_daemon 2>/dev/null || true; sleep 0.5",
        check=False,
        timeout=25,
    )
    ok("Previous s2_sdr_daemon stopped cleanly.")


def run_install(
    adb: Adb,
    hashes: dict[str, str],
    dry_run: bool,
    skip_fw_check: bool,
    assume_yes: bool,
    force_reinstall: bool = False,
) -> None:
    check_device_compatibility(adb, skip_fw_check, assume_yes)

    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    safe_ser = re.sub(r"[^A-Za-z0-9_-]", "_", adb.serial or "g3")
    backup_dir = BACKUPS_DIR / f"{safe_ser}_{ts}"
    backup_dir.mkdir(parents=True, exist_ok=True)

    stock_gps, patched_gps, already_patched = prepare_gps_hook(adb, backup_dir, force_reinstall=force_reinstall)

    if dry_run:
        mode_lbl = "REINSTALL DRY-RUN" if force_reinstall else "DRY-RUN"
        ok(f"{mode_lbl} complete — all checks passed, nothing written to /vendor!")
        return

    # Fail fast BEFORE touching runtime files or /vendor if SELinux blocks vendor_file writes
    check_vendor_writable(adb)

    stop_existing_analog_safely(adb)
    if force_reinstall:
        info("Reinstall/Repair mode: clearing stale runtime & crash-guard files...")
        adb.shell(
            "rm -f /data/local/tmp/odji/DISABLED /data/local/tmp/odji/state /data/local/tmp/odji/.boot_id "
            "/tmp/odji-rf-popup.txt /tmp/odji-rf-popup.tmp /tmp/odji-sdr-canvas.bin /tmp/odji-sdr-shm.bin",
            check=False,
        )

    # Stage under /data/dji (system_data_file): su can push here AND the
    # dji_services domain can read it (it cannot read /data/local/tmp shell_data_file),
    # so the same staging dir works whichever domain performs the /vendor write.
    stage = "/data/dji/odji_install_stage"
    prev = adb.shell("cat /vendor/odji/VERSION 2>/dev/null", check=False).stdout.strip()
    info(f"AnalG3N on the goggles now: {('v' + prev) if prev else 'none, or pre-versioned'}"
         f" -> installing v{VERSION}")
    info(f"Pushing AnalG3N v{VERSION} files to temporary staging folder on the goggles...")
    adb.shell(f"mkdir -p /data/dji; rm -rf {stage} && mkdir -p {stage}/mods {stage}/themes {stage}/bg /data/local/tmp/odji_backup")

    for rel in REQUIRED_PAYLOAD:
        push_payload_file(adb, PAYLOAD_DIR / rel, f"{stage}/{rel}")
    themes_src = PAYLOAD_DIR / "themes"
    if themes_src.is_dir():
        for entry in sorted(themes_src.iterdir()):
            adb.push(entry, f"{stage}/themes/{entry.name}")
    bg_src = PAYLOAD_DIR / "bg"
    if bg_src.is_dir():
        for entry in sorted(bg_src.iterdir()):
            if entry.is_file():
                adb.push(entry, f"{stage}/bg/{entry.name}")

    adb.push(stock_gps, f"{stage}/gps.default.so.stock")
    adb.push(stock_gps, "/data/local/tmp/odji_backup/gps.default.so.stock")
    adb.push(patched_gps, f"{stage}/gps.default.so.patched")
    ok("All files staged on the goggles.")

    # Phase 1: Install /vendor/odji/* (WITHOUT touching /vendor/lib64/gps.default.so yet!)
    info(f"Installing /vendor/odji/ (AnalG3N v{VERSION} low-latency stack + QoL mods + wallpapers + boot hook)...")
    # One command per line (no `\` continuations): vendor_write joins these with
    # ` && ` when the dji_services RCE performs the write. chcon is `|| true`
    # because files created by dji_services already inherit the vendor_file label.
    install_odji_cmd = f"""rm -rf /vendor/odji
mkdir -p /vendor/odji/mods /vendor/odji/themes /vendor/odji/bg
cp {stage}/s2_ap_hook_g3.bin /vendor/odji/
cp {stage}/s2_cp_hook_g3.bin /vendor/odji/
cp {stage}/s2_ap_hook.bin /vendor/odji/
cp {stage}/s2_sdr_daemon /vendor/odji/
cp {stage}/s2_usb3_ctl /vendor/odji/
cp {stage}/s2_tg_radio /vendor/odji/
cp {stage}/tg_radio_hook.bin /vendor/odji/
cp {stage}/die_probe /vendor/odji/
cp {stage}/b.so /vendor/odji/
cp {stage}/libodji_loader.so /vendor/odji/
cp {stage}/s2_rf_switch.sh /vendor/odji/
cp {stage}/odji_boot.sh /vendor/odji/
cp {stage}/uninstall.sh /vendor/odji/
cp {stage}/gps.default.so.stock /vendor/odji/
cp {stage}/mods/*.so /vendor/odji/mods/
sh -c "cp -r {stage}/themes/* /vendor/odji/themes/ 2>/dev/null || true"
sh -c "cp {stage}/bg/*.jpg /vendor/odji/bg/ 2>/dev/null || true"
sh -c "echo {VERSION} > /vendor/odji/VERSION"
chmod 755 /vendor/odji /vendor/odji/mods /vendor/odji/themes /vendor/odji/bg /vendor/odji/s2_sdr_daemon /vendor/odji/s2_usb3_ctl /vendor/odji/s2_tg_radio /vendor/odji/die_probe /vendor/odji/s2_rf_switch.sh /vendor/odji/odji_boot.sh /vendor/odji/uninstall.sh
chmod 644 /vendor/odji/*.bin /vendor/odji/b.so /vendor/odji/libodji_loader.so /vendor/odji/gps.default.so.stock /vendor/odji/mods/*.so /vendor/odji/VERSION
sh -c "chmod 644 /vendor/odji/bg/*.jpg 2>/dev/null || true"
sh -c "chcon -R u:object_r:vendor_file:s0 /vendor/odji || true\""""
    vendor_write(adb, install_odji_cmd, keep_ro=True)

    # Verify MD5 of every installed binary in /vendor/odji/
    info("Verifying MD5 checksums of all installed /vendor/odji files...")
    check_list = [r for r in REQUIRED_PAYLOAD if r != "test_dlopen_gps"]
    remote_md5_out = adb.shell(
        "md5sum " + " ".join(f"/vendor/odji/{r}" for r in check_list)
    ).stdout
    remote_hashes = {}
    for line in remote_md5_out.splitlines():
        parts = line.strip().split()
        if len(parts) >= 2:
            remote_hashes[parts[1]] = parts[0]
    for rel in check_list:
        got = remote_hashes.get(f"/vendor/odji/{rel}")
        want = hashes[rel]
        if got != want:
            raise RuntimeError(f"MD5 mismatch on /vendor/odji/{rel}: {got} != {want}")
    ok(f"All {len(check_list)} MD5 checksums on /vendor/odji/ match exactly!")

    # Phase 2: Live dlopen pre-flight test BEFORE touching /vendor/lib64/gps.default.so
    info("Running live pre-flight test (dlopen + HMI + /vendor/odji/b.so)...")
    adb.shell(f"chmod 755 {stage}/test_dlopen_gps")
    dl_res = adb.shell(f"{stage}/test_dlopen_gps {stage}/gps.default.so.patched")
    for line in dl_res.stdout.strip().splitlines():
        print(f"    {line}")
    if "libodji_boot.so loaded in process: YES" not in dl_res.stdout or "id=gps" not in dl_res.stdout:
        raise RuntimeError("Pre-flight dlopen test failed — /vendor/lib64/gps.default.so left untouched!")
    ok("Pre-flight dlopen test passed (HMI=gps, /vendor/odji/b.so loaded)!")

    # Phase 3: Atomically install patched /vendor/lib64/gps.default.so
    if (not already_patched) or force_reinstall:
        info("Installing/repairing surgical 18-byte boot hook in /vendor/lib64/gps.default.so...")
        want_gps_md5 = file_md5(patched_gps)
        # /vendor/lib64 is an existing dir, so a flat-file write there is permitted
        # for dji_services; vendor_write routes it through the selected domain.
        vendor_write(adb, f"""cp {stage}/gps.default.so.patched /vendor/lib64/gps.default.so.new
chmod 644 /vendor/lib64/gps.default.so.new
sh -c "chcon u:object_r:vendor_file:s0 /vendor/lib64/gps.default.so.new || true"
sync
mv -f /vendor/lib64/gps.default.so.new /vendor/lib64/gps.default.so""", keep_ro=False)
        got_gps_md5 = adb.shell("md5sum /vendor/lib64/gps.default.so").stdout.strip().split()[0]
        if got_gps_md5 != want_gps_md5:
            raise RuntimeError(f"MD5 mismatch on /vendor/lib64/gps.default.so: {got_gps_md5} != {want_gps_md5}")
        adb.shell(f"{stage}/test_dlopen_gps /vendor/lib64/gps.default.so")
        ro_res = adb.shell("mount -o remount,ro /vendor", check=False)
        if ro_res.returncode == 0:
            ok("/vendor remounted read-only (ro).")
        else:
            info("/vendor flushed via sync (dji_sys keeps the old inode mapped until reboot; mounts ro automatically on reboot).")
        ok(f"/vendor/lib64/gps.default.so installed & verified (MD5={got_gps_md5}).")
    else:
        ok("/vendor/lib64/gps.default.so already had the OpenDJI hook active — kept unchanged.")

    adb.shell(f"rm -rf {stage}")

    # Phase 4: Launch modded UI + daemon live right now (in native dji_services domain)
    info("Starting Analog FPV stack live (in native dji_services context)...")
    adb.shell(
        "rm -f /data/local/tmp/odji/DISABLED /data/local/tmp/odji/state /data/local/tmp/odji/boot.log "
        "/data/local/tmp/odji/loader.log /data/local/tmp/odji/switch-aircraft.log; "
        "for f in /data/local/tmp/odji/bg/*.jpg; do "
        "  [ -f \"$f\" ] || continue; "
        "  case \"$(basename \"$f\")\" in "
        "    analg3n_*) ;; "
        "    *_topo.jpg|*_topo_clean.jpg|*_obsidian.jpg|*_radar.jpg|*_night_grid.jpg|*_carbon.jpg|*_horizon.jpg) rm -f \"$f\" ;; "
        "  esac; "
        "done; "
        "touch /data/local/tmp/odji/MANUAL_UI_STOP; pkill -x dji_glasses 2>/dev/null || true; "
        "sleep 0.5; setprop dji.glasses_service 1; sleep 2.5; "
        "rm -f /data/local/tmp/odji/MANUAL_UI_STOP; "
        "(runcon u:r:dji_services:s0 /system/bin/sh /vendor/odji/odji_boot.sh >/dev/null 2>&1 </dev/null &)",
        check=False,
        timeout=25,
    )
    time.sleep(6.5)

    loader_log = adb.shell("cat /data/local/tmp/odji/loader.log 2>/dev/null || true", check=False).stdout
    sa_log = adb.shell("cat /data/local/tmp/odji/switch-aircraft.log 2>/dev/null || true", check=False).stdout
    procs = adb.shell("ps -AZ | grep -E 's2_sdr_daemon|dji_glasses' | grep -v grep || true", check=False).stdout
    frames = adb.shell("cat /data/local/tmp/odji/frames 2>/dev/null || true", check=False).stdout.strip()

    print()
    m_loaded = re.search(r"mods loaded:\s*(\d+)", loader_log)
    n_loaded = int(m_loaded.group(1)) if m_loaded else 0
    if n_loaded >= 8 and "Analog FPV' hook ACTIVE" in sa_log and "s2_sdr_daemon" in procs:
        ok(f"Live verification PASSED! All {n_loaded} UI/QoL mods + s2_sdr_daemon are active.")
        if frames:
            ok(f"Display render health: {frames}")
    else:
        warn("Live UI restart could not be fully verified from this shell —")
        warn("power-cycle the goggles once and the boot hook will activate automatically.")

    print()
    print(c("32;1", "=" * 68))
    print(c("32;1", f"  DONE! AnalG3N (v{VERSION}, based on OpenDJI) is installed!"))
    print(c("32;1", "  Check it on the goggles: AnalG3N menu > SYSTEM & LOGS > VERSION"))
    print(c("32;1", "=" * 68))
    print("  In-goggles usage (no PC required):")
    print("    1. Power on normally (boots 100% into stock DJI O4 with QoL active)")
    print("    2. Hold 5D Stick UP (~0.6 s) to open the AnalG3N Cascade Menu")
    print("       (Analog FPV + DVR, Audio Volume & Sound Packs, Night Tint,")
    print("        OLED Wallpapers, 15 s O4 Cam Cal Auto-Hide, Safe Log Cleaner)")
    print("    3. Or open Status -> Switch Aircraft -> 'Analog FPV'")
    print("    4. Return to DJI O4: select any DJI aircraft or reboot the goggles")
    print()
    print(f"  Stock backup saved to : {backup_dir}")
    print("  Kill switch           : adb shell 'touch /data/local/tmp/odji/DISABLED'")
    print("  Uninstall / Recovery  : run uninstall.sh (or Uninstall_Analog_FPV.command)")
    print()


def run_restore_backup(adb: Adb, explicit_path: str | None, dry_run: bool, assume_yes: bool) -> None:
    """
    Emergency stock restore independent of /vendor/odji/uninstall.sh!
    Checks 4 recovery sources in priority order:
      1. User-specified backup file (--restore-backup PATH) or local backups/*/gps.default.so.stock
      2. On-device /data/local/tmp/odji_backup/gps.default.so.stock
      3. On-device /vendor/odji/gps.default.so.stock or /data/local/tmp/odji_v71_bak/gps.default.so.stock
      4. Bit-exact 18-byte inverse reconstruction directly from /vendor/lib64/gps.default.so
    Always validates restored ELF via live dlopen() + HMI check BEFORE replacing /vendor/lib64/gps.default.so!
    """
    info("Starting emergency stock restore for /vendor/lib64/gps.default.so...")
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    tmp_dir = BACKUPS_DIR / f"restore_tmp_{ts}"
    tmp_dir.mkdir(parents=True, exist_ok=True)
    candidate = tmp_dir / "gps.default.so.stock"
    source_desc = ""

    try:
        if explicit_path:
            p = Path(explicit_path)
            if not p.is_file():
                raise SystemExit(f"ERROR: Specified backup file not found: {p}")
            raw_exp = p.read_bytes()
            if not is_valid_stock_gps(raw_exp):
                raise SystemExit(f"ERROR: Specified file is not a valid stock gps.default.so: {p}")
            candidate.write_bytes(raw_exp)
            source_desc = f"Manual backup ({p})"
        else:
            local_baks = [
                p for p in sorted(BACKUPS_DIR.glob("*/gps.default.so.stock"), reverse=True)
                if "restore_tmp_" not in str(p) and is_valid_stock_gps(p.read_bytes())
            ]
            if local_baks:
                if len(local_baks) > 1 and not assume_yes:
                    print("\n  Found local backups:")
                    for idx, p in enumerate(local_baks[:8], 1):
                        print(f"    [{idx}] {p.parent.name}/gps.default.so.stock (MD5={file_md5(p)})")
                    sel = input("  Choose backup number [1]: ").strip()
                    pick = int(sel) - 1 if sel.isdigit() and 1 <= int(sel) <= len(local_baks[:8]) else 0
                    chosen = local_baks[pick]
                else:
                    chosen = local_baks[0]
                candidate.write_bytes(chosen.read_bytes())
                source_desc = f"Local backup ({chosen})"
            else:
                found = find_existing_stock_backup(adb, tmp_dir / "gps.default.so.probe")
                if found:
                    raw_dev, source_desc = found
                    candidate.write_bytes(raw_dev)

            if not source_desc:
                cur = tmp_dir / "gps.default.so.live"
                adb.pull("/vendor/lib64/gps.default.so", cur)
                raw = cur.read_bytes()
                if is_valid_stock_gps(raw):
                    candidate.write_bytes(raw)
                    source_desc = "Already original stock on device"
                elif raw[:4] == b"\x7fELF" and NEW_NEEDED in raw:
                    idx = raw.index(NEW_NEEDED)
                    inv = bytearray(raw)
                    inv[idx : idx + 18] = OLD_NEEDED
                    candidate.write_bytes(inv)
                    source_desc = f"Bit-exact 18-byte inverse reconstruction (offset 0x{idx:x})"
                else:
                    raise SystemExit("ERROR: Could not find or reconstruct a valid stock gps.default.so!")

        raw_cand = candidate.read_bytes()
        if not is_valid_stock_gps(raw_cand):
            raise SystemExit(f"ERROR: Restored candidate is invalid or still patched ({source_desc})!")

        cand_md5 = file_md5(candidate)
        ok(f"Recovery source : {source_desc}")
        ok(f"Stock gps.default.so validated ({len(raw_cand)} B, MD5={cand_md5}).")

        if dry_run:
            ok("RESTORE DRY-RUN passed — nothing written to /vendor!")
            return

        check_vendor_writable(adb)
        stop_existing_analog_safely(adb)

        # Stage under /data/dji so the dji_services domain can read the stock ELF
        # when it performs the /vendor write (it can't read /data/local/tmp).
        stage = "/data/dji/odji_restore_stage"
        adb.shell(f"mkdir -p /data/dji; rm -rf {stage} && mkdir -p {stage}")
        adb.push(candidate, f"{stage}/gps.default.so.stock")
        adb.push(PAYLOAD_DIR / "test_dlopen_gps", f"{stage}/test_dlopen_gps")
        adb.shell(f"chmod 755 {stage}/test_dlopen_gps")

        info("Verifying restored gps.default.so via live dlopen()...")
        dl_r = adb.shell(f"{stage}/test_dlopen_gps {stage}/gps.default.so.stock", check=False)
        for line in dl_r.stdout.strip().splitlines():
            print(f"    {line}")
        if "id=gps" not in dl_r.stdout or "libodji_boot.so loaded in process: NO" not in dl_r.stdout:
            adb.shell(f"rm -rf {stage}", check=False)
            raise RuntimeError("Pre-flight check on stock gps.default.so failed — aborting safely!")
        ok("Stock ELF check passed (HMI=gps, no boot hook)!")

        info("Restoring stock /vendor/lib64/gps.default.so and removing /vendor/odji...")
        vendor_write(adb, f"""cp {stage}/gps.default.so.stock /vendor/lib64/gps.default.so.restore
chmod 644 /vendor/lib64/gps.default.so.restore
sh -c "chcon u:object_r:vendor_file:s0 /vendor/lib64/gps.default.so.restore || true"
sync
mv -f /vendor/lib64/gps.default.so.restore /vendor/lib64/gps.default.so
rm -rf /vendor/odji /vendor/lib64/libodji_boot.so""", keep_ro=False)
        got_md5 = adb.shell("md5sum /vendor/lib64/gps.default.so").stdout.strip().split()[0]
        if got_md5 != cand_md5:
            raise RuntimeError(f"MD5 mismatch after restore: {got_md5} != {cand_md5}")

        ro_res = adb.shell("mount -o remount,ro /vendor", check=False)
        if ro_res.returncode == 0:
            ok("/vendor remounted read-only (ro).")
        else:
            info("/vendor flushed via sync (will mount ro automatically on reboot).")

        adb.shell(
            f"rm -rf {stage}; rm -f /tmp/odji-sdr-canvas.bin /tmp/odji-sdr-shm.bin /tmp/odji-rf-popup.txt; "
            "touch /data/local/tmp/odji/MANUAL_UI_STOP 2>/dev/null || true; "
            "pkill -x dji_glasses 2>/dev/null || true; sleep 0.5; setprop dji.glasses_service 1",
            check=False,
        )
        ok(f"Emergency restore SUCCEEDED! (/vendor/lib64/gps.default.so MD5={got_md5}, stock UI restored)")
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


def run_uninstall(adb: Adb, dry_run: bool, assume_yes: bool) -> None:
    info("Starting full uninstall (restoring 100% factory stock /vendor)...")
    if dry_run:
        run_restore_backup(adb, None, dry_run=True, assume_yes=assume_yes)
        return
    check_vendor_writable(adb)
    has_uninst = adb.shell("[ -x /vendor/odji/uninstall.sh ] && echo YES || echo NO", check=False).stdout.strip()
    if has_uninst == "YES":
        r = adb.shell("/system/bin/sh /vendor/odji/uninstall.sh", check=False, timeout=30)
        print(r.stdout)
        if r.returncode == 0:
            ok("Uninstall complete — /vendor is back to 100% factory stock!")
            return
        warn("On-device uninstall.sh failed — falling back automatically to 4-tier emergency backup restore!")
    run_restore_backup(adb, None, dry_run=False, assume_yes=assume_yes)


def _try_software_reboot(adb: Adb) -> bool:
    """Attempt a software reboot through several paths; return True only if the
    device actually drops off ADB (i.e. the reboot was NOT blocked by SELinux)."""
    for cmd in ("reboot", "svc power reboot", "setprop sys.powerctl reboot"):
        adb.shell(cmd, check=False, timeout=10)
        time.sleep(3)
        alive = adb.shell("echo alive", check=False, timeout=5)
        if alive.returncode != 0 or "alive" not in alive.stdout:
            return True
    return False


def run_recover(adb: Adb) -> None:
    """Recover goggles stuck in 'acm,adb' USB mode with no OTG/DUML interfaces.

    Root cause (see logs): the DUML ADB-enable sets sys.usb.config=acm,adb, which
    drops the DJI OTG/bulk/DUML interfaces — so the dji_services RCE pipe (MI4)
    disappears AND the goggles' own OTG / Wired Connection menu entry is gone,
    which in turn blocks the /vendor write path and leaves the user unable to flip
    USB modes from the UI. On Android 9 Enforcing, u:r:su:s0 cannot set sys.powerctl
    (reboot) or sys.usb.config, so the only reliable reset is a PHYSICAL power cycle.
    This makes that power cycle land on a clean 100% stock boot and tells the user
    exactly what to do. Needs only adb (no DUML/MI4), so it works in the stuck state.
    """
    info("OpenDJI recovery: returning the goggles to a clean stock state...")

    # 1. Kill switch: next boot stays 100% stock (the hook loads, reads the flag, exits).
    adb.shell("mkdir -p /data/local/tmp/odji && touch /data/local/tmp/odji/DISABLED", check=False)
    ok("Kill switch set (/data/local/tmp/odji/DISABLED) — OpenDJI stays bypassed on next boot.")

    # 2. Revert RF to stock digital, then stop any modded/duplicate dji_glasses and
    #    bring a single stock UI back up via init.
    stop_existing_analog_safely(adb)
    info("Stopping any modded/duplicate dji_glasses and restoring the stock UI...")
    adb.shell(
        "touch /data/local/tmp/odji/MANUAL_UI_STOP 2>/dev/null || true; "
        "setprop dji.glasses_service 0; sleep 1; "
        "pkill -x dji_glasses 2>/dev/null || true; sleep 1; "
        "rm -f /data/local/tmp/odji/MANUAL_UI_STOP; "
        "setprop dji.glasses_service 1",
        check=False, timeout=25,
    )
    ok("Stock UI service restarted (single instance).")

    # 3. Try to restore the stock USB gadget config directly (usually SELinux-blocked).
    STOCK_USB = "rndis,mass_storage,bulk,acm"  # DJI OTG/DUML interface set
    before = adb.shell("getprop sys.usb.config", check=False).stdout.strip()
    info(f"USB gadget config is '{before or '?'}'; trying to restore '{STOCK_USB}'...")
    adb.shell(f"setprop sys.usb.config {STOCK_USB}", check=False)
    time.sleep(2)
    after = adb.shell("getprop sys.usb.config", check=False).stdout.strip()
    if after == STOCK_USB:
        ok(f"USB gadget config restored to stock ({after}) — OTG/DUML interfaces should be back!")
        info("Reconnect USB-C, then verify with: python3 tools/root/vendor_push.py --probe")
        return

    # 4. Try a software reboot (works only if the firmware lets su set sys.powerctl).
    info("USB reconfig blocked by SELinux (expected); attempting a software reboot...")
    if _try_software_reboot(adb):
        ok("Reboot accepted — the goggles are restarting into stock USB/OTG mode.")
        return

    # 5. All software paths blocked: a physical power cycle is the only reset.
    warn("Software reboot AND USB reconfig are both blocked by SELinux Enforcing (u:r:su:s0).")
    print()
    print(c("33;1", "  ACTION REQUIRED — physically power-cycle the goggles:"))
    print("    1. Press the power button once, then press & hold until they power OFF")
    print("       (or unplug power). Wait ~3 seconds.")
    print("    2. Power them back on.")
    print()
    print("  Why a power cycle: the DUML ADB-enable left USB in 'acm,adb' mode, which")
    print("  removed the DJI OTG/DUML interfaces. SELinux blocks su from setting")
    print("  sys.powerctl / sys.usb.config, so only a power cycle resets the USB gadget.")
    print("  The kill switch is set, so the goggles boot 100% stock and the OTG / Wired")
    print("  Connection menu entry returns.")
    print()
    print("  After the power cycle, reconnect USB-C and verify the RCE pipe is back:")
    print("    python3 tools/root/vendor_push.py --probe        (expect: blackbox RCE alive)")
    print("  then re-run the installer with --uninstall or --reinstall.")


def run_recovery_menu(adb: Adb, hashes: dict[str, str], dry_run: bool, skip_fw_check: bool, assume_yes: bool) -> None:
    print(c("36;1", "  Maintenance & Recovery Menu:"))
    print("    [1] Uninstall        — Remove completely & restore 100% stock /vendor")
    print(f"    [2] Reinstall/Repair - Cleanly reinstall v{VERSION} (repairs files, SELinux, crash guard)")
    print("    [3] Backup Restore   — Emergency stock restore from backup (or 18-byte inverse)")
    print("    [4] Show Status      — Read-only device, firmware & RF status check")
    print("    [5] Recover          — Unstick USB/OTG mode & restore stock (power-cycle guide)")
    print("    [0] Cancel")
    print()
    choice = input("  Select [1/2/3/4/5/0]: ").strip()
    print()
    if choice == "1":
        run_uninstall(adb, dry_run, assume_yes)
    elif choice == "2":
        run_install(adb, hashes, dry_run, skip_fw_check, assume_yes, force_reinstall=True)
    elif choice == "3":
        run_restore_backup(adb, None, dry_run, assume_yes)
    elif choice == "4":
        run_status(adb)
    elif choice == "5":
        run_recover(adb)
    else:
        info("Cancelled — no changes were made.")


def run_status(adb: Adb) -> None:
    info("Current DJI Goggles 3 status:")
    print(adb.shell(
        "echo \"Device  : $(getprop ro.product.device)\"; "
        "echo \"Firmware: $(getprop ro.dji.build.version) (inc $(getprop ro.build.version.incremental))\"; "
        "echo \"AnalG3N : $(cat /vendor/odji/VERSION 2>/dev/null || echo 'not installed, or pre-versioned')\"; "
        "echo \"SDR     : $(grep ^version= /data/local/tmp/odji/analog.status 2>/dev/null || echo 'version= not reported (daemon not running or older)')\"; "
        "echo \"RF-State: $(/vendor/odji/s2_rf_switch.sh status 2>/dev/null || echo 'not installed')\"; "
        "echo \"/vendor : $(mount | grep ' /vendor ')\"; "
        "echo \"Hook    : $(ls -la /vendor/odji/b.so 2>/dev/null || echo 'not installed')\"; "
        "echo \"Procs   :\"; ps -AZ | grep -E 's2_sdr_daemon|dji_glasses' | grep -v grep || true; "
        "echo \"Frames  : $(cat /data/local/tmp/odji/frames 2>/dev/null || echo '-')\"",
        check=False,
    ).stdout)


def main() -> int:
    ap = argparse.ArgumentParser(description=f"AnalG3N Permanent Analog FPV & QoL Installer (v{VERSION})")
    ap.add_argument("--dry-run", action="store_true", help="Verify device & create backup only, write nothing to /vendor")
    ap.add_argument("--uninstall", action="store_true", help="Remove /vendor/odji and restore stock /vendor")
    ap.add_argument("--reinstall", action="store_true", help=f"Cleanly reinstall / repair v{VERSION} (files, SELinux, crash guard)")
    ap.add_argument("--restore-backup", nargs="?", const="", default=None, metavar="PATH",
                    help="Emergency restore of stock gps.default.so from backup (or 18-byte inverse)")
    ap.add_argument("--menu", action="store_true", help="Interactive menu (Uninstall / Reinstall / Backup Restore / Status / Recover)")
    ap.add_argument("--status", action="store_true", help="Show current installation and RF status")
    ap.add_argument("--recover", action="store_true",
                    help="Unstick goggles left in acm,adb USB mode (no OTG/DUML): set kill switch, "
                         "stop modded UI, restore stock USB/reboot, else guide a physical power cycle")
    ap.add_argument("--yes", action="store_true", help="Non-interactive mode (no prompts)")
    ap.add_argument(
        "--selinux-bypass",
        dest="selinux_bypass",
        action="store_const",
        const=True,
        default=None,
        help="Apply session-only SELinux Permissive bypass automatically (without prompting)",
    )
    ap.add_argument(
        "--no-selinux-bypass",
        dest="selinux_bypass",
        action="store_const",
        const=False,
        help="Skip SELinux Permissive bypass (abort if /vendor is blocked by SELinux Enforcing)",
    )
    ap.add_argument("--skip-fw-check", action="store_true", help="Skip firmware version guard (at your own risk)")
    ap.add_argument("--serial", default=None, help="Target a specific ADB serial number")
    ap.add_argument("--selftest", action="store_true", help="Offline selftest (DUML CRC + payload integrity, no goggles needed)")
    args = ap.parse_args()

    banner()
    duml_selftest()
    hashes = verify_local_payload()

    if args.selftest:
        ok("DUML CRC vector & payload selftest passed!")
        return 0

    adb_bin = ensure_host_dependencies(assume_yes=args.yes)

    adb = wait_for_goggles_adb_root(adb_bin, args.serial, args.skip_fw_check, args.yes)
    adb.selinux_bypass = args.selinux_bypass
    adb.assume_yes = args.yes

    if args.status:
        run_status(adb)
        return 0
    if args.recover:
        run_recover(adb)
        return 0
    if args.menu:
        run_recovery_menu(adb, hashes, args.dry_run, args.skip_fw_check, args.yes)
        return 0
    if args.restore_backup is not None:
        run_restore_backup(adb, args.restore_backup or None, args.dry_run, args.yes)
        return 0
    if args.uninstall:
        run_uninstall(adb, args.dry_run, args.yes)
        return 0
    if args.reinstall:
        run_install(adb, hashes, args.dry_run, args.skip_fw_check, args.yes, force_reinstall=True)
        return 0

    run_install(adb, hashes, args.dry_run, args.skip_fw_check, args.yes, force_reinstall=False)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\nCancelled.")
        sys.exit(130)
    except Exception as exc:
        fail(str(exc))
        sys.exit(1)
