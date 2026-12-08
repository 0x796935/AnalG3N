# odji-mods manager — one control plane for list / enable / install / start

Status: **host-side implementation + unit tests pass; the manager itself is
UNVERIFIED on hardware as a whole.** Read-only commands (`list`, `doctor`,
`adapters`, `apply --dry-run`) were exercised against a live N3 (fw 0900
`e3t_zv300`, build 29024) on 2026-12-06. No write command was run as part of
that check. See [bench steps](#n3-bench-steps) for the exact sequence that
turns this from “tested in a fake adb” into “proven on the goggles”.

Files:

| File | Role |
|---|---|
| [`../manifest.toml`](../manifest.toml) | single source of truth: one entry per mod |
| [`odji_ctl.py`](odji_ctl.py) | CLI, device detection, reconcile, install, logs, adapters |
| [`odji_tui.py`](odji_tui.py) | curses UI (falls back to text) |
| [`../device/odji_agent.sh`](../device/odji_agent.sh) | on-device reconcile/start/stop + opt-in boot hook |
| [`adapters/`](adapters/) | `e420z`, `companion`, `fpvos` detection/invocation only |
| [`../tests/test_odji_ctl.py`](../tests/test_odji_ctl.py) | offline tests with a fake `adb` |

## Why a manager

The mod sources and the loader already exist. What was missing was a single
place that answers: *which mods exist, which are on, which are installed, how
do I install one, how do I start the UI with them, and how do I get stock
back?* `install_mods.py`, `mod_toggle.py`, `field_daemon.py` and the boot
script each do one slice; `odji_ctl.py` composes them without rewriting them.

Design rules:

- **Python 3 stdlib only.** `tomllib` on ≥ 3.11, a deliberately small TOML
  parser otherwise. No pip, no network at runtime.
- **Dry run is the default.** Every mutating command prints the plan and
  writes nothing until `--apply` is given.
- **No guessing which device.** 0 or > 1 devices in `device` state is an
  error unless `--serial` is passed.
- **Serial numbers never leave the tool.** Output says `SERIAL`; the real
  serial is only used in the adb command line.
- **Every write has an inverse.** The kill switch plus `stop` restore stock;
  `install-persist` has `uninstall-persist`; `install` has `uninstall`.

## Layout on the device

```
/vendor/libodji_loader.so              loader (LD_PRELOAD)
/vendor/mod_<id>.so                    one flat file per installed mod
/data/local/tmp/odji/
  mods.enabled                         user intent, one id per line
  mods.index                           id -> device .so + preload/target map
  enabled/<so>                         loader filter (absent dir = load all)
  preload.list                         exact LD_PRELOAD list
  preload.<exe>.list                   per-process list (e.g. dji_sys)
  DISABLED                            kill switch: present => stock UI
  loader.log, <mod>.log, frames        logs + render health
  odji_agent.sh                        agent (pushed by start/install-persist)
```

Why `/vendor` and not `/data` for the `.so` files: mods that must run inside
`dji_services` cannot `dlopen` a `.so` from `/data` (SELinux `CANNOT LINK`);
the flat `/vendor` surface is the proven one. `/data/local/tmp/odji` holds
state and logs only. This is the same split as `install_mods.py`, not a new
one.

`/vendor/odji/` **cannot** be created from `su` or `dji_services` (live
finding 2026-12-05), so the manager uses flat `/vendor` files.

## Quick start (desktop, USB)

```bash
# read-only, works with no device attached:
python3 mods/host/odji_ctl.py list
python3 mods/host/odji_ctl.py list --json | python3 -m json.tool

# with one rooted N3 attached:
python3 mods/host/odji_ctl.py doctor
python3 mods/host/odji_ctl.py status
python3 mods/host/odji_ctl.py apply --dry-run

# after `make docker` in mods/ produced mods/build:
python3 mods/host/odji_ctl.py install duml-probe          # dry run
python3 mods/host/odji_ctl.py install duml-probe --apply
python3 mods/host/odji_ctl.py enable duml-probe --apply
python3 mods/host/odji_ctl.py apply --apply
python3 mods/host/odji_ctl.py start --apply
python3 mods/host/odji_ctl.py logs --lines 40
python3 mods/host/odji_ctl.py stop --apply                 # back to stock

# curses UI:
python3 mods/host/odji_tui.py
```

`Goggles 3` is behind two locks: the manifest `[capabilities] g3 = false` and
the explicit `--allow-g3` / `ODJI_ALLOW_G3=1`. Do not set either until the G3
bench in the analysis doc is done.

## Commands

| Command | Reads/writes | Notes |
|---|---|---|
| `list` | read-only, works with no device | manifest + optional device state |
| `status` | read-only, needs device | kill switch, loader, intent, markers, pid |
| `doctor` | read-only | explains missing adb, non-root, missing loader, empty build |
| `enable <id>` | dry run by default | adds the id to `mods.enabled` + marker |
| `disable <id>` | dry run by default | removes it from intent + marker |
| `install <id>` | dry run by default | pushes loader + `mod_<id>.so` via `install_mods.py --only` |
| `uninstall <id>` | dry run by default | removes `.so`, `mod_<id>.json`, marker |
| `apply` | dry run by default | reconciles markers/intent/index/preload to intent |
| `start` | dry run by default | pushes the agent, starts UI with `LD_PRELOAD`, verifies `loader.log` |
| `stop` | dry run by default | kill switch + stock UI (inverse: `start --apply --clear-kill-switch`) |
| `logs [--mod id]` | read-only | `tail` of loader or one mod log; `--follow` |
| `adapters [e420z\|companion\|fpvos]` | detection only | `--start`/`--stop` only where meaningful |
| `install-persist` | dry run by default | appends one delimited block to `/data/dji/boot-adb.sh` |
| `uninstall-persist` | dry run by default | removes exactly that block |

Every command accepts `--json`. The success envelope is stable:

```json
{
  "ok": true,
  "command": "list",
  "device": null,
  "warnings": [],
  "data": {}
}
```

Errors add an `error` object with `code`, `message` and `detail`; exit codes
are `0` ok, `2` usage, `3` no device, `4` unsupported device, `5` partial
failure.

### `enable` vs `apply`

`enable`/`disable` change intent **and** reconcile the device in one go (with
`--apply`). `apply` is the idempotent “make the device match intent” command
you can run after an install, a reboot, or by hand. Both are safe to repeat.

The loader's rule is: **if `enabled/` exists, only names with a marker load**.
The manager always creates `enabled/` and touches exactly the desired
`mod_<id>.so` names, so stale legacy files (`buzzer_mute.so`, `capture.so`, …)
do not load by accident. Removing the directory restores “load everything”,
which is why `stop` uses the kill switch instead.

### `install` and build artifacts

`install <id>` runs:

```
python3 mods/host/install_mods.py --only <id> --no-restart \
  --yes --i-own-this-device --dev-root /vendor --dev-state /data/local/tmp/odji
```

`--only` is additive and still pushes the loader. The push itself is the
two-domain procedure in [`../../tools/vendor_push.py`](../../tools/vendor_push.py)
(`su` remounts, `dji_services` writes, `su` verifies and remounts ro). A dry
run with an empty `mods/build` lists the files and warns; `--apply` refuses.

### `start` and the domain caveat

Starting the UI from adb `su:s0` gives a working process but loses DCS and the
network (live finding 2026-12-03). `start` therefore:

1. reconciles markers/preload,
2. refuses if `DISABLED` is present (`--clear-kill-switch` removes it first),
3. sets `dji.glasses_service=0`, kills the old UI, launches
   `dji_glasses -g -f` with `LD_PRELOAD`,
4. verifies a pid **and** that `loader.log` grew; otherwise it rolls back
   (kill, `DISABLED`, stock UI).

It prints a warning that plain adb is not domain-preserving. The
domain-preserving path is the boot hook or the blackbox RCE
([`dji_sys-inject.md`](dji_sys-inject.md),
[`../../analysis/n3-domain-preserving-injection-2026-12-03.md`](../../analysis/n3-domain-preserving-injection-2026-12-03.md)).

## On-device agent

[`../device/odji_agent.sh`](../device/odji_agent.sh) is `sh`-only and uses
toybox tools present on the N3. Commands: `status`, `reconcile`, `start`,
`stop`, `boot`, `install-persist`, `uninstall-persist`.

- `reconcile` maps `mods.enabled` ids through `mods.index` to `mod_*.so`
  names, creates/removes `enabled/` markers, and writes `preload.list` and
  `preload.dji_sys.list`. It is idempotent (writes only on change).
- `DISABLED` wins over everything: markers are cleared and the stock UI is
  requested.
- `start` preflights every preload path, launches from the current domain,
  and verifies the loader log. On failure it kills the launch, writes
  `DISABLED`, and sets `dji.glasses_service=1` so the goggles come back stock.
- `boot` runs at most once per `boot_id` (`agent.boot-id`), and skips entirely
  if `persist-off` exists or there is no intent file.

### Boot hook: exactly what `install-persist` writes

It appends this block to `/data/dji/boot-adb.sh` (the already-proven perma-root
primitive; the manager never creates it):

```sh
# >>> odji-mods persist BEGIN (managed by odji_ctl.py install-persist)
# One self-healing start per boot; respects DISABLED and persist-off.
# Remove with: odji_ctl.py uninstall-persist --apply
if [ -f /data/local/tmp/odji/odji_agent.sh ] && [ ! -f /data/local/tmp/odji/persist-off ]; then
  ODJI_STATE_DIR=/data/local/tmp/odji ODJI_MODS_DIR=/vendor ODJI_LOADER=/vendor/libodji_loader.so \
    sh /data/local/tmp/odji/odji_agent.sh boot >> /data/local/tmp/odji/agent.log 2>&1
fi
# <<< odji-mods persist END
```

Before the first edit it copies `/data/dji/boot-adb.sh` to
`/data/dji/boot-adb.sh.odji-manager-bak` (if that backup does not exist). It
runs `sh -n` on the edited file and leaves the original untouched if the
syntax check fails. `uninstall-persist` removes only the delimited block
(inclusive) and re-checks `sh -n`.

Runtime kill without uninstalling: `touch /data/local/tmp/odji/persist-off`.
Inverse: remove that file.

## Adapters

Adapters only detect and describe; no vendor binaries, no redistribution, no
account/device-lock bypass.

| Adapter | Detects | Invocation |
|---|---|---|
| `e420z` | `/vendor/n3mods.so`, `n3mods.list`, logs, buzzer/redirect libs | reports the exact `LD_PRELOAD` command; refuses to run it from `su` because it must come from `dji_services`; `--stop` restores stock |
| `companion` | local companion companion (`~/.config/...`, `artifacts/companion/...`) | none: plugins are server-delivered and device-locked; status is `unknown` with an evidence path |
| `fpvos` | local fpvOS/Kestrel checkout | none: other hardware; flashing is out of scope. `not_applicable` unless an artifact exists |

`status=unknown`/`not_applicable` is scoped to the check on this host and
date, not a claim about the hardware (AGENTS.md §1.2).

## Verified vs unverified (2026-12-06)

Verified here:

- `list --json` with no device, one device, and two devices (`--serial`).
- `doctor` explains missing adb, non-root, missing loader, empty build.
- dry-run vs `--apply` against a fake `adb` that persists a fake filesystem.
- unknown mod id (exit 2), unsupported model (exit 4), G3 gate (exit 4 until
  `--allow-g3`), kill switch (exit 5).
- JSON envelope/shape and serial masking.
- real N3 read-only output: `list`, `doctor`, `adapters`, `apply --dry-run`.
- agent passes `sh -n` and contains the documented persist block.

**UNVERIFIED / needs the bench:**

- `install --apply` (empty `mods/build` in this checkout; the two-domain push
  is separately proven, but not through this wrapper).
- `apply --apply` / `enable --apply` / `disable --apply` on hardware.
- `start --apply` from `su` (expected DCS loss; the in-process check only
  proves pid + loader log).
- `install-persist --apply` + a real power-cycle; `uninstall-persist --apply`.
- Goggles 3 anything.
- The e420z `--start` path (deliberately manual).
- TUI on a real 80x24 terminal (only the text fallback ran here).

## N3 bench steps

Prereqs: one N3 on fw 0900, root adb (E420Z chain), `mods/build` populated
(`make docker` in `mods/`), and a USB power-cycle available (adb reboot is
not available from `su`).

```bash
cd OpenDJI
python3 mods/host/odji_ctl.py doctor                 # expect 10/10 or a clear fix
python3 mods/host/odji_ctl.py apply --dry-run        # read the plan
python3 mods/host/odji_ctl.py apply --apply          # /data only
python3 mods/host/odji_ctl.py status                 # intent + markers + preload
python3 mods/host/odji_ctl.py install duml-probe --apply
python3 mods/host/odji_ctl.py logs --mod duml-probe --lines 20
```

Then start in a domain-preserving way and check the UI:

```bash
# session (expect the DCS warning) OR the boot hook below
python3 mods/host/odji_ctl.py start --apply
python3 mods/host/odji_ctl.py logs --lines 40
adb shell cat /data/local/tmp/odji/frames             # frames=<n> health=<0|1>
```

Rollback:

```bash
python3 mods/host/odji_ctl.py stop --apply            # DISABLED + stock UI
python3 mods/host/odji_ctl.py stop --apply --json | grep -i inverse
```

Persistence (only after the session start works):

```bash
python3 mods/host/odji_ctl.py install-persist --apply
# read the block it printed, then power-cycle the goggles (not adb reboot)
adb shell cat /data/local/tmp/odji/agent.log
python3 mods/host/odji_ctl.py uninstall-persist --apply
```

Record each result in `FINDINGS_LOG.md`; a step that fails is scoped to
method/device/fw/date, not a permanent wall.

## Troubleshooting

| Symptom | Check / fix |
|---|---|
| `no adb device in 'device' state` | cable, `adb devices`, authorize; Termux: grant USB permission |
| `2 adb devices … pass --serial` | unplug the other device or pass `--serial` (serials are masked in output) |
| `unsupported device` | `getprop ro.product.device` must be `e3t_zv300` (N3) / `e3t_zv902` (G3) |
| `Goggles 3 support is behind a capability flag` | expected; bench first, then `--allow-g3` |
| `adb shell is not root` | re-run the E420Z root chain; mods need uid 0 |
| `build artifact missing` | `make docker` in `mods/` |
| `DISABLED kill switch is present` | `odji_ctl.py stop` did its job; remove it explicitly with `start --apply --clear-kill-switch` |
| UI lost DCS/network | started from `su`; use the boot hook / blackbox RCE |
| `preload.dji_sys.list` missing | only written when a `target = "dji_sys"` mod is enabled |

## Tests

```bash
python3 -m unittest discover -s mods/tests -p 'test_odji_ctl.py' -v
# or, if pytest is installed:
python3 -m pytest mods/tests/test_odji_ctl.py -q
```

The fake `adb` is a Python script in a temp dir; it implements only the
commands the manager uses and stores device files under a temp root. No real
device, no network, no writes outside `/tmp`.
