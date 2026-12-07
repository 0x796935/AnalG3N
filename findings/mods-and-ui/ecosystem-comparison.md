# Ecosystem Comparison: Open Tools vs Proprietary Stack

Comparison of public open-source DJI Goggles 3 / N3 tools against proprietary companion Companion mechanics (verified against live checks and static RE of `companionexe`).

---

## 1. Open-Source Projects

| Project | Target | License | What It Provides |
|---|---|---|---|
| **E420Z** (`DJI-GOGGLE-N3-ADB-ROOT-SHELL-APP`) | Goggles N3 (`fw 0900`) | MIT + AGPL | `dji_blackbox` `19/31` RCE → ADB root, `sys_perf` hook chain, OMX `vc8000d -> extra_blending` PC video-in (`5572`), `libew_gls` menu slot map, `dmabuf` overlay SDK. |
| **toolya** (`grom-labs/toolya`) | Goggles 3 (`ZV902`) | AGPL-3.0 | Single-frame DUML session ADB-root enable (`0x1b`, `07/60..65`). |
| **natartos** (`grom-labs/natartos`) | Goggles 3 | AGPL-3.0 | Public `LD_PRELOAD` mod loader pattern (`enabled/<so>`, `/vendor` deployment). |
| **tinkerglass** | Goggles 3 | Open source | Non-destructive `/data` + `/vendor/tinkerglass` mod platform and PC Display mod (protobuf over USB `ff/54/03` / TCP `42420`). |
| **OpenDJI** (this repo) | Goggles N3 & G3 | **MIT** | Clean-room MIT loader & UI/SDR mods, standalone Python DUML client, safe partition backup/restore (`safe_restore`), and **internal Sparrow2 SDR + FM-CVBS stack**. |

---

## 2. Proprietary companion Companion (Static RE Findings)

Static analysis of `companion` and `0.1.25` revealed how the commercial closed-source tool operates:
- **Thin relay architecture:** The outer executable is a GUI shell embedding the actual DUML/DCS relay binary at offset `0x51691` (plus `libusb0.dll` at `0x2c269c`). It contains zero RF/SDR DSP code.
- **Installation path:** Uses DJI's own **DCS import** (`dji_config_store` `0x50/0x10`) to extract a server-delivered bundle into `/blackbox/upgrade/companion-upload-*`, executing a SHA-256-pinned root launcher.
- **Core evidence packet:** Validated at `0x14014b338` (`32–63` bytes, fixed magic `59 97 ?? ?? 80 00 AA`); payload is delivered server-side after account pairing.
- **Why OpenDJI does not use companion:** Device-locked proprietary binaries, paid per-plugin licensing, and account requirements conflict with OpenDJI's goal of 100% open-source, owner-controlled hardware access.
