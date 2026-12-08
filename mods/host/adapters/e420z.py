"""e420z adapter — detect the E420Z N3 loader and expose its invocation.

The E420Z chain is how the N3 is rooted (fw 0900). It also ships an
LD_PRELOAD loader (`/vendor/n3mods.so`) with its own list file. This adapter
never installs, redistributes or reverse-engineers vendor binaries; it only:

  1. detects whether the loader and its list/log are already on the device,
  2. reports the exact, documented invocation, and
  3. can put the stock UI back (safe, no vendor dependency).

Why `start` is not executed here: n3mods must be launched from the
`dji_services` domain. Launching it from adb `su:s0` loses DCS/network (live
finding 2026-12-03, analysis/n3-domain-preserving-injection-2026-12-03.md).
The boot hook / blackbox RCE path is the only domain-preserving launcher; the
adapter therefore returns a manual command instead of silently breaking the
UI. `stop` is domain-independent and is executed with --apply.

Own hardware only. No account or device-lock bypass.
"""
from __future__ import annotations

N3MODS = "/vendor/n3mods.so"
LIST = "/data/local/tmp/n3mods.list"
LOG = "/data/local/tmp/n3mods.log"
BUZZER = "/vendor/buzzer_mute.so"
REDIRECT = "/vendor/resource_redirect.so"
UI = "/system/bin/dji_glasses"
EVIDENCE = "analysis/n3-domain-preserving-injection-2026-12-03.md"


def detect(probe) -> dict:
    paths = [p for p in (N3MODS, LIST, LOG, BUZZER, REDIRECT) if probe.exists(p)]
    if not probe.exists(N3MODS):
        return {
            "name": "e420z",
            "status": "absent",
            "paths": paths,
            "evidence": EVIDENCE,
            "note": "n3mods loader not found; nothing to invoke",
        }

    preload = [N3MODS]
    for extra in (BUZZER, REDIRECT):
        if probe.exists(extra):
            preload.append(extra)
    preload_arg = ":".join(preload)
    command = (
        "setprop dji.glasses_service 0; "
        "killall -9 dji_glasses 2>/dev/null; "
        "setsid /system/bin/sh -c "
        f"'exec env LD_PRELOAD={preload_arg} {UI} -g -f' "
        ">/data/local/tmp/n3mods-ui.log 2>&1 </dev/null &"
    )
    return {
        "name": "e420z",
        "status": "present",
        "paths": paths,
        "evidence": EVIDENCE,
        "note": ("separate LD_PRELOAD chain; start must come from dji_services "
                 "(boot hook / blackbox RCE), not adb su:s0"),
        "start": command,
        "stop": "killall -9 dji_glasses; setprop dji.glasses_service 1",
    }


def start(probe) -> dict:
    entry = detect(probe)
    if entry["status"] != "present":
        return {"ok": False, "status": entry["status"],
                "reason": entry["note"], "evidence": EVIDENCE}
    return {
        "ok": True,
        "status": "manual",
        "reason": ("refusing to launch from the current adb domain; run the "
                   "returned command from dji_services (boot hook / RCE)"),
        "command": entry["start"],
        "evidence": EVIDENCE,
    }


def stop(probe) -> dict:
    # Safe and domain-independent: kill the UI, let init start the stock one.
    if probe.apply:
        probe.run("killall -9 dji_glasses 2>/dev/null; setprop dji.glasses_service 1")
    return {
        "ok": True,
        "status": "applied" if probe.apply else "dry-run",
        "command": "killall -9 dji_glasses; setprop dji.glasses_service 1",
        "evidence": EVIDENCE,
    }
