#!/usr/bin/env python3
"""Offline tests for mods/host/odji_ctl.py.

A fake `adb` is put on PATH: it implements the handful of shell commands the
control plane uses and stores device files under a temp root. No real device,
no network, no writes outside the temp dir.

Run:
  python3 -m unittest discover -s mods/tests -p 'test_odji_ctl.py' -v
  pytest mods/tests/test_odji_ctl.py -q        # if pytest is installed
"""
from __future__ import annotations

import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CTL = REPO / "mods" / "host" / "odji_ctl.py"
MANIFEST = REPO / "mods" / "manifest.toml"
AGENT = REPO / "mods" / "device" / "odji_agent.sh"

FAKE_ADB = r'''#!/usr/bin/env python3
import os, re, shutil, sys
from pathlib import Path

root = Path(os.environ["FAKE_ADB_ROOT"])
devices = [d for d in os.environ.get("FAKE_ADB_DEVICES", "").split(",") if d]
product = os.environ.get("FAKE_ADB_PRODUCT", "e3t_zv300")
firmware = os.environ.get("FAKE_ADB_FIRMWARE", "29024")

args = sys.argv[1:]
serial = None
if len(args) >= 2 and args[0] == "-s":
    serial, args = args[1], args[2:]

def out(s="", rc=0):
    print(s)
    sys.exit(rc)

def dev_path(p):
    return root / p.lstrip("/")

def read(p):
    fp = dev_path(p)
    return fp.read_text() if fp.is_file() else ""

def strip_redir(cmd):
    return cmd.split(" 2>")[0].split(" || ")[0].split(" && ")[0].strip()

if not args:
    sys.exit(2)

if args[0] == "devices":
    lines = ["List of devices attached"]
    for d in devices:
        lines.append(d + "\tdevice")
    out("\n".join(lines))
elif serial and serial not in devices:
    out("error: device '%s' not found" % serial, 1)

if args[0] == "push":
    src, dst = args[1], args[2]
    dp = dev_path(dst)
    dp.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, dp)
    out("1 file pushed")

if args[0] != "shell":
    out("", 0)

cmd = " ".join(args[1:]).strip()

if cmd == "id":
    out("uid=0(root) gid=0(root) context=u:r:su:s0")
elif cmd.startswith("getprop "):
    prop = cmd.split(None, 1)[1]
    props = {
        "ro.product.device": product,
        "ro.build.version.incremental": firmware,
        "ro.build.fingerprint": "e3t/%s/%s:9/PD1A.180720.031/%s:userdebug/test-keys" % (product, product, firmware),
    }
    out(props.get(prop, ""))
elif cmd.startswith("cat /proc/sys/kernel/random/boot_id"):
    out("00000000-1111-2222-3333-444444444444")
elif cmd.startswith("test -f "):
    p = strip_redir(cmd)[len("test -f "):].strip()
    out("yes" if dev_path(p).is_file() else "no")
elif cmd.startswith("test -d "):
    p = strip_redir(cmd)[len("test -d "):].strip()
    out("yes" if dev_path(p).is_dir() else "no")
elif cmd.startswith("cat "):
    p = strip_redir(cmd)[len("cat "):].strip()
    out(read(p))
elif cmd.startswith("ls "):
    spec = strip_redir(cmd)[len("ls "):].strip()
    if spec.endswith("/*.so"):
        d = dev_path(spec[:-5])
        names = sorted(x.name for x in d.glob("*.so")) if d.is_dir() else []
        out("\n".join(str(d) + "/" + n for n in names))
    else:
        d = dev_path(spec)
        names = sorted(x.name for x in d.iterdir()) if d.is_dir() else []
        out("\n".join(names))
elif cmd.startswith("mkdir -p "):
    dev_path(cmd[len("mkdir -p "):].strip()).mkdir(parents=True, exist_ok=True)
    out()
elif cmd.startswith("touch "):
    p = dev_path(cmd[len("touch "):].strip())
    p.parent.mkdir(parents=True, exist_ok=True)
    p.touch()
    out()
elif cmd.startswith("rm -f "):
    for p in cmd[len("rm -f "):].split():
        fp = dev_path(p)
        if fp.is_file() or fp.is_symlink():
            fp.unlink()
    out()
elif cmd.startswith("pidof "):
    out(os.environ.get("FAKE_ADB_UI_PID", ""))
elif cmd.startswith("tail "):
    m = re.match(r"tail -n (\d+) (\S+)", cmd)
    if m:
        fp = dev_path(m.group(2))
        if fp.is_file():
            out("\n".join(fp.read_text().splitlines()[-int(m.group(1)):]))
    out()
elif cmd.startswith("echo ") and " > " in cmd:
    body, p = cmd[len("echo "):].split(" > ", 1)
    body = body.strip().strip("'\"")
    fp = dev_path(p.strip())
    fp.parent.mkdir(parents=True, exist_ok=True)
    fp.write_text(body + "\n")
    out()
else:
    out()  # setprop, chmod, killall, etc.
'''


