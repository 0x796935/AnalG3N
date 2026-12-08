#!/usr/bin/env python3
"""
OpenDJI — One-Click Permanent Analog FPV Installer (v8.0)
for DJI Goggles 3 (e3t_zv902, Firmware 01.00.1600 / 10.00.67.17).

Features:
  1. Waits automatically for USB-C / OTG connection (DUML 2ca3:0020 or ADB).
  2. Reads live firmware version via read-only DUML before rooting and checks
     compatibility (01.00.1600); warns safely if a DJI Assistant 2 update is needed.
  3. Automatically enables session ADB Root Shell (DUML 0x1b / 07 / 60..6f)
     and waits for ADB root re-enumeration.
  4. Upgrades or freshly installs the complete permanent /vendor/odji v8.0
     Analog FPV stack (zero /system writes, zero proprietary DJI blobs shipped):
       - Full local + on-device backup of stock /vendor/lib64/gps.default.so
       - Surgical 18-byte DT_NEEDED patch (libandroid_net.so -> /vendor/odji/b.so)
       - Live dlopen() + HMI pre-flight verification BEFORE touching gps.default.so
       - Full MD5 + SELinux (u:object_r:vendor_file:s0) verification
       - Native dji_services live launch + black-screen self-healing watchdog
  5. Built-in --uninstall mode restores 100% factory stock /vendor.

License: MIT (OpenDJI). Strictly RX-only. Own hardware only.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import platform
import re
import shutil
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PAYLOAD_DIR = ROOT / "payload"
BACKUPS_DIR = ROOT / "backups"
TOOLS_DIR = ROOT / "tools" if (ROOT / "tools" / "duml").is_dir() else (ROOT.parent / "tools" / "duml")

# Verified Goggles 3 (e3t_zv902) target signature
EXPECTED_DEVICE = "e3t_zv902"
VERIFIED_DJI_BUILDS = {"10.00.67.17"}       # 01.00.1600 (live-verified)
VERIFIED_INCREMENTALS = {"38460", "32055"}  # 01.00.1600 / 01.00.1400
VERIFIED_AP_IMG_MD5 = "249906dccd4c0ed89625fafa3d93d1a0"
VERIFIED_EW_GLS_MD5 = "6f9dbbb92ca4dc56c1e877283b8c3190"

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
    print(f"{c('31;1', '[FEHLER]')} {msg}", file=sys.stderr, flush=True)


def banner() -> None:
    print(c("36;1", "=" * 68))
    print(c("36;1", "   OpenDJI — DJI Goggles 3 Permanent Analog FPV Installer (v8.0)"))
    print(c("36;1", "   Sparrow2 Internal 5.8 GHz SDR | 37-45 FPS | 100% RX-Only"))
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
        candidates.insert(0, ROOT / "platform-tools/adb.exe")
    for p in candidates:
        if p.is_file():
            return str(p)
    return None


def get_usb_backend():
    """Return a PyUSB libusb1 backend, auto-discovering Homebrew libusb on macOS."""
    try:
        import usb.backend.libusb1 as libusb1
    except ImportError:
        return None
    be = libusb1.get_backend()
    if be is not None:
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
                return be
    return None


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
            if (itf.bInterfaceClass, itf.bInterfaceSubClass, itf.bInterfaceProtocol) == IFACE_TRIPLE:
                eps = {ep.bEndpointAddress for ep in itf}
                if EP_OUT in eps and EP_IN in eps:
                    return dev, itf, "ok"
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
        # Help UsbTransport on macOS find Homebrew libusb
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

    info(f"Aktiviere ADB-Root-Shell über DUML (USB {dev.idVendor:04x}:{dev.idProduct:04x})...")
    try:
        if platform.system() == "Linux":
            try:
                if dev.is_kernel_driver_active(itf.bInterfaceNumber):
                    dev.detach_kernel_driver(itf.bInterfaceNumber)
            except Exception:
                pass
        usb.util.claim_interface(dev, itf.bInterfaceNumber)
    except Exception as exc:
        fail(f"Konnte DUML-USB-Interface nicht öffnen: {exc}")
        if platform.system() == "Darwin":
            warn("Tipp macOS: Stelle sicher, dass DJI Assistant 2 geschlossen ist.")
        elif platform.system() == "Linux":
            warn("Tipp Linux: Führe das Skript mit sudo oder udev-Regel für 2ca3:0020 aus.")
        elif platform.system() == "Windows":
            warn("Tipp Windows: Falls nötig mit Zadig libusb-win32 / WinUSB für MI_04 installieren.")
        return False

    disconnected = False
    try:
        for n, cid in enumerate(range(0x60, 0x70)):
            pkt = duml_frame(ADB_TARGET, ADB_CMD_SET, cid, b"\x01", ACK_REQ, 0x2711 + n)
            try:
                dev.write(EP_OUT, pkt, timeout=1000)
                print(f"    -> DUML 07/{cid:02x} gesendet", flush=True)
            except Exception as exc:
                ok(f"USB-Reconnect nach cmd_id 0x{cid:02x} erkannt ({type(exc).__name__}) -> ADB Root aktiviert!")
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
        warn("DUML-Scan beendet ohne sofortigen USB-Reconnect — prüfe trotzdem auf ADB...")
    return True


# ---- ADB wrapper ----

class Adb:
    def __init__(self, adb_bin: str, serial: str | None = None):
        self.adb_bin = adb_bin
        self.serial = serial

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
            raise RuntimeError(f"adb shell fehlgeschlagen (rc={r.returncode}): {cmd}\n{r.stdout}{r.stderr}")
        return r

    def push(self, src: Path, dst: str, timeout: int = 60) -> None:
        r = subprocess.run(self._base() + ["push", str(src), dst], capture_output=True, text=True, timeout=timeout)
        if r.returncode != 0:
            raise RuntimeError(f"adb push fehlgeschlagen ({src} -> {dst}):\n{r.stdout}{r.stderr}")

    def pull(self, src: str, dst: Path, timeout: int = 60) -> None:
        dst.parent.mkdir(parents=True, exist_ok=True)
        r = subprocess.run(self._base() + ["pull", src, str(dst)], capture_output=True, text=True, timeout=timeout)
        if r.returncode != 0:
            raise RuntimeError(f"adb pull fehlgeschlagen ({src} -> {dst}):\n{r.stdout}{r.stderr}")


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

def wait_for_goggles_adb_root(adb_bin: str, serial: str | None, skip_fw_check: bool, assume_yes: bool) -> Adb:
    adb = Adb(adb_bin, serial)
    info("Warte auf DJI Goggles 3 per USB-C / OTG-Verbindung (ADB oder normaler DJI-Modus)...")
    print("    -> Schalte die Brille ein und verbinde sie mit einem USB-C-Datenkabel.", flush=True)
    print("    -> Abbrechen mit Strg+C.\n", flush=True)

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
                ok(f"ADB Root-Shell verbunden! (Serial: {target_serial}, uid=0)")
                return adb
            elif r.returncode == 0:
                warn(f"ADB gefunden ({target_serial}), aber noch ohne Root ({r.stdout.strip()}). Versuche adb root...")
                subprocess.run([adb_bin, "-s", target_serial, "root"], capture_output=True, timeout=10)
                time.sleep(2)
                continue

        # 2. Check if Goggles 3 is connected in normal USB/OTG DUML mode (2ca3:0020)
        dev, itf, st = find_duml_usb_device()
        if st == "ok" and dev is not None and itf is not None:
            print("\r" + " " * 70 + "\r", end="", flush=True)
            ok("DJI Goggles im USB-OTG / DUML-Modus erkannt (2ca3:0020)!")

            # Pre-root read-only firmware check via DUML
            info("Lese Modell & Firmware-Stand über DUML (read-only)...")
            duml_dev, duml_fw = query_duml_firmware_version()
            if duml_dev or duml_fw:
                info(f"DUML-Identifikation: Gerät={duml_dev or 'unbekannt'}, Firmware={duml_fw or 'unbekannt'}")
                if duml_fw and duml_fw not in ("01.00.1600", "01.00.1400") and not skip_fw_check:
                    warn(f"Erkannte Firmware '{duml_fw}' weicht von der verifizierten Firmware '01.00.1600' ab!")
                    print()
                    print(c("33;1", "  EMPFEHLUNG: Bitte aktualisiere die DJI Goggles 3 zuerst über"))
                    print(c("33;1", "  'DJI Assistant 2 (Consumer Drones Series)' auf Firmware 01.00.1600."))
                    print(c("33;1", "  (Dieser Installer liefert aus Sicherheits- und Lizenzgründen keine"))
                    print(c("33;1", "   proprietären DJI-Firmware-Images mit.)"))
                    print()
                    if not assume_yes:
                        ans = input("  Trotzdem ADB-Root prüfen / fortfahren? [j/N]: ").strip().lower()
                        if ans not in ("j", "ja", "y", "yes"):
                            raise SystemExit("Abgebrochen — bitte zuerst Firmware 01.00.1600 über DJI Assistant 2 installieren.")
            # Re-open device after DUML query closed it
            dev, itf, st = find_duml_usb_device()
            if st == "ok" and dev is not None and itf is not None:
                enable_adb_root_via_duml(dev, itf)
                info("Warte bis zu 30 s auf ADB-Root-Verbindung nach USB-Reconnect...")
                for w in range(30):
                    time.sleep(1)
                    devs = adb.devices()
                    if devs:
                        adb.serial = serial if (serial and serial in devs) else devs[0]
                        r = adb.shell("id", check=False, timeout=10)
                        if r.returncode == 0 and "uid=0" in r.stdout:
                            ok(f"ADB Root-Shell aktiv! (Serial: {adb.serial}, {r.stdout.strip()})")
                            return adb
                warn("ADB noch nicht erschienen — warte weiter auf USB/OTG...")
        elif st in ("pyusb_missing", "libusb_missing") and not warned_usb_deps:
            print("\r" + " " * 70 + "\r", end="", flush=True)
            if st == "pyusb_missing":
                warn("Python-Paket 'pyusb' nicht gefunden (nur nötig, wenn ADB noch nicht aktiv ist).")
                warn("Installation: pip3 install pyusb")
            else:
                warn("'libusb' nicht gefunden (nur nötig, wenn ADB noch nicht aktiv ist).")
                if platform.system() == "Darwin":
                    warn("macOS-Fix: brew install libusb")
            warned_usb_deps = True

        print(f"\r  [{spinner[tick % 4]}] Warte auf DJI Goggles 3 (USB-C / OTG oder ADB)... ", end="", flush=True)
        tick += 1
        time.sleep(0.8)


# ---- Payload & Device Verification ----

REQUIRED_PAYLOAD = [
    "s2_ap_hook_g3.bin",
    "s2_ap_hook.bin",
    "s2_sdr_daemon",
    "s2_usb3_ctl",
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
]


def verify_local_payload() -> dict[str, str]:
    info("Prüfe lokales v8.0 Installer-Paket...")
    hashes: dict[str, str] = {}
    for rel in REQUIRED_PAYLOAD:
        p = PAYLOAD_DIR / rel
        if not p.is_file():
            raise SystemExit(f"FEHLER: Paket-Datei fehlt: {p}")
        hashes[rel] = file_md5(p)
    # Guard hook size <= 16,384 B
    hook_sz = (PAYLOAD_DIR / "s2_ap_hook_g3.bin").stat().st_size
    if hook_sz > 16384:
        raise SystemExit(f"FEHLER: s2_ap_hook_g3.bin ist zu groß ({hook_sz} > 16384 B)")
    ok(f"Alle {len(REQUIRED_PAYLOAD)} Paket-Dateien vollständig (M7-Hook: {hook_sz} B <= 16384 B).")
    return hashes


def check_device_compatibility(adb: Adb, skip_fw_check: bool, assume_yes: bool) -> dict[str, str]:
    info("Prüfe Modell, Firmware-Version und Partitionen auf der Brille...")
    prod = adb.shell("getprop ro.product.device").stdout.strip()
    dji_ver = adb.shell("getprop ro.dji.build.version").stdout.strip()
    inc = adb.shell("getprop ro.build.version.incremental").stdout.strip()
    ap_md5 = adb.shell("md5sum /vendor/modem_firmware/sparrow2/ap.img 2>/dev/null || true").stdout.strip().split()
    ew_md5 = adb.shell("md5sum /system/lib64/libew_gls.so 2>/dev/null || true").stdout.strip().split()
    ap_hash = ap_md5[0] if ap_md5 else ""
    ew_hash = ew_md5[0] if ew_md5 else ""

    vendor_mount = adb.shell("mount | grep ' /vendor ' || true").stdout.strip()
    vendor_avail_kb = adb.shell("df -k /vendor | tail -n 1").stdout.strip().split()

    print(f"    Gerät            : {prod}")
    print(f"    DJI Build        : {dji_ver} (incremental {inc})")
    print(f"    Sparrow2 ap.img  : {ap_hash or 'unbekannt'}")
    print(f"    libew_gls.so     : {ew_hash or 'unbekannt'}")
    print(f"    /vendor Mount    : {vendor_mount}")

    if prod != EXPECTED_DEVICE:
        raise SystemExit(
            f"ABBRUCH: Dieses Paket ist ausschließlich für DJI Goggles 3 ({EXPECTED_DEVICE}), "
            f"erkannt wurde '{prod}'."
        )
    if "/dev/block/dm-" in vendor_mount or "/vendor" not in vendor_mount:
        raise SystemExit(f"ABBRUCH: Unerwarteter /vendor-Mount (dm-verity?): {vendor_mount}")

    try:
        avail_kb = int(vendor_avail_kb[3])
        if avail_kb < 5120:
            raise SystemExit(f"ABBRUCH: Zu wenig freier Platz auf /vendor ({avail_kb} KB < 5 MB).")
    except (IndexError, ValueError):
        pass

    fw_exact = (
        dji_ver in VERIFIED_DJI_BUILDS
        and inc in VERIFIED_INCREMENTALS
        and (not ap_hash or ap_hash == VERIFIED_AP_IMG_MD5)
        and (not ew_hash or ew_hash == VERIFIED_EW_GLS_MD5)
    )
    if fw_exact:
        ok("Verifizierte DJI Goggles 3 Firmware 01.00.1600 (10.00.67.17 / 38460) bestätigt!")
    else:
        warn("Die installierte Firmware weicht von der exakt getesteten 01.00.1600 (10.00.67.17 / 38460) ab!")
        warn("Bitte aktualisiere die Goggles 3 zuerst mit 'DJI Assistant 2 (Consumer Drones Series)' auf 01.00.1600.")
        if not skip_fw_check:
            if assume_yes:
                raise SystemExit("ABBRUCH wegen abweichender Firmware (für Override --skip-fw-check nutzen).")
            ans = input("  Installation trotzdem auf eigenes Risiko fortsetzen? [j/N]: ").strip().lower()
            if ans not in ("j", "ja", "y", "yes"):
                raise SystemExit("Sicher abgebrochen — keine Änderungen an der Brille vorgenommen.")

    return {"prod": prod, "dji_ver": dji_ver, "inc": inc}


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
                return raw, f"Lokales Backup ({p})"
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
                    return raw, f"On-Device-Backup ({dev_bak})"
            except Exception:
                continue
    return None


def prepare_gps_hook(adb: Adb, backup_dir: Path, force_reinstall: bool = False) -> tuple[Path, Path, bool]:
    """
    Pull /vendor/lib64/gps.default.so, save verified stock backup, and produce
    the surgically patched copy (ONLY 18 bytes in .dynstr: libandroid_net.so -> /vendor/odji/b.so).
    Returns (stock_path, patched_path, already_patched).
    """
    info("Sichere /vendor/lib64/gps.default.so und prüfe ELF-Struktur...")
    pulled = backup_dir / "gps.default.so.current"
    adb.pull("/vendor/lib64/gps.default.so", pulled)
    raw = pulled.read_bytes()

    if NEW_NEEDED in raw:
        ok("Bestehender OpenDJI Boot-Hook in /vendor/lib64/gps.default.so erkannt (Upgrade-/Repair-Modus)!")
        stock_path = backup_dir / "gps.default.so.stock"
        found = find_existing_stock_backup(adb, backup_dir / "gps.default.so.probe")
        (backup_dir / "gps.default.so.probe").unlink(missing_ok=True)
        if found:
            stock_bytes, bak_src = found
            stock_path.write_bytes(stock_bytes)
            ok(f"Verifiziertes Stock-Backup gefunden: {bak_src}")
        else:
            # Reconstruct exact stock bytes (18-byte inverse)
            idx = raw.index(NEW_NEEDED)
            restored = bytearray(raw)
            restored[idx : idx + 18] = OLD_NEEDED
            stock_path.write_bytes(restored)
            ok(f"Stock-Backup per exakter 18-Byte-Rückrekonstruktion erstellt (Offset 0x{idx:x}).")

        (backup_dir / "SHA256SUMS.txt").write_text(
            f"{file_sha256(stock_path)}  gps.default.so.stock\n"
            f"MD5: {file_md5(stock_path)}\n",
            encoding="utf-8",
        )
        # Re-generate patched ELF cleanly from verified stock so repair also fixes any corrupt patched copy
        s_raw = stock_path.read_bytes()
        s_idx = s_raw.index(OLD_NEEDED)
        rebuilt_patched = bytearray(s_raw)
        rebuilt_patched[s_idx : s_idx + 18] = NEW_NEEDED
        patched_path = backup_dir / "gps.default.so.patched"
        patched_path.write_bytes(rebuilt_patched)
        ok(f"Stock-Backup gesichert: {stock_path} (MD5={file_md5(stock_path)})")
        return stock_path, patched_path, True

    if OLD_NEEDED not in raw:
        if force_reinstall:
            found = find_existing_stock_backup(adb, backup_dir / "gps.default.so.probe")
            (backup_dir / "gps.default.so.probe").unlink(missing_ok=True)
            if found:
                raw, bak_src = found
                warn(f"Aktuelle /vendor/lib64/gps.default.so hat unerwartetes Format — repariere aus {bak_src}!")
            else:
                raise SystemExit(
                    "ABBRUCH: Erwarteter ungenutzter DT_NEEDED-Slot 'libandroid_net.so' in "
                    "/vendor/lib64/gps.default.so nicht gefunden und kein gültiges Backup vorhanden!"
                )
        else:
            raise SystemExit(
                "ABBRUCH: Erwarteter ungenutzter DT_NEEDED-Slot 'libandroid_net.so' in "
                "/vendor/lib64/gps.default.so nicht gefunden — breche sicher ab!"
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
    ok(f"Original-Backup erstellt: {stock_path} (MD5={file_md5(stock_path)})")
    ok(f"Chirurgischer 18-Byte-Patch erstellt (Offset 0x{idx:x}, identische Größe {len(patched)} B).")
    return stock_path, patched_path, False


def stop_existing_analog_safely(adb: Adb) -> None:
    """NEVER pkill s2_sdr_daemon mid-fieldfm: revert to digital first!"""
    running = adb.shell("pidof s2_sdr_daemon 2>/dev/null || true").stdout.strip()
    if not running:
        return
    info("Laufenden s2_sdr_daemon erkannt — fahre sauber in Digital-Modus herunter...")
    adb.shell(
        "echo 'set-mode digital' >> /data/local/tmp/odji/analog.cmd 2>/dev/null || true; "
        "sleep 5.5; pkill -x s2_sdr_daemon 2>/dev/null || true; sleep 0.5",
        check=False,
        timeout=25,
    )
    ok("Alter s2_sdr_daemon sauber beendet.")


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
        mode_lbl = "REINSTALL-DRY-RUN" if force_reinstall else "DRY-RUN"
        ok(f"{mode_lbl} abgeschlossen — alle Prüfungen bestanden, nichts auf /vendor geschrieben!")
        return

    stop_existing_analog_safely(adb)
    if force_reinstall:
        info("Reinstall/Repair-Modus: bereinige alte Laufzeit-/Crash-Guard-Dateien...")
        adb.shell(
            "rm -f /data/local/tmp/odji/DISABLED /data/local/tmp/odji/state /data/local/tmp/odji/.boot_id "
            "/tmp/odji-rf-popup.txt /tmp/odji-rf-popup.tmp /tmp/odji-sdr-canvas.bin /tmp/odji-sdr-shm.bin",
            check=False,
        )

    stage = "/data/local/tmp/odji_install_stage"
    info("Übertrage v8.0 Dateien in temporären Staging-Ordner auf der Brille...")
    adb.shell(f"rm -rf {stage} && mkdir -p {stage}/mods {stage}/themes /data/local/tmp/odji_backup")

    for rel in REQUIRED_PAYLOAD:
        adb.push(PAYLOAD_DIR / rel, f"{stage}/{rel}")
    # Push themes directory
    themes_src = PAYLOAD_DIR / "themes"
    if themes_src.is_dir():
        for entry in sorted(themes_src.iterdir()):
            adb.push(entry, f"{stage}/themes/{entry.name}")

    adb.push(stock_gps, f"{stage}/gps.default.so.stock")
    adb.push(stock_gps, "/data/local/tmp/odji_backup/gps.default.so.stock")
    adb.push(patched_gps, f"{stage}/gps.default.so.patched")
    ok("Alle Dateien vollständig auf die Brille übertragen.")

    # Phase 1: Install /vendor/odji/* (WITHOUT touching /vendor/lib64/gps.default.so yet!)
    info("Installiere /vendor/odji/ (v8.0 Stack + UI-Mods + Boot-Launcher)...")
    install_odji_cmd = f"""set -e
