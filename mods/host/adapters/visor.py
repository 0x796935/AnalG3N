"""companion adapter — detect the (closed, server-delivered) companion companion.

companion (companion) is a desktop companion + paid, device-locked plugins
for Goggles 3/N3. The companion itself is a public download; the plugins are
delivered server-side. There is no on-device companion mechanism to invoke, and
this project explicitly does not redistribute vendor binaries, bypass
account checks, or bypass a device lock (AGENTS.md, mods/README.md).

So the adapter reports what it can prove locally:

  * `present` — a companion binary/config is on this host (detection only),
  * `absent`  — no companion found,
  * `unknown` — the mechanism is undocumented from our side; evidence path
                points at the static analysis.

It never starts or stops anything.
"""
from __future__ import annotations

import os
from pathlib import Path

EVIDENCE = "analysis/track-c-companion-companion-2026-12-02.md"
HOST_CANDIDATES = [
    "~/.config/technology.companion.companion",
    "~/.local/share/companion",
    "~/.companion",
    "artifacts/companion/companion-win.exe",
    "artifacts/companion/companion-mac.dmg",
]


def _host_paths() -> list[str]:
    found = []
    for raw in HOST_CANDIDATES:
        p = Path(os.path.expanduser(raw))
        if p.exists():
            found.append(str(p))
    return found


def detect(probe) -> dict:
    host = _host_paths()
    if host:
        return {
            "name": "companion",
            "status": "present",
            "paths": host,
            "evidence": EVIDENCE,
            "note": ("companion detected on the host; plugins are server-delivered "
                     "and device-locked. No invocation and no bypass in this tool."),
        }
    return {
        "name": "companion",
        "status": "unknown",
        "paths": [],
        "evidence": EVIDENCE,
        "note": ("no companion found on this host and no on-device mechanism is "
                 "documented; status is scoped to this check, not to the hardware"),
    }


def start(probe) -> dict:
    return {"ok": False, "status": "unsupported",
            "reason": "companion plugins are server-delivered; no local invocation exists",
            "evidence": EVIDENCE}


def stop(probe) -> dict:
    return {"ok": False, "status": "unsupported",
            "reason": "nothing was started by this adapter",
            "evidence": EVIDENCE}
