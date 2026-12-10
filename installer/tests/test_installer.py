"""Offline installer regression tests (no connected goggles needed).

Adapted from HaloG3N (https://codeberg.org/tchomes/HaloG3N) by tchomes.
"""
import hashlib
import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch


SPEC = importlib.util.spec_from_file_location(
    "analg3n_installer", Path(__file__).resolve().parents[1] / "installer.py"
)
installer = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(installer)


class VersionTests(unittest.TestCase):
    def test_payload_version_file_wins_over_header(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "mods").mkdir()
            self.assertEqual(installer.read_analg3n_version(root, root), "9.1-unversioned")
            # Source header must never label a payload that build_payload.sh did not build.
            (root / "mods" / "analg3n_version.h").write_text('#define ANALG3N_VERSION "9.2.0"\n')
            self.assertEqual(installer.read_analg3n_version(root, root), "9.1-unversioned")
            (root / "VERSION").write_text("9.2.0\n")
            self.assertEqual(installer.read_analg3n_version(root, root), "9.2.0")

    def test_unsafe_version_is_never_used_in_shell(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "VERSION").write_text("9.2; rm -rf /\n")
            self.assertEqual(installer.read_analg3n_version(root, root), "9.1-unversioned")


class PayloadTests(unittest.TestCase):
    def test_windows_script_is_pushed_with_unix_endings(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "boot.sh"
            original = b"#!/system/bin/sh\r\nfor x in a; do\r\n  echo $x\r\ndone\r\n"
            source.write_bytes(original)
            adb = Mock()
            pushed = []
            adb.push.side_effect = lambda src, dst: pushed.append((src.read_bytes(), dst))
            installer.push_payload_file(adb, source, "/stage/boot.sh")
            self.assertEqual(pushed, [(original.replace(b"\r\n", b"\n"), "/stage/boot.sh")])
            self.assertEqual(source.read_bytes(), original)

    def test_binary_payload_is_unchanged(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "mod.so"
            original = b"\x7fELF\x00\r\n\xff"
            source.write_bytes(original)
            self.assertEqual(installer.payload_bytes(source), original)
            adb = Mock()
            installer.push_payload_file(adb, source, "/stage/mod.so")
            adb.push.assert_called_once_with(source, "/stage/mod.so")

    def test_checksum_matches_the_bytes_deployed_from_windows(self):
        with tempfile.TemporaryDirectory() as tmp:
            payload = Path(tmp)
            (payload / "s2_ap_hook_g3.bin").write_bytes(b"hook")
            (payload / "s2_cp_hook_g3.bin").write_bytes(b"cphk")
            (payload / "boot.sh").write_bytes(b"#!/system/bin/sh\r\necho ok\r\n")
            with patch.object(installer, "PAYLOAD_DIR", payload), patch.object(
                installer, "REQUIRED_PAYLOAD", ["s2_ap_hook_g3.bin", "s2_cp_hook_g3.bin", "boot.sh"]
            ):
                hashes = installer.verify_local_payload()
            self.assertEqual(hashes["boot.sh"], hashlib.md5(b"#!/system/bin/sh\necho ok\n").hexdigest())

    def test_cp_hook_size_guard(self):
        with tempfile.TemporaryDirectory() as tmp:
            payload = Path(tmp)
            (payload / "s2_ap_hook_g3.bin").write_bytes(b"a" * 100)
            (payload / "s2_cp_hook_g3.bin").write_bytes(b"c" * 6913)
            with patch.object(installer, "PAYLOAD_DIR", payload), patch.object(
                installer, "REQUIRED_PAYLOAD", ["s2_ap_hook_g3.bin", "s2_cp_hook_g3.bin"]
            ):
                with self.assertRaises(SystemExit):
                    installer.verify_local_payload()


if __name__ == "__main__":
    unittest.main()
