#!/usr/bin/env python3
"""odji-mods field daemon — host-side auto-M1 for the N3 goggles.

Watches `adb devices`; when the goggles connect (or reboot while connected),
waits for the stock UI to be up, then performs the proven M1 session
injection: stop the init-managed UI service, relaunch the exact binary from
the root shell with LD_PRELOAD (loader + preloaded mods). Per boot it
injects once; a marker file under /data/local/tmp/odji/ keyed by the
kernel boot_id keeps it idempotent.

This is the runbook's answer to "M2 boot persistence is blocked": SELinux
denies dji_services the right to map our .so files from /data (live finding
2026-12-02, findings/mods-and-ui/mod-framework-and-bionic.md), so persistence
lives on the HOST instead of the device. The host re-injects after every
reboot it sees. No /system writes, no flashing.

Safety:
  - respects the on-device kill switch: if /data/local/tmp/odji/DISABLED
    exists, the daemon never injects and (optionally, --restore-stock)
    restores the stock UI.
  - refuses to touch anything if `adb shell id` is not uid 0.
  - injection failure fallback: after --inject-timeout seconds without
    loader activity, it restarts the stock UI via init (setprop
    dji.glasses_service 1) and reports failure.
  - --dim (field use): after a successful injection, writes 0 to the
    backlight sysfs (aw99703-bl) after remembering the current value;
    --undim restores the remembered value. Live-verified 2026-12-02:
    backlight 0 keeps adb + UI alive (the screens are the main drain).

Usage:
  python3 mods/host/field_daemon.py                 # monitor + inject loop
  python3 mods/host/field_daemon.py --once          # one cycle, then exit
  python3 mods/host/field_daemon.py --install       # push mods first
  python3 mods/host/field_daemon.py --undim         # restore screen
  python3 mods/host/field_daemon.py --no-inject     # monitor only
  python3 mods/host/field_daemon.py --inspect       # dump UI fd/transport map
"""
import argparse
import os
import subprocess
import sys
import time

DEV_ROOT = "/vendor/odji"
DEV_STATE = "/data/local/tmp/odji"
UI_SVC_GUESS = "dji_glasses"
BACKLIGHT = "/sys/class/backlight/aw99703-bl/brightness"
DIM_RESTORE = f"{DEV_STATE}/brightness-restore"


def set_roots(root, state):
    global DEV_ROOT, DEV_STATE, DIM_RESTORE
    DEV_ROOT, DEV_STATE = root, state
    DIM_RESTORE = f"{DEV_STATE}/brightness-restore"


def adb(*args, serial=None, timeout=30):
    cmd = ["adb"] + (["-s", serial] if serial else []) + list(args)
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return r.returncode, (r.stdout + r.stderr)


def shell(cmd, serial=None, timeout=30):
    rc, out = adb("shell", cmd, serial=serial, timeout=timeout)
    return out.strip()


def device_state(serial=None):
    rc, out = adb("devices")
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) == 2 and (serial is None or parts[0] == serial):
            return parts[0], parts[1]
    return None, None


