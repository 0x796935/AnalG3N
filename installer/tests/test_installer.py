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


class DependencyCheckTests(unittest.TestCase):
    def test_missing_adb_declined_stops_cleanly(self):
        with patch.object(installer, "find_adb", return_value=None), patch.object(
            installer, "_has_pyusb", return_value=True
        ), patch.object(installer, "get_usb_backend", return_value=object()), patch(
            "builtins.input", return_value="n"
        ):
            with self.assertRaises(SystemExit) as ctx:
                installer.ensure_host_dependencies(assume_yes=False)
            self.assertEqual(ctx.exception.code, 1)

    def test_missing_adb_accepted_installs_and_returns_path(self):
        adb_state = {"path": None}

        def fake_find_adb():
            return adb_state["path"]

        def fake_install_adb():
            adb_state["path"] = "/tmp/platform-tools/adb"
            return True

        with patch.object(installer, "find_adb", side_effect=fake_find_adb), patch.object(
            installer, "_has_pyusb", return_value=True
        ), patch.object(installer, "get_usb_backend", return_value=object()), patch.object(
            installer, "_install_adb_auto", side_effect=fake_install_adb
        ) as mock_install, patch("builtins.input", return_value="y"):
            got = installer.ensure_host_dependencies(assume_yes=False)
            self.assertEqual(got, "/tmp/platform-tools/adb")
            mock_install.assert_called_once()

    def test_missing_pyusb_declined_stops_when_user_declines_continue(self):
        with patch.object(installer, "find_adb", return_value="/usr/bin/adb"), patch.object(
            installer, "_has_pyusb", return_value=False
        ), patch("builtins.input", side_effect=["n", "n"]):
            with self.assertRaises(SystemExit):
                installer.ensure_host_dependencies(assume_yes=False)

    def test_missing_pyusb_declined_can_continue_if_confirmed(self):
        with patch.object(installer, "find_adb", return_value="/usr/bin/adb"), patch.object(
            installer, "_has_pyusb", return_value=False
        ), patch("builtins.input", side_effect=["n", "y"]):
            got = installer.ensure_host_dependencies(assume_yes=False)
            self.assertEqual(got, "/usr/bin/adb")


