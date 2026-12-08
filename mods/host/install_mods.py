#!/usr/bin/env python3
"""odji-mods host installer — pushes loader + mods to an ALREADY-ROOTED adb
device (Goggles 3 via toolya/adb_enable; Goggles N3 fw 0900 via E420Z chain,
findings/root-and-security/n3-root-and-persistence.md) and sets LD_PRELOAD for the UI process.

SAFETY:
  - --probe is READ-ONLY (device recon for the injection runbook).
  - DRY-RUN BY DEFAULT: without --yes --i-own-this-device it only prints the
    plan and touches nothing.
  - Refuses to run unless `adb shell id` reports uid 0 (root).
  - Writes only /vendor (flat files) and /data/local/tmp/odji on the device.
    Never /system, never partitions/OTP.
  - Own hardware only: --i-own-this-device is required and recorded in the
    on-device marker file.
  - Refuses to push x86-64 builds (host test artifacts) — the device is
    aarch64; build with `make docker` in mods/.

Injection mechanics (see findings/mods-and-ui/mod-framework-and-bionic.md):
  - LD_PRELOAD list = libodji_loader.so + every mod whose mod.json has
    "preload": true (currently resource-redirect — an interposing mod must
    be preloaded itself or it cannot re-bind libc calls).
  - Preload paths are the SAME flat paths the loader discovers mods at
    (/vendor/mod_<name>.so): glibc/bionic dedupe dlopen by path, so a
    different preload path would map the .so twice with two private states.
  - Session injection: stop the UI service, relaunch its exact binary from
    the root shell with LD_PRELOAD in the environment. Whether the process
    then works under SELinux domain u:r:su:s0 is a bench question (untested);
    if it fails, the fallback is `start <service>` (stock, no mods).

Usage:
  python3 mods/host/install_mods.py --probe            # read-only recon
  python3 mods/host/install_mods.py                    # dry run
  python3 mods/host/install_mods.py --yes --i-own-this-device
  python3 mods/host/install_mods.py --yes --i-own-this-device --no-restart
"""
import argparse
import os
import struct
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BUILD = os.path.join(REPO, "mods", "build")
# Defaults: flat files in /vendor root (see SECURITY.md). dji_services can
# create/overwrite root-level /vendor files but CANNOT mkdir /vendor/odji or
# /vendor/odji/mods. Mods and the loader live flat in /vendor:
#   /vendor/libodji_loader.so      the loader (LD_PRELOAD)
#   /vendor/mod_<id>.so            each mod (flat, discovered via ODJI_MODS_DIR=/vendor)
#   /data/local/tmp/odji/          state/logs (dji_services can read system_data_file)
DEV_ROOT = "/vendor"
DEV_STATE = "/data/local/tmp/odji"
LOADER_DST = "/vendor/libodji_loader.so"
MODS_DIR = "/vendor"          # flat mod directory; ODJI_MODS_DIR points here
# Mods that interpose a host symbol (open/openat, buzzer_*, push_frame) must
# be in LD_PRELOAD, not merely dlopen()ed by the loader.
INTERPOSING_MODS = {"display-hook", "sounds", "background", "input-guard"}
VENDOR_PUSH = os.path.join(REPO, "tools", "root", "vendor_push.py")


def set_roots(root, state):
    global DEV_ROOT, DEV_STATE, LOADER_DST, MODS_DIR
    DEV_ROOT, DEV_STATE = root, state
    LOADER_DST = f"{DEV_ROOT}/libodji_loader.so"
    MODS_DIR = DEV_ROOT

WARN = """
*** WARNING ***
This installs a loader that runs INSIDE the goggles' main UI process via
LD_PRELOAD and restarts that process. A bug can freeze or crash-loop the UI.
Mitigations present: crash guard (5 unclean boots/120 s -> DISABLED) and a
file kill switch ({state}/DISABLED). Power-cycling the goggles always recovers
if nothing else does. Use only on hardware you own. You accept all risk.
""".format(state=DEV_STATE)

EM_AARCH64 = 183
EM_X86_64 = 62


def adb_cmd(serial, transport=None):
    if transport:
        return ["adb", "-t", transport]
    return ["adb"] + (["-s", serial] if serial else [])


def adb(*args, serial=None, transport=None, check=True):
    cmd = adb_cmd(serial, transport) + list(args)
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    if check and r.returncode != 0:
        raise SystemExit(f"adb failed ({' '.join(cmd)}):\n{r.stdout}{r.stderr}")
    return r


def elf_machine(path):
    with open(path, "rb") as f:
        hdr = f.read(20)
    if hdr[:4] != b"\x7fELF":
        return None
    return struct.unpack("<H", hdr[18:20])[0]


