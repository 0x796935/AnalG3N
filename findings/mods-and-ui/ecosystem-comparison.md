# Ecosystem Comparison: Open Tools for Goggles 3 / N3

What the public open-source projects provide, verified against their source and against
live checks on both goggles.

---

## Open-source projects

| Project | Target | License | What It Provides |
|---|---|---|---|
| **E420Z** (`DJI-GOGGLE-N3-ADB-ROOT-SHELL-APP`) | Goggles N3 (`fw 0900`) | MIT + AGPL | `dji_blackbox` `19/31` RCE → ADB root, `sys_perf` hook chain, OMX `vc8000d -> extra_blending` PC video-in (`5572`), `libew_gls` menu slot map, `dmabuf` overlay SDK. |
| **toolya** (`grom-labs/toolya`) | Goggles 3 (`ZV902`) | AGPL-3.0 | Single-frame DUML session ADB-root enable (`0x1b`, `07/60..65`). |
| **natartos** (`grom-labs/natartos`) | Goggles 3 | AGPL-3.0 | Public `LD_PRELOAD` mod loader pattern (`enabled/<so>`, `/vendor` deployment). |
| **tinkerglass** | Goggles 3 | Open source | Non-destructive `/data` + `/vendor/tinkerglass` mod platform and PC Display mod (protobuf over USB `ff/54/03` / TCP `42420`). |
| **OpenDJI** (this repo) | Goggles N3 & G3 | **MIT** | Clean-room MIT loader & UI/SDR mods, standalone Python DUML client, safe partition backup/restore (`safe_restore`), and **internal Sparrow2 SDR + FM-CVBS stack**. |

---

## Position on closed ecosystems

OpenDJI is MIT and owner-controlled end to end. It does not integrate device-locked,
account-gated plugin platforms, and it redistributes no vendor binaries: everything in this
repository is either original code or public protocol documentation, and mods run through
the loader described in `mods/README.md`.