class FakeDevice:
    def __init__(self, devices=("SERIAL1",), product="e3t_zv300",
                 firmware="29024", adb_path=None):
        self.tmp = tempfile.mkdtemp(prefix="odji-test-")
        self.root = Path(self.tmp) / "device"
        self.bin = Path(self.tmp) / "bin"
        self.root.mkdir()
        self.bin.mkdir()
        stub = self.bin / "adb"
        stub.write_text(FAKE_ADB)
        stub.chmod(0o755)
        self.env = dict(os.environ)
        self.env.update({
            "FAKE_ADB_ROOT": str(self.root),
            "FAKE_ADB_DEVICES": ",".join(devices),
            "FAKE_ADB_PRODUCT": product,
            "FAKE_ADB_FIRMWARE": firmware,
            "PATH": str(self.bin) + os.pathsep + os.environ.get("PATH", ""),
            "ODJI_ADB": str(stub),
        })

    def close(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def file(self, p: str) -> Path:
        return self.root / p.lstrip("/")

    def exists(self, p: str) -> bool:
        return self.file(p).exists()

    def read(self, p: str) -> str:
        return self.file(p).read_text() if self.file(p).is_file() else ""


def run(args, env, timeout=60):
    r = subprocess.run([sys.executable, str(CTL)] + args,
                       capture_output=True, text=True, env=env, timeout=timeout)
    try:
        data = json.loads(r.stdout)
    except json.JSONDecodeError:
        data = None
    return r.returncode, data, r.stdout, r.stderr


def load_module():
    spec = importlib.util.spec_from_file_location("odji_ctl_mod", CTL)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    sys.modules[spec.name] = mod  # dataclasses needs the module registered
    spec.loader.exec_module(mod)
    return mod


class ManifestTests(unittest.TestCase):
    def test_manifest_parses_and_is_consistent(self):
        mod = load_module()
        m = mod.load_manifest(MANIFEST)
        self.assertEqual(m.schema, 1)
        self.assertEqual(len(m.mods), 21)
        # every table key is the id, every dep exists
        for key, entry in m.mods.items():
            self.assertEqual(key, entry.id)
            for dep in entry.deps:
                self.assertIn(dep, m.mods)
        self.assertTrue(m.mods["resource-redirect"].default)
        self.assertEqual(m.mods["resource-redirect"].devices, ["n3", "g3"])
        self.assertIn("resource-redirect", m.defaults("n3"))
        self.assertEqual(m.mods["vendor-test"].installable, False)

    def test_mini_parser_matches_tomllib(self):
        try:
            import tomllib
        except ImportError:  # Python < 3.11
            self.skipTest("tomllib not available")
        mod = load_module()
        text = MANIFEST.read_text(encoding="utf-8")
        self.assertEqual(mod._mini_toml(text), tomllib.loads(text))

    def test_every_mod_path_exists(self):
        mod = load_module()
        m = mod.load_manifest(MANIFEST)
        for entry in m.mods.values():
            self.assertTrue((REPO / entry.path).is_dir(), entry.path)


class DeviceDetectionTests(unittest.TestCase):
    def setUp(self):
        self.devices = []

    def tearDown(self):
        for d in self.devices:
            d.close()

    def make(self, **kw):
        d = FakeDevice(**kw)
        self.devices.append(d)
        return d

    def test_zero_devices(self):
        d = self.make(devices=())
        rc, data, out, err = run(["status", "--json"], d.env)
        self.assertEqual(rc, 3)                      # EXIT_NO_DEVICE
        self.assertFalse(data["ok"])
        self.assertEqual(data["error"]["code"], 3)
        # list still works without a device (manifest-only view)
        rc, data, out, err = run(["list", "--json"], d.env)
        self.assertEqual(rc, 0)
        self.assertTrue(any("no adb device" in w for w in data["warnings"]))
        self.assertIsNone(data["device"])

    def test_one_device(self):
        d = self.make(devices=("SERIAL1",))
        rc, data, out, err = run(["status", "--json"], d.env)
        self.assertEqual(rc, 0, err)
        self.assertEqual(data["device"]["model"], "n3")
        self.assertEqual(data["device"]["serial"], "SERIAL")
        self.assertNotIn("SERIAL1", out)

    def test_two_devices_requires_serial(self):
        d = self.make(devices=("SERIAL1", "SERIAL2"))
        rc, data, out, err = run(["status", "--json"], d.env)
        self.assertEqual(rc, 3)
        self.assertIn("--serial", data["error"]["message"])
        rc, data, out, err = run(["status", "--json", "--serial", "SERIAL2"], d.env)
        self.assertEqual(rc, 0, err)
        self.assertEqual(data["device"]["serial"], "SERIAL")
        self.assertNotIn("SERIAL2", out)

    def test_unsupported_device(self):
        d = self.make(product="e3t_zv901")
        rc, data, out, err = run(["status", "--json"], d.env)
        self.assertEqual(rc, 4)                      # EXIT_UNSUPPORTED
        self.assertIn("unsupported device", data["error"]["message"])

    def test_g3_is_gated(self):
        d = self.make(product="e3t_zv902", firmware="32055")
        rc, data, out, err = run(["status", "--json"], d.env)
        self.assertEqual(rc, 4)
        self.assertIn("capability flag", data["error"]["message"])
        rc, data, out, err = run(["status", "--json", "--allow-g3"], d.env)
        self.assertEqual(rc, 0, err)
        self.assertEqual(data["device"]["model"], "g3")

    def test_unknown_mod_id(self):
        d = self.make()
        rc, data, out, err = run(["enable", "not-a-mod", "--json"], d.env)
        self.assertEqual(rc, 2)                      # EXIT_USAGE
        self.assertEqual(data["error"]["code"], 2)

    def test_doctor_without_adb_explains(self):
        d = self.make()
        env = dict(d.env)
        env["ODJI_ADB"] = str(Path(d.tmp) / "missing-adb")
        rc, data, out, err = run(["doctor", "--json"], env)
        self.assertEqual(rc, 3)
        check = next(c for c in data["data"]["checks"] if c["name"] == "adb binary")
        self.assertFalse(check["ok"])
        self.assertTrue(check["remedy"])


class StateTests(unittest.TestCase):
    def setUp(self):
        self.dev = FakeDevice()

    def tearDown(self):
        self.dev.close()

    def _apply(self):
        rc, data, out, err = run(["apply", "--apply", "--json"], self.dev.env)
        self.assertEqual(rc, 0, err)
        return data

    def test_dry_run_writes_nothing(self):
        rc, data, out, err = run(["apply", "--json"], self.dev.env)
        self.assertEqual(rc, 0, err)
        self.assertEqual(data["data"]["mode"], "dry-run")
        self.assertFalse(self.dev.exists("/data/local/tmp/odji/enabled"))
        self.assertFalse(self.dev.exists("/data/local/tmp/odji/mods.enabled"))

    def test_apply_writes_intent_and_markers(self):
        data = self._apply()
        self.assertEqual(data["data"]["mode"], "apply")
        intent = self.dev.read("/data/local/tmp/odji/mods.enabled").split()
        self.assertIn("resource-redirect", intent)
        self.assertIn("duml-probe", intent)
        self.assertIn("sdr-status", intent)
        self.assertTrue(self.dev.exists(
            "/data/local/tmp/odji/enabled/mod_resource-redirect.so"))
        self.assertTrue(self.dev.exists(
            "/data/local/tmp/odji/enabled/mod_duml-probe.so"))
        preload = self.dev.read("/data/local/tmp/odji/preload.list")
        self.assertTrue(preload.startswith("/vendor/libodji_loader.so"))
        self.assertIn("/vendor/mod_resource-redirect.so", preload)
        self.assertIn("/vendor/mod_duml-probe.so", preload)
        self.assertNotIn("mod_sdr-status.so", preload)  # hook, not preload

    def test_disable_then_enable(self):
        self._apply()
        rc, data, out, err = run(["disable", "duml-probe", "--apply", "--json"],
                                 self.dev.env)
        self.assertEqual(rc, 0, err)
        self.assertNotIn("duml-probe",
                         self.dev.read("/data/local/tmp/odji/mods.enabled"))
        self.assertFalse(self.dev.exists(
            "/data/local/tmp/odji/enabled/mod_duml-probe.so"))

        rc, data, out, err = run(["enable", "duml-probe", "--apply", "--json"],
                                 self.dev.env)
        self.assertEqual(rc, 0, err)
        self.assertIn("duml-probe",
                      self.dev.read("/data/local/tmp/odji/mods.enabled"))
        self.assertTrue(self.dev.exists(
            "/data/local/tmp/odji/enabled/mod_duml-probe.so"))

    def test_kill_switch_blocks_apply(self):
        disabled = self.dev.file("/data/local/tmp/odji/DISABLED")
        disabled.parent.mkdir(parents=True, exist_ok=True)
        disabled.touch()
        rc, data, out, err = run(["apply", "--apply", "--json"], self.dev.env)
        self.assertEqual(rc, 5)                      # EXIT_PARTIAL
        self.assertIn("kill switch", data["error"]["message"])

    def test_install_dry_run_lists_command(self):
        rc, data, out, err = run(["install", "duml-probe", "--json"], self.dev.env)
        self.assertEqual(rc, 0, err)
        self.assertEqual(data["data"]["mode"], "dry-run")
        self.assertIn("install_mods.py", " ".join(data["data"]["command"]))
        self.assertIn("--only", data["data"]["command"])

    def test_uninstall_dry_run_documents_inverse(self):
        rc, data, out, err = run(["uninstall", "capture", "--json"], self.dev.env)
        self.assertEqual(rc, 0, err)
        files = data["data"]["files"]
        self.assertTrue(any("rm -f" in f for f in files))

    def test_json_schema_is_stable(self):
        rc, data, out, err = run(["list", "--json"], self.dev.env)
        self.assertEqual(rc, 0, err)
        self.assertTrue({"ok", "command", "device", "warnings", "data"} <= set(data))
        self.assertEqual(data["command"], "list")
        self.assertIsInstance(data["warnings"], list)
        mod = data["data"]["mods"][0]
        required = {"id", "name", "type", "risk", "devices", "deps", "so",
                    "path", "installable", "needs_ui_restart", "host_helper",
                    "log", "supported", "installed", "enabled"}
        self.assertTrue(required <= set(mod))

        rc, data, out, err = run(["doctor", "--json"], self.dev.env)
        self.assertIn("checks", data["data"])
        for c in data["data"]["checks"]:
            self.assertEqual({"name", "ok", "detail", "remedy"} - set(c), set())


class AgentTests(unittest.TestCase):
    def test_agent_shell_syntax(self):
        r = subprocess.run(["sh", "-n", str(AGENT)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_agent_has_persist_markers_and_commands(self):
        text = AGENT.read_text()
        self.assertIn("# >>> odji-mods persist BEGIN", text)
        self.assertIn("# <<< odji-mods persist END", text)
        self.assertIn("uninstall-persist", text)
        self.assertIn("DISABLED", text)


if __name__ == "__main__":
    unittest.main(verbosity=2)