def plan(build_dir):
    """(local src, device dst, note) items for the push + the LD_PRELOAD list.

    Mod binaries come from build_dir (mod_<id>.so, dashes -> underscores in
    the target name); descriptors come from mods/mods/<id>/mod.json. All
    files land FLAT in /vendor root (dji_services cannot mkdir subdirs). The
    LD_PRELOAD entries use the exact device paths — the loader scans
    ODJI_MODS_DIR=/vendor for *.so and skips its own libodji_loader.so, and
    the dynamic linker dedupes dlopen by path (two paths = two instances)."""
    items, preloads = [], []
    loader = os.path.join(build_dir, "libodji_loader.so")
    if os.path.exists(loader):
        items.append((loader, LOADER_DST, "loader"))
        preloads.append(LOADER_DST)
    mods_src = os.path.join(REPO, "mods", "mods")
    for mod in sorted(os.listdir(mods_src)):
        d = os.path.join(mods_src, mod)
        if not os.path.isdir(d):
            continue
        desc = os.path.join(d, "mod.json")
        if os.path.exists(desc):
            # mod.json is metadata only; it lives in state, not /vendor.
            items.append((desc, f"{DEV_STATE}/mod_{mod}.json", mod))
        so = os.path.join(build_dir, "mod_%s.so" % mod.replace("-", "_"))
        if os.path.exists(so):
            dst = f"{DEV_ROOT}/mod_{mod}.so"
            items.append((so, dst, mod))
            if mod in INTERPOSING_MODS:
                preloads.append(dst)
    return items, preloads


def check_arch(items):
    for src, _, _ in items:
        if not src.endswith(".so"):
            continue
        m = elf_machine(src)
        if m == EM_X86_64:
            raise SystemExit(f"refusing: {src} is x86-64 (host test build). "
                             "Device is aarch64 — build with `make docker` in mods/.")
        if m != EM_AARCH64:
            raise SystemExit(f"refusing: {src} is not an aarch64 ELF (e_machine={m})")


