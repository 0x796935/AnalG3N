"""fpvos adapter — detect fpvOS/Kestrel artifacts and keep them out of the goggles.

fpvOS/Kestrel is open firmware/UI for *other* digital FPV devices (Caddx
Ascent, BETAFPV P1/VR04, Skyzone SteadyDigital), not for DJI Goggles N3/G3.
We borrowed UX patterns only (no GPL code). This adapter exists so the
manager can answer "is fpvOS here?" honestly and refuse to flash anything:

  * `not_applicable` — no fpvOS artifact on this host or device,
  * `present`        — a local checkout/artifact exists (detection only).

There is no invocation: applying fpvOS means flashing third-party firmware,
which AGENTS.md §1 forbids in this repo and which this tool never does.
"""
from __future__ import annotations

import os
from pathlib import Path

EVIDENCE = "analysis/fpvos-analogascention-ui-survey-2026-12-06.md"
HOST_CANDIDATES = [
    "references/fpvOS",
    "references/fpvos",
    "artifacts/fpvos",
    "~/fpvOS",
    "~/fpvos",
    "~/Kestrel",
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
            "name": "fpvos",
            "status": "present",
            "paths": host,
            "evidence": EVIDENCE,
            "note": ("local fpvOS/Kestrel artifact found; it targets other FPV "
                     "hardware and is not installed or flashed by this tool"),
        }
    return {
        "name": "fpvos",
        "status": "not_applicable",
        "paths": [],
        "evidence": EVIDENCE,
        "note": ("fpvOS targets Caddx/BETAFPV/Skyzone hardware, not DJI N3/G3; "
                 "no artifact found. Detection is scoped to this host."),
    }


def start(probe) -> dict:
    return {"ok": False, "status": "unsupported",
            "reason": "fpvOS is third-party firmware for other devices; flashing is out of scope",
            "evidence": EVIDENCE}


def stop(probe) -> dict:
    return {"ok": False, "status": "unsupported",
            "reason": "nothing was started by this adapter",
            "evidence": EVIDENCE}