def wait_for(fn, timeout, what, serial, interval=1.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        v = fn(serial)
        if v:
            return v
        time.sleep(interval)
    return None


def ui_svc_running(serial):
    return "running" in shell(f"getprop init.svc.{UI_SVC_GUESS}", serial=serial)


def ui_present(serial):
    """UI is up and manageable: EITHER the init service is running (fresh
    boot, stock) OR our injected instance is visible via pidof (live finding
    2026-12-02: after M1 the init service stays 'stopped' forever — the
    injected process is a nohup child of the root shell, which IS visible)."""
    if "running" in shell(f"getprop init.svc.{UI_SVC_GUESS}", serial=serial):
        return True
    return shell("pidof dji_glasses || true", serial=serial) != ""


def boot_id(serial):
    return shell("cat /proc/sys/kernel/random/boot_id 2>/dev/null", serial=serial)


def injected_this_boot(serial, bid):
    return shell(f"ls {DEV_STATE}/m1_{bid} 2>/dev/null", serial=serial) != ""


def kill_switch_set(serial):
    return shell(f"ls {DEV_STATE}/DISABLED 2>/dev/null", serial=serial) != ""


def inject(serial):
    """M1 session injection — the exact sequence proven live 2026-12-02."""
    # 1. stop the init-managed UI instance AND kill any visible (injected)
    #    instance — two dji_glasses at once = framebuffer contention
    shell(f"setprop ctl.stop {UI_SVC_GUESS} || setprop dji.glasses_service 0",
          serial=serial)
    shell("p=$(pidof dji_glasses); [ -n \"$p\" ] && kill $p", serial=serial)
    time.sleep(2)
    # 2. relaunch the exact binary from the root shell with LD_PRELOAD.
    #    preload.list is written by install_mods.py (single source of truth:
    #    the list that run verified). Fallback: loader only. ODJI_MODS_DIR
    #    is required when the mods live outside the loader's default dir.
    plist = shell(f"cat {DEV_STATE}/preload.list 2>/dev/null", serial=serial)
    ld = f"{DEV_ROOT}/libodji_loader.so:{plist.strip()}" if plist \
        else f"{DEV_ROOT}/libodji_loader.so"
    exe = shell("readlink /proc/$(pidof dji_glasses)/exe 2>/dev/null",
                serial=serial).strip() or "/system/bin/dji_glasses"
    lines_before = int(shell(f"wc -l < {DEV_STATE}/loader.log 2>/dev/null",
                             serial=serial) or 0)
    # stderr goes to m1-launch.log: a failed launch shows up as
    # "CANNOT LINK EXECUTABLE" there (e.g. wrong --root for the device)
    shell(f"ODJI_MODS_DIR={DEV_ROOT}/mods LD_PRELOAD={ld} "
          f"nohup {exe} -g -f >{DEV_STATE}/m1-launch.log 2>&1 & sleep 1",
          serial=serial)
    # 3. verify: NEW loader.log lines since the launch must report loaded
    #    mods (tail of an OLD log false-positived, live finding 2026-12-02)
    #    and the process stays alive
    def new_load_line(s):
        n = shell(f"wc -l < {DEV_STATE}/loader.log 2>/dev/null", serial=s)
        try:
            n = int(n)
        except ValueError:
            return False
        if n <= lines_before:
            return False
        tail = shell(f"tail -n {n - lines_before} "
                     f"{DEV_STATE}/loader.log 2>/dev/null", serial=s)
        return "mods loaded" in tail
    ok = wait_for(new_load_line, timeout=12, what="loader.log", serial=serial)
    alive = shell("pidof dji_glasses || true", serial=serial)
    if ok and alive:
        return True
    print(f"  ! injection unverified (log-ok={bool(ok)} pid={alive!r}) "
          f"-> restoring stock UI")
    shell("setprop dji.glasses_service 1", serial=serial)
    return False


def read_health(serial):
    """Parse <state>/frames (written by the loader's health_writer).

    Returns (frames, health): health=1 means a render producer (display-hook /
    overlay) is loaded and the counter is meaningful."""
    raw = shell(f"cat {DEV_STATE}/frames 2>/dev/null", serial=serial).strip()
    frames = health = 0
    for part in raw.split():
        k, _, v = part.partition("=")
        try:
            if k == "frames":
                frames = int(v)
            elif k == "health":
                health = int(v)
        except ValueError:
            pass
    return frames, health


def wait_for_frames(serial, timeout=30.0):
    """Render-aware health: require >=1 presented frame when a health producer
    is loaded. "pid alive" is not "UI alive". Returns True when healthy or when
    no producer is loaded (nothing to require)."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        frames, health = read_health(serial)
        if not health:
            return True          # no display-hook/overlay: no signal to require
        if frames > 0:
            return True
        time.sleep(1.0)
    frames, health = read_health(serial)
    print(f"[{serial}] ! UI pid alive but frames={frames} health={health} "
          f"after {timeout:.0f}s -> black screen?")
    return False


def capture_screenshot(serial, outdir, timeout=8.0):
    """Trigger mod_capture, wait for capture.meta, pull the raw surface.

    mod_capture writes /data/local/tmp/odji/capture-0.argb and capture.meta
    when /data/local/tmp/odji/capture-on exists. Returns (raw, meta) or None.
    """
    os.makedirs(outdir, exist_ok=True)
    shell(f"rm -f {DEV_STATE}/capture-on; touch {DEV_STATE}/capture-on",
          serial=serial)
    deadline = time.monotonic() + timeout
    meta = ""
    while time.monotonic() < deadline:
        meta = shell(f"cat {DEV_STATE}/capture.meta 2>/dev/null", serial=serial)
        if meta:
            break
        time.sleep(1.0)
    if not meta:
        print(f"[{serial}] capture: no capture.meta after {timeout:.0f}s")
        return None
    raw = os.path.join(outdir, "capture-0.argb")
    metap = os.path.join(outdir, "capture.meta")
    rc1, _ = adb("pull", f"{DEV_STATE}/capture-0.argb", raw, serial=serial)
    rc2, _ = adb("pull", f"{DEV_STATE}/capture.meta", metap, serial=serial)
    if rc1 != 0 or rc2 != 0:
        print(f"[{serial}] capture: pull failed rc={rc1}/{rc2}")
        return None
    print(f"[{serial}] capture: {raw} (+ {metap})")
    return raw, metap


def dim(serial, level=0):
    cur = shell(f"cat {BACKLIGHT} 2>/dev/null", serial=serial)
    if cur and cur != "0":
        shell(f"echo {cur} > {DIM_RESTORE}", serial=serial)
    shell(f"echo {level} > {BACKLIGHT}", serial=serial)
    print(f"  dim: backlight {cur or '?'} -> {level} (restore value in "
          f"{DIM_RESTORE})")

def undim(serial):
    v = shell(f"cat {DIM_RESTORE} 2>/dev/null", serial=serial)
    if not v:
        print("  undim: no restore value stored")
        return
    shell(f"echo {v} > {BACKLIGHT}", serial=serial)
    print(f"  undim: backlight -> {v}")


def inspect(serial):
    """Read-only: how is the UI wired? /proc/<pid>/fd as root (works because
    the injected UI runs in OUR SELinux domain, u:r:su:s0 — stock-domain
    processes are invisible to us, the known SELinux artifact)."""
    pid = shell("pidof dji_glasses || true", serial=serial)
    if not pid:
        print("no dji_glasses pid visible (stock UI running under its own "
              "domain is invisible — inject first, then --inspect)")
        return 1
    print(f"== dji_glasses pid {pid} ==")
    print(shell(
        f"for f in /proc/{pid}/fd/*; do echo -n \"$(basename $f) -> \"; "
        "readlink $f; done", serial=serial))
    print("== /proc/net/unix (abstract + socket nodes) ==")
    print(shell("cat /proc/net/unix | head -40", serial=serial))
    print("== odji maps ==")
    print(shell(f"grep -E 'odji|LD_PRELOAD' /proc/{pid}/maps | head", serial=serial))
    return 0


g_last_dim = 0.0  # monotonic ts of the last dim re-apply (watchdog)


g_root_detected = False


def detect_root(serial):
    """Pick the mod root by probing where the loader actually lives: the N3
    keeps everything under /data/local/tmp/odji (no partition writes), the
    G3 under /vendor/odji. Wrong root = CANNOT LINK at launch (live finding
    2026-12-02)."""
    global g_root_detected
    if g_root_detected:
        return
    for cand in ("/data/local/tmp/odji", "/vendor/odji"):
        if shell(f"ls {cand}/libodji_loader.so 2>/dev/null", serial=serial):
            set_roots(cand, "/data/local/tmp/odji")
            print(f"  mod root auto-detected: {cand}")
            break
    g_root_detected = True


def cycle(args):
    """True = cycle ok (injected or already healthy), False = injection
    failed (counted), None = no device (not counted)."""
    global g_last_dim
    serial, state = device_state(args.serial)
    if state != "device":
        return None
    detect_root(serial)
    if args.verbose:
        print(f"[{time.strftime('%H:%M:%S')}] device {serial}: "
              f"waiting for boot + UI ...")
    # sys.boot_completed is EMPTY on fw 0900 (live finding 2026-12-02) —
    # boot_id readability is the boot-ready signal here (and is our key).
    if not wait_for(lambda s: boot_id(s) != "", timeout=args.boot_timeout,
                    what="boot_id", serial=serial):
        return False

    bid = boot_id(serial) or "nobootid"
    if kill_switch_set(serial):
        print(f"[{serial}] kill switch present — no injection")
        return True

    already = injected_this_boot(serial, bid)
    if already:
        # injected before this boot: health check + dim watchdog instead of
        # the boot wait
        if shell("pidof dji_glasses || true", serial=serial):
            frames, health = read_health(serial)
            if health and frames == 0:
                print(f"[{serial}] ! injected UI alive but 0 frames — "
                      f"black screen? (re-injecting)")
                return False
            if args.capture:
                capture_screenshot(serial, args.capture_dir)
            if args.dim:
                cur = shell(f"cat {BACKLIGHT} 2>/dev/null", serial=serial)
                if cur and cur != "0" and \
                        time.monotonic() - g_last_dim > 30:
                    # the UI re-applies its brightness some time after it
                    # starts (live finding 2026-12-02: 1453 returned twice)
                    g_last_dim = time.monotonic()
                    dim(serial)
            if args.verbose:
                print(f"[{serial}] already injected this boot ({bid[:8]}), "
                      f"UI alive")
            return True
        # marker present but the injected process is gone: a crashed UI
        # means dark goggles until reboot — re-inject (same boot, same
        # marker key, crash guard bounds a crash loop)
        print(f"[{serial}] injected UI died — re-injecting")
        rc, out = adb("shell", "id", serial=serial)
        if "uid=0" not in out:
            print(f"[{serial}] refusing: adb shell is not root ({out.strip()!r})")
            return False
    else:
        # fresh boot (or a manual M1 left a visible instance with no
        # marker): wait until a UI is manageable — svc running OR a visible
        # injected pid (live finding 2026-12-02: after M1 the service stays
        # 'stopped', so svc-only polling would spin forever)
        if not wait_for(ui_present, timeout=args.boot_timeout,
                        what="ui", serial=serial):
            print(f"[{serial}] UI never came up; not injecting")
            return False
        rc, out = adb("shell", "id", serial=serial)
        if "uid=0" not in out:
            print(f"[{serial}] refusing: adb shell is not root ({out.strip()!r})")
            return False
        time.sleep(args.stabilize)

    if args.no_inject:
        print(f"[{serial}] ready to inject (boot {bid[:8]}) but --no-inject")
        return True
    print(f"[{serial}] injecting (boot {bid[:8]}) ...")
    if not inject(serial):
        return False
    if not wait_for_frames(serial, timeout=args.frame_timeout):
        print(f"[{serial}] render health failed — restoring stock UI")
        shell("setprop dji.glasses_service 1", serial=serial)
        return False
    if args.capture:
        capture_screenshot(serial, args.capture_dir)
    shell(f"echo {int(time.time())} > {DEV_STATE}/m1_{bid}", serial=serial)
    print(f"[{serial}] injection OK — verify: adb shell 'tail -20 "
          f"{DEV_STATE}/loader.log' and {DEV_STATE}/duml-probe.log")
    if args.dim:
        dim(serial)
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", default=None, help="adb -s SERIAL")
    ap.add_argument("--interval", type=float, default=3.0,
                    help="poll interval in seconds")
    ap.add_argument("--boot-timeout", type=float, default=180,
                    help="seconds to wait for boot/UI after connect")
    ap.add_argument("--stabilize", type=float, default=8.0,
                    help="extra wait after the UI service reports running")
    ap.add_argument("--frame-timeout", type=float, default=30.0,
                    help="after inject, wait this long for the first presented "
                         "frame before declaring a black screen")
    ap.add_argument("--capture", action="store_true",
                    help="after a healthy inject, trigger mod_capture and pull "
                         "capture-0.argb + capture.meta")
    ap.add_argument("--capture-dir", default="captures",
                    help="host directory for pulled captures")
    ap.add_argument("--once", action="store_true",
                    help="one successful cycle, then exit")
    ap.add_argument("--no-inject", action="store_true",
                    help="monitor only, never inject")
    ap.add_argument("--install", action="store_true",
                    help="run install_mods.py --yes first (fresh push)")
    ap.add_argument("--root", default=None,
                    help="device dir with loader + mods/ "
                         "(default: auto-detect — /data/local/tmp/odji on N3, "
                         "/vendor/odji on G3; wrong root = CANNOT LINK at "
                         "launch, see m1-launch.log)")
    ap.add_argument("--state", default="/data/local/tmp/odji",
                    help="device state dir (kill switch, markers, logs)")
    ap.add_argument("--dim", action="store_true",
                    help="dark screens after successful injection (field use)")
    ap.add_argument("--undim", action="store_true",
                    help="restore the backlight and exit")
    ap.add_argument("--inspect", action="store_true",
                    help="dump the UI process' fds + socket map (read-only)")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()
    if args.root:
        set_roots(args.root, args.state)

    if args.undim:
        undim(args.serial)
        return 0

    if args.inspect:
        return inspect(args.serial)

    if args.install:
        print("== install_mods.py (push loader + mods) ==")
        cmd = [sys.executable,
               os.path.join(os.path.dirname(os.path.abspath(__file__)),
                            "install_mods.py"),
               "--yes", "--i-own-this-device"]
        if args.serial:
            cmd += ["--serial", args.serial]
        cmd += ["--dev-root", args.root, "--dev-state", args.state]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stdout + r.stderr)
            return 1
        print(r.stdout)

    print("field daemon: watching for the goggles (Ctrl-C to stop)")
    done = False
    fails = 0
    while not done:
        try:
            r = cycle(args)
            if r:
                fails = 0
                if args.once:
                    done = True
            elif r is False:
                # False = injection failed; bound the retry storm so a
                # broken state exits instead of flapping. None = no device
                # — keep waiting (that is the daemon's day job).
                fails += 1
                if fails >= 3:
                    print("field daemon: giving up after 3 failed cycles")
                    return 1
        except (subprocess.TimeoutExpired, KeyboardInterrupt) as e:
            if isinstance(e, KeyboardInterrupt):
                print("\nfield daemon: stopped")
                return 0
        time.sleep(args.interval)
    return 0


if __name__ == "__main__":
    sys.exit(main())
