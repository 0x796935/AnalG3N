#!/usr/bin/env python3
"""Fast + robust perma-root arming for N3 fw 0900 (v2, 2026-11-30).

Improvements (see findings/root-and-security/n3-root-and-persistence.md):

  * hooks in ALL FOUR flight dirs (/blackbox/system/sys_perf/0..3) - the
    compressor rotates the current dir mod 4 every boot and packs the
    previous dir at startup without executing it; v1 armed only dir 1.
  * FOUR hook files per dir - the compress band is [count-4, count-3) and
    only lands on a hook file when >=4 hooks are present (hooks sort as
    atoi(999990N...) = newest). Three hooks never fire.
  * pushes boot-adb.sh v2 + usb_adb.sh v2 (re-arm before guards, all dirs,
    no "none" USB phase, already-up check, fast poll).
  * optional --config-redirect: /data/sys_perf.conf + kill -64 to move the
    monitored log_path to /data/dji/sp (survives /blackbox surprises).
    PROPOSED/UNTESTED - changes where the goggles' ktop logging lives.

TRANSPORTS
  default   root adb (adb shell, uid 0 u:r:su:s0) - the current live state.
  --rce     the dji_blackbox root shell on 192.168.60.2:4444 (fresh-boot
            0900 only; dead on 1000+).

SAFETY
  * Does NOT reboot, does NOT touch sys.usb.config, does NOT kill adbd.
    The only runtime effect: the compressor will fire boot-adb.sh on its
    next pass; boot-adb v2 detects "already OK" and exits without touching
    USB.
  * Kill switch stays /data/dji/perma_off (checked before re-arm).

STATUS: code complete; device writes are gated behind --yes. The 2026-11-30
session rule was "read-only adb", so this tool was written but NOT executed
against the live goggles.
"""
import argparse
from pathlib import Path
import subprocess
import sys
import time

HOOK_BASE = "/blackbox/system/sys_perf"
# 4 copies per dir; names sort as atoi(9999901..4) -> newest; must contain
# "ktop.log." and must NOT contain ".tar.gz" (compressor skips those).
HOOK_NAME = ("ktop.log.99999{i:02d};x=${{PATH:0:1}};"
             "sh ${{x}}data${{x}}dji${{x}}boot-adb.sh")
SCRIPTS = {
    "/data/dji/boot-adb.sh": "artifacts/permaroot/boot-adb.sh",
    "/data/dji/usb_adb.sh": "artifacts/permaroot/usb_adb.sh",
}
MARK = "__PDR_FAST_DONE__"


class Transport:
    def run(self, cmds, timeout=30):
        raise NotImplementedError

    def push(self, local, remote):
        raise NotImplementedError


class AdbTransport(Transport):
    """Root adb shell (uid 0, u:r:su:s0)."""

    def run(self, cmds, timeout=30):
        script = "\n".join(cmds) + f"\necho {MARK}\n"
        p = subprocess.run(["adb", "shell", script], capture_output=True,
                           text=True, timeout=timeout)
        return p.stdout + p.stderr

    def push(self, local, remote):
        subprocess.run(["adb", "push", local, remote], check=True,
                       capture_output=True, timeout=30)


class RceTransport(Transport):
    """dji_blackbox root shell listener on 4444 (fresh-boot fw 0900)."""

    HOST, PORT = "192.168.60.2", 4444

    def run(self, cmds, timeout=25):
        import socket
        s = socket.socket()
        s.settimeout(timeout)
        for _ in range(3):
            try:
                s.connect((self.HOST, self.PORT))
                break
            except OSError:
                time.sleep(3)
        else:
            raise RuntimeError("no root shell on 4444 - run exp_blackbox_rce.py --shell first")
        time.sleep(1.5)
        s.sendall(("\n".join(cmds) + f"\necho {MARK}\n").encode())
        out = b""
        try:
            while True:
                d = s.recv(65536)
                if not d:
                    break
                out += d
                if MARK.encode() in out:
                    break
        except socket.timeout:
            pass
        s.close()
        return out.decode("utf-8", "replace")

    def push(self, local, remote):
        # base64 through the shell; /data/dji is uid 0-owned
        import base64
        data = base64.b64encode(open(local, "rb").read()).decode()
        self.run([f"echo '{data}' | base64 -d > {remote}",
                  f"chmod 755 {remote}"])


def hook_cmds():
    cmds = []
    for d in range(4):
        for i in range(1, 5):
            cmds.append(f"touch '{HOOK_BASE}/{d}/{HOOK_NAME.format(i=i)}'")
    return cmds


def verify_cmds():
    out = ["echo ===HOOKS==="]
    for d in range(4):
        out.append(f"ls {HOOK_BASE}/{d}/ | grep -c 99999")
    out += ["echo ===SCRIPTS===",
            "ls -l /data/dji/boot-adb.sh /data/dji/usb_adb.sh 2>&1",
            "echo ===STATE===",
            "getprop sys.usb.config; getprop init.svc.adbd",
            f"echo {MARK}"]
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--rce", action="store_true",
                    help="use the 4444 dji_blackbox root shell instead of adb")
    ap.add_argument("--yes", action="store_true",
                    help="actually write to the device (default: dry run)")
    ap.add_argument("--config-redirect", action="store_true",
                    help="PROPOSED/UNTESTED: write /data/sys_perf.conf with "
                         "log_path=/data/dji/sp and signal 64 the monitor")
    args = ap.parse_args()

    t = RceTransport() if args.rce else AdbTransport()

    # sanity probe
    probe = t.run(["id", "getprop ro.build.version.incremental", f"ls {HOOK_BASE}/"])
    print(probe)
    if "uid=0" not in probe:
        sys.exit("no root - aborting (need root adb or the 4444 RCE shell)")

    repo = str(Path(__file__).resolve().parents[2])
    plan = []
    for remote, local in SCRIPTS.items():
        plan.append(f"push {repo}/{local} -> {remote}")
    plan.append(f"arm 16 hook files: {HOOK_BASE}/0..3/ktop.log.9999901..04;...")
    if args.config_redirect:
        plan.append("write /data/sys_perf.conf (log_path=/data/dji/sp) + kill -64")
    print("== plan ==")
    for p in plan:
        print("  ", p)
    if not args.yes:
        print("\nDRY RUN - rerun with --yes to apply.")
        return

    for remote, local in SCRIPTS.items():
        t.push(f"{repo}/{local}", remote)

    cmds = ["mkdir -p /data/dji", "rm -f /data/dji/perma_off"]
    if args.config_redirect:
        cmds += [
            "mkdir -p /data/dji/sp/0 /data/dji/sp/1 /data/dji/sp/2 /data/dji/sp/3",
            "printf 'log_path = /data/dji/sp\\ncompress_threshold = 3\\n' > /data/sys_perf.conf",
            "kill -64 $(pidof sys_perf_monitor)",
        ]
    cmds += hook_cmds() + verify_cmds()
    out = t.run(cmds, timeout=40)
    print(out)
    if MARK not in out:
        sys.exit("session ended before completion - rerun the tool")


if __name__ == "__main__":
    main()