mount -o remount,rw /vendor
rm -rf /vendor/odji
mkdir -p /vendor/odji/mods /vendor/odji/themes
cp {stage}/s2_ap_hook_g3.bin /vendor/odji/
cp {stage}/s2_ap_hook.bin /vendor/odji/
cp {stage}/s2_sdr_daemon /vendor/odji/
cp {stage}/s2_usb3_ctl /vendor/odji/
cp {stage}/die_probe /vendor/odji/
cp {stage}/b.so /vendor/odji/
cp {stage}/libodji_loader.so /vendor/odji/
cp {stage}/s2_rf_switch.sh /vendor/odji/
cp {stage}/odji_boot.sh /vendor/odji/
cp {stage}/uninstall.sh /vendor/odji/
cp {stage}/gps.default.so.stock /vendor/odji/
cp {stage}/mods/*.so /vendor/odji/mods/
cp -r {stage}/themes/* /vendor/odji/themes/ 2>/dev/null || true
chmod 755 /vendor/odji /vendor/odji/mods /vendor/odji/themes \
          /vendor/odji/s2_sdr_daemon /vendor/odji/s2_usb3_ctl /vendor/odji/die_probe \
          /vendor/odji/s2_rf_switch.sh /vendor/odji/odji_boot.sh /vendor/odji/uninstall.sh
chmod 644 /vendor/odji/*.bin /vendor/odji/b.so /vendor/odji/libodji_loader.so \
          /vendor/odji/gps.default.so.stock /vendor/odji/mods/*.so
chcon -R u:object_r:vendor_file:s0 /vendor/odji
sync
mount -o remount,ro /vendor 2>/dev/null || true
"""
    adb.shell(install_odji_cmd)

    # Verify MD5 of every key binary installed in /vendor/odji/
    info("Prüfe MD5-Prüfsummen aller installierten /vendor/odji-Dateien...")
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
            raise RuntimeError(f"MD5-Fehler bei /vendor/odji/{rel}: {got} != {want}")
    ok(f"Alle {len(check_list)} MD5-Prüfsummen auf /vendor/odji/ stimmen exakt überein!")

    # Phase 2: Live dlopen pre-flight test BEFORE touching /vendor/lib64/gps.default.so
    info("Führe Live-Pre-Flight-Test (dlopen + HMI + /vendor/odji/b.so) durch...")
    adb.shell(f"chmod 755 {stage}/test_dlopen_gps")
    dl_res = adb.shell(f"{stage}/test_dlopen_gps {stage}/gps.default.so.patched")
    for line in dl_res.stdout.strip().splitlines():
        print(f"    {line}")
    if "libodji_boot.so loaded in process: YES" not in dl_res.stdout or "id=gps" not in dl_res.stdout:
        raise RuntimeError("Pre-Flight dlopen-Test fehlgeschlagen — /vendor/lib64/gps.default.so bleibt unverändert!")
    ok("Pre-Flight dlopen-Test bestanden (HMI=gps, /vendor/odji/b.so geladen)!")

    # Phase 3: Atomically install patched /vendor/lib64/gps.default.so (unless already patched & not force_reinstall)
    if (not already_patched) or force_reinstall:
        info("Installiere/repariere chirurgischen 18-Byte-Boot-Hook in /vendor/lib64/gps.default.so...")
        want_gps_md5 = file_md5(patched_gps)
        adb.shell(f"""set -e
mount -o remount,rw /vendor
cp {stage}/gps.default.so.patched /vendor/lib64/gps.default.so.new
chmod 644 /vendor/lib64/gps.default.so.new
chcon u:object_r:vendor_file:s0 /vendor/lib64/gps.default.so.new
sync
mv -f /vendor/lib64/gps.default.so.new /vendor/lib64/gps.default.so
sync
""")
        got_gps_md5 = adb.shell("md5sum /vendor/lib64/gps.default.so").stdout.strip().split()[0]
        if got_gps_md5 != want_gps_md5:
            raise RuntimeError(f"MD5-Fehler bei /vendor/lib64/gps.default.so: {got_gps_md5} != {want_gps_md5}")
        adb.shell(f"{stage}/test_dlopen_gps /vendor/lib64/gps.default.so")
        ro_res = adb.shell("mount -o remount,ro /vendor", check=False)
        if ro_res.returncode == 0:
            ok("/vendor erfolgreich wieder read-only (ro) gemountet.")
        else:
            info("/vendor wurde per sync geflusht (dji_sys hält bis zum Neustart den alten Inode — beim Reboot automatisch ro).")
        ok(f"/vendor/lib64/gps.default.so installiert & verifiziert (MD5={got_gps_md5}).")
    else:
        ok("/vendor/lib64/gps.default.so hatte den OpenDJI-Hook bereits aktiv — unverändert beibehalten.")

    # Cleanup staging dir
    adb.shell(f"rm -rf {stage}")

    # Phase 4: Launch modded UI + daemon live right now (in native dji_services domain)
    info("Starte Analog-FPV-Stack jetzt direkt live (im nativen dji_services-Kontext)...")
    adb.shell(
        "rm -f /data/local/tmp/odji/DISABLED /data/local/tmp/odji/state /data/local/tmp/odji/boot.log "
        "/data/local/tmp/odji/loader.log /data/local/tmp/odji/switch-aircraft.log; "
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
    if "mods loaded: 5" in loader_log and "Analog FPV' hook ACTIVE" in sa_log and "s2_sdr_daemon" in procs:
        ok("Live-Verifikation ERFOLGREICH! Alle 5 UI-Mods + s2_sdr_daemon aktiv.")
        if frames:
            ok(f"Display-Render-Health: {frames}")
    else:
        warn("Live-Neustart der UI konnte nicht komplett verifiziert werden (bei Enforcing-ADB normal) —")
        warn("bitte starte die Brille einmal neu (Aus-/Einschalten), danach greift der Boot-Hook automatisch!")

    print()
    print(c("32;1", "=" * 68))
    print(c("32;1", "  FERTIG! Permanent Analog FPV (v8.0) ist installiert!"))
    print(c("32;1", "=" * 68))
    print("  So nutzt du es direkt in der Brille (kein PC mehr nötig):")
    print("    1. Brille normal einschalten (startet 100 % im Stock DJI O4 Modus)")
    print("    2. Menü öffnen -> Status -> Switch Aircraft -> 'Analog FPV'")
    print("    3. Im Analog-Bild: 5D-Button drücken für Kanal / Band / QUALITY / FAST B/W")
    print("    4. Zurück zu DJI O4: anderes Flugzeug wählen oder Brille neu starten")
    print()
    print(f"  Stock-Backup gespeichert unter: {backup_dir}")
    print("  Kill-Switch  : adb shell 'touch /data/local/tmp/odji/DISABLED'")
    print("  Deinstallieren: Uninstall_Analog_FPV starten (oder /vendor/odji/uninstall.sh)")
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
    info("Starte Notfall-Backup-Wiederherstellung für /vendor/lib64/gps.default.so...")
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    tmp_dir = BACKUPS_DIR / f"restore_tmp_{ts}"
    tmp_dir.mkdir(parents=True, exist_ok=True)
    candidate = tmp_dir / "gps.default.so.stock"
    source_desc = ""

    try:
        if explicit_path:
            p = Path(explicit_path)
            if not p.is_file():
                raise SystemExit(f"FEHLER: Angegebene Backup-Datei nicht gefunden: {p}")
            raw_exp = p.read_bytes()
            if not is_valid_stock_gps(raw_exp):
                raise SystemExit(f"FEHLER: Angegebene Backup-Datei ist keine gültige Stock-gps.default.so: {p}")
            candidate.write_bytes(raw_exp)
            source_desc = f"Manuelles Backup ({p})"
        else:
            local_baks = [
                p for p in sorted(BACKUPS_DIR.glob("*/gps.default.so.stock"), reverse=True)
                if "restore_tmp_" not in str(p) and is_valid_stock_gps(p.read_bytes())
            ]
            if local_baks:
                if len(local_baks) > 1 and not assume_yes:
                    print("\n  Gefundene lokale Backups:")
                    for idx, p in enumerate(local_baks[:8], 1):
                        print(f"    [{idx}] {p.parent.name}/gps.default.so.stock (MD5={file_md5(p)})")
                    sel = input("  Backup-Nummer wählen [1]: ").strip()
                    pick = int(sel) - 1 if sel.isdigit() and 1 <= int(sel) <= len(local_baks[:8]) else 0
                    chosen = local_baks[pick]
                else:
                    chosen = local_baks[0]
                candidate.write_bytes(chosen.read_bytes())
                source_desc = f"Lokales Backup ({chosen})"
            else:
                # Try verified on-device backups (skip corrupted files automatically)
                found = find_existing_stock_backup(adb, tmp_dir / "gps.default.so.probe")
                if found:
                    raw_dev, source_desc = found
                    candidate.write_bytes(raw_dev)

            if not source_desc:
                # Fallback #4: bit-exact 18-byte inverse reconstruction from live /vendor/lib64/gps.default.so
                cur = tmp_dir / "gps.default.so.live"
                adb.pull("/vendor/lib64/gps.default.so", cur)
                raw = cur.read_bytes()
                if is_valid_stock_gps(raw):
                    candidate.write_bytes(raw)
                    source_desc = "Bereits Original-Stock auf der Brille"
                elif raw[:4] == b"\x7fELF" and NEW_NEEDED in raw:
                    idx = raw.index(NEW_NEEDED)
                    inv = bytearray(raw)
                    inv[idx : idx + 18] = OLD_NEEDED
                    candidate.write_bytes(inv)
                    source_desc = f"Exakte 18-Byte-Rückrekonstruktion (Offset 0x{idx:x})"
                else:
                    raise SystemExit("FEHLER: Konnte kein gültiges Stock-Backup finden oder rekonstruieren!")

        raw_cand = candidate.read_bytes()
        if not is_valid_stock_gps(raw_cand):
            raise SystemExit(f"FEHLER: Backup-Datei ist ungültig oder noch gepatcht ({source_desc})!")

        cand_md5 = file_md5(candidate)
        ok(f"Wiederherstellungs-Quelle: {source_desc}")
        ok(f"Stock gps.default.so geprüft ({len(raw_cand)} B, MD5={cand_md5}).")

        if dry_run:
            ok("RESTORE-DRY-RUN bestanden — nichts auf /vendor geschrieben!")
            return

        stop_existing_analog_safely(adb)

        stage = "/data/local/tmp/odji_restore_stage"
        adb.shell(f"rm -rf {stage} && mkdir -p {stage}")
        adb.push(candidate, f"{stage}/gps.default.so.stock")
        adb.push(PAYLOAD_DIR / "test_dlopen_gps", f"{stage}/test_dlopen_gps")
        adb.shell(f"chmod 755 {stage}/test_dlopen_gps")

        # Pre-flight dlopen test on stock candidate (rc=3 is expected because libodji_boot.so is NOT loaded!)
        info("Prüfe wiederherzustellende gps.default.so per Live-dlopen()...")
        dl_r = adb.shell(f"{stage}/test_dlopen_gps {stage}/gps.default.so.stock", check=False)
        for line in dl_r.stdout.strip().splitlines():
            print(f"    {line}")
        if "id=gps" not in dl_r.stdout or "libodji_boot.so loaded in process: NO" not in dl_r.stdout:
            adb.shell(f"rm -rf {stage}", check=False)
            raise RuntimeError("Pre-Flight-Prüfung der Stock-gps.default.so fehlgeschlagen — breche sicher ab!")
        ok("Stock-ELF-Test bestanden (HMI=gps, kein Boot-Hook)!")

        info("Schreibe Stock /vendor/lib64/gps.default.so zurück und entferne /vendor/odji...")
        adb.shell(f"""set -e
mount -o remount,rw /vendor
cp {stage}/gps.default.so.stock /vendor/lib64/gps.default.so.restore
chmod 644 /vendor/lib64/gps.default.so.restore
chcon u:object_r:vendor_file:s0 /vendor/lib64/gps.default.so.restore
sync
mv -f /vendor/lib64/gps.default.so.restore /vendor/lib64/gps.default.so
rm -rf /vendor/odji /vendor/lib64/libodji_boot.so
sync
""")
        got_md5 = adb.shell("md5sum /vendor/lib64/gps.default.so").stdout.strip().split()[0]
        if got_md5 != cand_md5:
            raise RuntimeError(f"MD5-Fehler nach Restore: {got_md5} != {cand_md5}")

        ro_res = adb.shell("mount -o remount,ro /vendor", check=False)
        if ro_res.returncode == 0:
            ok("/vendor erfolgreich read-only (ro) gemountet.")
        else:
            info("/vendor per sync geflusht (beim nächsten Reboot automatisch ro).")

        adb.shell(
            f"rm -rf {stage}; rm -f /tmp/odji-sdr-canvas.bin /tmp/odji-sdr-shm.bin /tmp/odji-rf-popup.txt; "
            "touch /data/local/tmp/odji/MANUAL_UI_STOP 2>/dev/null || true; "
            "pkill -x dji_glasses 2>/dev/null || true; sleep 0.5; setprop dji.glasses_service 1",
            check=False,
        )
        ok(f"Notfall-Wiederherstellung ERFOLGREICH! (/vendor/lib64/gps.default.so MD5={got_md5}, Stock-UI aktiv)")
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