class SelinuxBypassTests(unittest.TestCase):
    def _make_adb(self, selinux_bypass=None, assume_yes=False):
        adb = installer.Adb("/usr/bin/adb", selinux_bypass=selinux_bypass, assume_yes=assume_yes)
        adb._rce = None
        adb.shell = Mock()
        return adb

    def test_guarded_devmem_skips_poke_on_sentinel_mismatch(self):
        adb = self._make_adb()
        adb.shell.return_value = Mock(returncode=0, stdout="0xdeadbeef\n", stderr="")
        self.assertFalse(installer.ensure_selinux_permissive_via_devmem(adb))
        self.assertEqual(adb.shell.call_count, 1)

    def test_guarded_devmem_pokes_only_when_sentinel_matches(self):
        adb = self._make_adb()
        adb.shell.side_effect = [
            Mock(returncode=0, stdout="0x01000100\n", stderr=""),
            Mock(returncode=0, stdout="", stderr=""),
            Mock(returncode=0, stdout="Permissive\n", stderr=""),
        ]
        self.assertTrue(installer.ensure_selinux_permissive_via_devmem(adb))
        self.assertEqual(adb.shell.call_count, 3)
        self.assertIn("0x17B6649 8 0x00", adb.shell.call_args_list[1].args[0])

    def test_interactive_prompt_decline_aborts_without_bypass(self):
        adb = self._make_adb(selinux_bypass=None, assume_yes=False)
        adb.shell.return_value = Mock(returncode=0, stdout="", stderr="")
        with patch.object(installer, "_su_can_write_vendor", return_value=(False, "Permission denied")), patch.object(
            installer, "ensure_selinux_permissive_via_devmem"
        ) as mock_devmem, patch("builtins.input", return_value="n"):
            with self.assertRaises(SystemExit) as ctx:
                installer.check_vendor_writable(adb)
            self.assertIn("declined", str(ctx.exception))
            mock_devmem.assert_not_called()

    def test_interactive_prompt_accept_runs_devmem_and_passes(self):
        adb = self._make_adb(selinux_bypass=None, assume_yes=False)
        adb.shell.return_value = Mock(returncode=0, stdout="", stderr="")
        with patch.object(
            installer, "_su_can_write_vendor", side_effect=[(False, "Permission denied"), (True, "")]
        ), patch.object(
            installer, "ensure_selinux_permissive_via_devmem", return_value=True
        ) as mock_devmem, patch("builtins.input", return_value="y"):
            installer.check_vendor_writable(adb)
            mock_devmem.assert_called_once_with(adb)
            self.assertTrue(adb.selinux_bypass)

    def test_cli_selinux_bypass_flag_skips_prompt(self):
        adb = self._make_adb(selinux_bypass=True, assume_yes=False)
        adb.shell.return_value = Mock(returncode=0, stdout="", stderr="")
        with patch.object(
            installer, "_su_can_write_vendor", side_effect=[(False, "Permission denied"), (True, "")]
        ), patch.object(
            installer, "ensure_selinux_permissive_via_devmem", return_value=True
        ) as mock_devmem, patch("builtins.input", side_effect=AssertionError("should not prompt")):
            installer.check_vendor_writable(adb)
            mock_devmem.assert_called_once_with(adb)

    def test_cli_no_selinux_bypass_skips_devmem(self):
        adb = self._make_adb(selinux_bypass=False, assume_yes=False)
        adb.shell.return_value = Mock(returncode=0, stdout="u:r:su:s0\n", stderr="")
        with patch.object(installer, "_su_can_write_vendor", return_value=(False, "Permission denied")), patch.object(
            installer, "ensure_selinux_permissive_via_devmem"
        ) as mock_devmem, patch("builtins.input", side_effect=AssertionError("should not prompt")):
            with self.assertRaises(SystemExit) as ctx:
                installer.check_vendor_writable(adb)
            self.assertIn("--no-selinux-bypass", str(ctx.exception))
            mock_devmem.assert_not_called()


class WindowsUsbBackendTests(unittest.TestCase):
    def test_windows_prefers_dji_libusb0_backend(self):
        import sys
        import types

        fake_be = object()
        fake_libusb0 = types.SimpleNamespace(get_backend=Mock(return_value=fake_be))
        fake_usb_backend = types.SimpleNamespace(libusb0=fake_libusb0)
        fake_usb = types.SimpleNamespace(backend=fake_usb_backend)
        with patch.object(installer.platform, "system", return_value="Windows"), patch.object(
            installer, "_find_windows_libusb0_dll", return_value=r"C:\Windows\System32\libusb0.dll"
        ), patch.dict(
            sys.modules,
            {
                "usb": fake_usb,
                "usb.backend": fake_usb_backend,
                "usb.backend.libusb0": fake_libusb0,
            },
        ):
            be = installer.get_usb_backend()
            self.assertIs(be, fake_be)
            self.assertEqual(installer._USB_BACKEND_KIND, "libusb0")
            fake_libusb0.get_backend.assert_called_once()


class FirmwareMismatchTests(unittest.TestCase):
    def test_unverified_firmware_saves_report_and_asks_to_send_it(self):
        adb = installer.Adb("/usr/bin/adb")
        answers = {"getprop ro.product.device": installer.EXPECTED_DEVICE,
                   "getprop ro.dji.build.version": "10.00.99.99",
                   "mount": "/dev/block/by-name/vendor on /vendor type ext4 (ro)",
                   "df": "/dev/block 100 50 50000 50% /vendor"}
        adb.shell = Mock(side_effect=lambda cmd: Mock(returncode=0, stderr="", stdout=next(
            (v for k, v in answers.items() if cmd.startswith(k)), "")))
        report = Path("/tmp/firmware_report_x.tar.gz")
        with patch.object(installer, "collect_fw_report", return_value=report) as col, \
                patch("builtins.print") as out:
            with self.assertRaises(SystemExit):
                installer.check_device_compatibility(adb, skip_fw_check=False, assume_yes=True)
        col.assert_called_once_with(adb)
        text = " ".join(str(a) for call in out.call_args_list for a in call.args)
        self.assertIn(str(report), text)
        self.assertIn("@yi5", text)