def probe(serial, transport=None):
    """Read-only recon: how is the UI process started? Feeds the injection
    notes (findings/mods-and-ui/mod-framework-and-bionic.md)."""
    def sh(*a):
        r = adb("shell", *a, serial=serial, transport=transport, check=False)
        return (r.stdout + r.stderr).strip()

    print("== odji-mods probe (read-only) ==")
    print("build:   " + sh("getprop ro.build.fingerprint"))
    print("modded:  " + sh("ls -la /vendor /data/local/tmp/odji 2>/dev/null"))
    pids = sh("pidof dji_glasses || ps -A | grep -iw dji_glasses")
    print("ui pids: " + pids)
    for pid in pids.split():
        if not pid.isdigit():
            continue
        print("-- pid " + pid)
        print("   exe:     " + sh("readlink /proc/%s/exe" % pid))
        print("   ppid:    " + sh("awk '/^PPid:/{print $2}' /proc/%s/status" % pid))
        print("   cmdline: " + sh("tr '\\0' ' ' < /proc/%s/cmdline" % pid))
        print("   context: " + sh("cat /proc/%s/attr/current 2>/dev/null" % pid))
        print("   preload: " + sh("tr '\\0' '\\n' < /proc/%s/environ 2>/dev/null"
                                    " | grep -i PRELOAD || true" % pid))

    print("init.svc (UI service name + state):")
    print(sh("getprop | grep -iE 'init\\.svc' | grep -iE 'glass|ui|gls' || true"))
    print("UI service definition in stock init rc (read-only look):")
    print(sh("grep -rn glasses /system/etc/init/*.rc 2>/dev/null | head -20 || true"))
    print("\nInterpretation:")
    print("- exe + ppid 1 + an init.svc.<name> => init-spawned: session injection =")
    print("  stop <name>, then relaunch <exe> from the root shell with LD_PRELOAD")
    print("  (SELinux domain becomes u:r:su:s0 — bench-test; fallback: start <name>).")
    print("- ppid != 1 => a script spawns it; find that script (it may live under")
    print("  /vendor or /data and be writable within our write scope).")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default=BUILD)
    ap.add_argument("--probe", action="store_true",
                    help="read-only device recon (implies dry run)")
    ap.add_argument("--yes", action="store_true",
                    help="actually push (still needs --i-own-this-device)")
    ap.add_argument("--i-own-this-device", action="store_true",
                    help="I own this device and accept all risk of modifying it")
    ap.add_argument("--no-restart", action="store_true",
                    help="push files but do not restart the UI process")
    ap.add_argument("--dev-root", default="/vendor",
                    help="device dir for loader + mods (flat files in /vendor "
                         "root; /vendor/odji subdirs cannot be created from "
                         "either su or dji_services)")
    ap.add_argument("--dev-state", default="/data/local/tmp/odji",
                    help="device state dir (loader.log, kill switch)")
    ap.add_argument("--serial", default=None, help="adb -s SERIAL")
    ap.add_argument("--transport", default=None,
                    help="adb -t TRANSPORT_ID (needed when several goggles "
                         "share the same adb serial)")
    args = ap.parse_args()

    set_roots(args.dev_root, args.dev_state)

    if args.probe:
        probe(args.serial, transport=args.transport)
        return 0

    print(WARN)
    items, preloads = plan(args.build_dir)
    if not items:
        raise SystemExit(f"no build artifacts in {args.build_dir} — "
                         "run `make` (or `make docker`) in mods/ first")
    check_arch(items)
    print("Plan:")
    for src, dst, note in items:
        print(f"  {src}  ->  {dst}   [{note}]")
    print("  LD_PRELOAD=" + " ".join(preloads))
    print("  then: mkdir -p %s; write marker; " % DEV_STATE
          + ("skip UI restart (--no-restart)" if args.no_restart else
             "stop UI service, relaunch binary with the LD_PRELOAD list"))

    if not (args.yes and args.i_own_this_device):
        print("\nDRY RUN ONLY. Re-run with --yes --i-own-this-device to execute.")
        return 0

    devs = adb("devices", serial=args.serial, transport=args.transport).stdout
    if devs.count("\tdevice") == 0:
        raise SystemExit("no adb device in 'device' state — enable adb first "
                         "(G3: toolya; N3 fw 0900: E420Z chain / boot-adb.sh)")
    idout = adb("shell", "id", serial=args.serial, transport=args.transport).stdout
    if "uid=0" not in idout:
        raise SystemExit(f"refusing: adb shell is not root ({idout.strip()!r})")

    def shell(*a):
        r = subprocess.run(adb_cmd(args.serial, args.transport) + ["shell", *a],
                           capture_output=True, text=True, timeout=60)
        if r.returncode != 0:
            raise SystemExit(f"remote command failed: {a}\n{r.stdout}{r.stderr}")
        return r.stdout

    # State dir only (dji_services can read system_data_file; /vendor root already
    # exists — no mkdir of /vendor subdirs is possible from either domain).
    shell("mkdir -p", DEV_STATE)
    for src, dst, note in items:
        print(f"pushing {note}: {src} -> {dst}")
        if dst.startswith("/vendor"):
            r = subprocess.run([sys.executable, VENDOR_PUSH, "--push", src, dst,
                                "--yes", "--i-own-this-device",
                                *(["--serial", args.serial] if args.serial else [])],
                               capture_output=True, text=True, timeout=180)
            if r.returncode != 0:
                raise SystemExit(f"vendor_push failed for {src} -> {dst}:\n{r.stdout}{r.stderr}")
            for line in r.stdout.strip().splitlines()[-3:]:
                if line.strip():
                    print(f"   {line}")
        else:
            adb("push", src, dst, serial=args.serial)
    # preload.list = the exact LD_PRELOAD list (flat /vendor paths), so
    # field_daemon.py re-injects with the same list this run verified.
    shell("echo", ":".join(preloads), ">", f"{DEV_STATE}/preload.list")
    shell("echo 'installed by odji-mods install_mods.py --i-own-this-device",
          "on $(date -u +%FT%TZ)' >", f"{DEV_STATE}/INSTALLED.txt")

    if not args.no_restart:
        svc = ""
        for line in shell("getprop").splitlines():
            if "init.svc." in line and "glass" in line.lower() and "[running]" in line:
                svc = line.split("init.svc.")[1].split(":")[0].strip()
                break
        pid = shell("pidof dji_glasses || true").strip()
        exe = ""
        if pid:
            exe = shell(f"readlink /proc/{pid}/exe || true").strip()
            shell(f"kill {pid} || true")
        if not exe:
            exe = "/system/bin/dji_glasses"
        print(f"relaunching {exe} with LD_PRELOAD={' '.join(preloads)} (session injection) ...")
        shell("ODJI_MODS_DIR=" + MODS_DIR,
              "LD_PRELOAD=" + " ".join(preloads),
              # trailing sleep: keep the adb session open a moment after
              # backgrounding (cheap insurance; captures nothing either way
              # — launch errors land in m1-launch.log)
              f"nohup {exe} -g -f >/dev/null 2>&1 & sleep 1")
        print(shell("sleep 2; ps -A 2>/dev/null | grep -i glasses || ps | grep -i glasses || true"))
        print("verify on-device: adb shell 'tail -20 %s/loader.log'" % DEV_STATE)
        print("if the UI did not come back: adb shell 'setprop ctl.start %s' "
              "(stock, no mods) or power-cycle" % (svc or "<service>"))
    print("done. kill switch: adb shell 'touch %s/DISABLED' + UI restart" % DEV_STATE)
    return 0


if __name__ == "__main__":
    sys.exit(main())