def run_uninstall(adb: Adb, dry_run: bool, assume_yes: bool) -> None:
    info("Starte vollständige Deinstallation (100 % Werkzustand auf /vendor)...")
    if dry_run:
        run_restore_backup(adb, None, dry_run=True, assume_yes=assume_yes)
        return
    has_uninst = adb.shell("[ -x /vendor/odji/uninstall.sh ] && echo YES || echo NO", check=False).stdout.strip()
    if has_uninst == "YES":
        r = adb.shell("/system/bin/sh /vendor/odji/uninstall.sh", check=False, timeout=30)
        print(r.stdout)
        if r.returncode == 0:
            ok("Deinstallation abgeschlossen — /vendor ist wieder 100 % Werkzustand!")
            return
        warn("On-Device uninstall.sh meldete Fehler — schalte automatisch auf Notfall-Backup-Restore um!")
    run_restore_backup(adb, None, dry_run=False, assume_yes=assume_yes)


def run_recovery_menu(adb: Adb, hashes: dict[str, str], dry_run: bool, skip_fw_check: bool, assume_yes: bool) -> None:
    print(c("36;1", "  Wartungs- & Wiederherstellungs-Menü:"))
    print("    [1] Uninstall        — Komplett entfernen & 100 % Werkzustand wiederherstellen")
    print("    [2] Reinstall/Repair — v8.0 sauber neu installieren (repariert Dateien, SELinux, Crash-Guard)")
    print("    [3] Backup-Restore   — Notfall-Wiederherstellung aus Backup (oder 18-Byte-Rückbau)")
    print("    [4] Status anzeigen  — Nur aktuellen Status prüfen (read-only)")
    print("    [0] Abbrechen")
    print()
    choice = input("  Auswahl [1/2/3/4/0]: ").strip()
    print()
    if choice == "1":
        run_uninstall(adb, dry_run, assume_yes)
    elif choice == "2":
        run_install(adb, hashes, dry_run, skip_fw_check, assume_yes, force_reinstall=True)
    elif choice == "3":
        run_restore_backup(adb, None, dry_run, assume_yes)
    elif choice == "4":
        run_status(adb)
    else:
        info("Abgebrochen — keine Änderungen vorgenommen.")