class N3RecognitionTests(unittest.TestCase):
    """Goggles N3 (e3t_zv300) 01.00.0900 is recognized but gated as UNTESTED."""

    def _adb(self, device, build, inc, ap="", ew=""):
        adb = installer.Adb("/usr/bin/adb")
        answers = {
            "getprop ro.product.device": device,
            "getprop ro.dji.build.version": build,
            "getprop ro.build.version.incremental": inc,
            "md5sum /vendor/modem_firmware/sparrow2/za530_lite/ap.img": f"{ap}  x" if ap else "",
            "md5sum /vendor/modem_firmware/sparrow2/ap.img": f"{ap}  x" if ap else "",
            "md5sum /system/lib64/libew_gls.so": f"{ew}  x" if ew else "",
            "mount": "/dev/block/by-name/vendor on /vendor type ext4 (ro)",
            "df": "/dev/block 100 50 50000 50% /vendor",
        }
        adb.shell = Mock(side_effect=lambda cmd: Mock(returncode=0, stderr="", stdout=next(
            (v for k, v in answers.items() if cmd.startswith(k)), "")))
        return adb

    def test_n3_recognized_is_untested_and_aborts_under_yes(self):
        adb = self._adb(installer.N3_DEVICE, "10.00.59.41", "29024",
                        installer.N3_AP_IMG_MD5, installer.N3_EW_GLS_MD5)
        with patch.object(installer, "collect_fw_report") as col, patch("builtins.print") as out:
            with self.assertRaises(SystemExit) as cm:
                installer.check_device_compatibility(adb, skip_fw_check=False, assume_yes=True)
        col.assert_not_called()  # recognized target: no "send your firmware" report
        self.assertIn("skip-fw-check", str(cm.exception))
        text = " ".join(str(a) for call in out.call_args_list for a in call.args)
        self.assertIn("UNTESTED", text)
        self.assertIn("backup", text.lower())
        self.assertIn("reset", text.lower())

    def test_n3_proceeds_with_skip_fw_check(self):
        adb = self._adb(installer.N3_DEVICE, "10.00.59.41", "29024",
                        installer.N3_AP_IMG_MD5, installer.N3_EW_GLS_MD5)
        with patch("builtins.print"):
            got = installer.check_device_compatibility(adb, skip_fw_check=True, assume_yes=True)
        self.assertEqual(got["prod"], installer.N3_DEVICE)

    def test_n3_unknown_build_falls_back_to_send_report(self):
        adb = self._adb(installer.N3_DEVICE, "10.00.88.88", "99999")
        report = Path("/tmp/firmware_report_n3.tar.gz")
        with patch.object(installer, "collect_fw_report", return_value=report) as col, \
                patch("builtins.print") as out:
            with self.assertRaises(SystemExit):
                installer.check_device_compatibility(adb, skip_fw_check=False, assume_yes=True)
        col.assert_called_once_with(adb)
        text = " ".join(str(a) for call in out.call_args_list for a in call.args)
        self.assertIn("@yi5", text)

    def test_unknown_device_still_aborts(self):
        adb = self._adb("e3t_zv999", "10.00.59.41", "29024")
        with patch("builtins.print"):
            with self.assertRaises(SystemExit) as cm:
                installer.check_device_compatibility(adb, skip_fw_check=True, assume_yes=True)
        self.assertIn("e3t_zv999", str(cm.exception))


if __name__ == "__main__":
    unittest.main()
