# safe-restore — Verified Backup & Recovery for DJI Goggles N3 / G3 (E3T)

The goggles have **no recovery partition**, and the highest-risk brick vectors
are `mmcblk0boot0`/`boot1` (LK+TOS, 4 MiB outside GPT), `env` (A/B slot state,
UNR0-KV 16 MiB), and the `system`/`vendor` A/B slots (see
[bootchain-ab-and-recovery.md](../../findings/root-and-security/bootchain-ab-and-recovery.md)).
`safe_restore.py` provides (1) read-only, double-verified partition backups and
(2) multi-gated restores designed to prevent accidental bricks.

> **Status:** `safe_restore.py` + `selftest` and `rescue_die.py` are implemented
> and verified offline (`selftest`). Take a full backup before writing any
> partition, and perform your first live restore with care.

## Usage (host PC, root ADB connected)

```bash
# 1. BACKUP — read-only, always safe to run (double-verified: stream + re-read sha256)
python3 tools/safe-restore/safe_restore.py backup --out ~/goggles-backup

# 2. VERIFY — check backup integrity (add --live to compare against device)
python3 tools/safe-restore/safe_restore.py verify ~/goggles-backup

# 3. RESTORE — multi-gated partition write (dry-run unless --write is passed)
python3 tools/safe-restore/safe_restore.py restore ~/goggles-backup --partitions vendor_2 --write

# 4. SELFTEST — fully offline, no device required (exercises all 9 gates)
python3 tools/safe-restore/safe_restore.py selftest

# 5. RESCUE-DIE — scripted BootROM -> LK rescue confirmation for Sparrow2
python3 tools/safe-restore/rescue_die.py --dry-run
```

## Safety Gates (restore refuses unless ALL pass)

| Gate | Rule |
|---|---|
| G1 | `--write` is required (default is dry-run) |
| G2 | Image SHA-256 matches `manifest.json` |
| G3 | Image size equals live partition size |
| G4 | Partition exists on the device with matching size (SKU/model guard) |
| G5 | **Target is NOT the active running slot** (cmdline `slot_suffix`); `--allow-active-slot` overrides (brick risk) |
| G6 | `boot0`/`boot1` (LK+TOS) require `--allow-bootloader` (see [SECURITY.md](../../SECURITY.md)) |
| G7 | `env` (A/B slot state) requires `--allow-env` (corrupt `env` causes wrong slot/brick) |
| G8 | `rpmb` is always refused |
| G9 | Target must not be mounted `rw` |

After each write, the partition is read back and hashed against `manifest.json`;
on mismatch it retries once, and if verification still fails it prints
**`DO NOT REBOOT`**.

## Recovery Paths from a Brick (scoped)

| Scenario | Recovery path | Status |
|---|---|---|
| **Sparrow2 die in bootloop / empty** | BootROM path is proven: `gpio0` pulse → `2ca3:0040` → `brload bootarea.img` (usbfs-only, `sdr/die-usb/die_probe`) → LK fastboot → stock `flash:modem-sparrow-*` (or `setprop dji.sdrs_agent_service 1`) | ✅ live-verified (`findings/sdr/sparrow2-architecture.md`) |
| **AP in bootloop after `system`/`vendor` write** | Switch to inactive slot: `EXT_CSD[179]` via `MMC_IOC_CMD` on main eMMC node + `env` slots (`env` write is SELinux domain-gated) | ⚠️ mechanism verified statically/live, not exercised as live rescue |
| **`boot0` OR `boot1` corrupt** | Restore from backup requires G6; if **both** `boot0` and `boot1` die, no recovery exists (BootROM rescue applies only to the Sparrow2 die, not the AP) | ❌ untested; take a backup first |
| **`env` corrupt** | UNR0-KV stores dual copies at `@0x0` and `@0x800000` (one copy may survive); otherwise G7 restore | ⚠️ partial |

## What Is NOT Covered

- `mmcblk0rpmb` — write-once hardware, always refused (G8).
- Filesystem-level repairs inside an image (works at raw block level).
- Serial numbers / OTP — never read by this tool; `manifest.json` stores only
  partition names, sizes, and SHA-256 hashes.