def run_status(adb: Adb) -> None:
    info("Aktueller Status der DJI Goggles 3:")
    print(adb.shell(
        "echo \"Device  : $(getprop ro.product.device)\"; "
        "echo \"Firmware: $(getprop ro.dji.build.version) (inc $(getprop ro.build.version.incremental))\"; "
        "echo \"RF-State: $(/vendor/odji/s2_rf_switch.sh status 2>/dev/null || echo 'nicht installiert')\"; "
        "echo \"/vendor : $(mount | grep ' /vendor ')\"; "
        "echo \"Hook    : $(ls -la /vendor/odji/b.so 2>/dev/null || echo 'nicht installiert')\"; "
        "echo \"Prozesse:\"; ps -AZ | grep -E 's2_sdr_daemon|dji_glasses' | grep -v grep || true; "
        "echo \"Frames  : $(cat /data/local/tmp/odji/frames 2>/dev/null || echo '-')\"",
        check=False,
    ).stdout)


def main() -> int:
    ap = argparse.ArgumentParser(description="OpenDJI Goggles 3 Permanent Analog FPV Installer (v8.0)")
    ap.add_argument("--dry-run", action="store_true", help="Nur prüfen & Backup anlegen, nichts auf /vendor schreiben")
    ap.add_argument("--uninstall", action="store_true", help="Komplett deinstallieren und /vendor auf Werkzustand zurücksetzen")
    ap.add_argument("--reinstall", action="store_true", help="v8.0 sauber neu installieren / reparieren (inkl. SELinux & Crash-Guard)")
    ap.add_argument("--restore-backup", nargs="?", const="", default=None, metavar="PFAD",
                    help="Notfall-Wiederherstellung von Stock-gps.default.so aus Backup (oder 18-Byte-Rückbau)")
    ap.add_argument("--menu", action="store_true", help="Interaktives Menü (Uninstall / Reinstall / Backup-Restore / Status)")
    ap.add_argument("--status", action="store_true", help="Aktuellen Installations- und RF-Status anzeigen")
    ap.add_argument("--yes", action="store_true", help="Keine Rückfragen (non-interactive)")
    ap.add_argument("--skip-fw-check", action="store_true", help="Firmware-Versionsprüfung überspringen (auf eigenes Risiko)")
    ap.add_argument("--serial", default=None, help="Bestimmte ADB-Seriennummer verwenden")
    ap.add_argument("--selftest", action="store_true", help="Offline-Selbsttest (DUML CRC + Payload-Integrität, ohne Brille)")
    args = ap.parse_args()

    banner()
    duml_selftest()
    hashes = verify_local_payload()

    if args.selftest:
        ok("DUML CRC-Vektor & Payload-Selbsttest bestanden!")
        return 0

    adb_bin = find_adb()
    if not adb_bin:
        fail("Android 'adb' wurde nicht gefunden!")
        if platform.system() == "Darwin":
            print("    macOS-Installation: brew install android-platform-tools")
        elif platform.system() == "Linux":
            print("    Linux-Installation: sudo apt install android-tools-adb")
        else:
            print("    Windows: Android Platform-Tools herunterladen und in PATH oder ./platform-tools/ legen.")
        return 1
    ok(f"ADB gefunden: {adb_bin}")

    adb = wait_for_goggles_adb_root(adb_bin, args.serial, args.skip_fw_check, args.yes)

    if args.status:
        run_status(adb)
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
        print("\nAbgebrochen.")
        sys.exit(130)
    except Exception as exc:
        fail(str(exc))
        sys.exit(1)
