"""companion adapter — detect a closed-source third-party companion app.

Some goggle plugin ecosystems ship a desktop companion together with
server-delivered, device-locked plugins. This adapter only reports whether such
a companion is present on this host: it never starts, stops, redistributes or
bypasses anything, and it carries no vendor-specific paths or product names.

Status values:

  * `present` — a companion install was found on this host (detection only),
  * `unknown` — nothing found; scoped to this host, not to the hardware.
"""
from __future__ import annotations

import glob
import os
from pathlib import Path

EVIDENCE = "mods/host/README-manager.md"

HOST_PATTERNS = [
    "~/.config/*companion*",
    "~/.local/share/*companion*",
    "~/.*companion*",
    "artifacts/*/companion-*",
]


def _host_paths() -> list[str]:
    found: list[str] = []
    for pattern in HOST_PATTERNS:
        for hit in glob.glob(os.path.expanduser(pattern)):
            if Path(hit).exists() and hit not in found:
                found.append(hit)
    return found


def detect(probe) -> dict:
    host = _host_paths()
    if host:
        return {
            "name": "companion",
            "status": "present",
            "paths": host,
            "evidence": EVIDENCE,
            "note": ("companion detected on the host; its plugins are delivered "
                     "server-side and device-locked. No invocation and no bypass "
                     "in this tool."),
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
            "reason": "third-party plugins are server-delivered; no local invocation exists",
            "evidence": EVIDENCE}


def stop(probe) -> dict:
    return {"ok": False, "status": "unsupported",
            "reason": "nothing was started by this adapter",
            "evidence": EVIDENCE}
