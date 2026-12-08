# hdvt-channel — observe/seed the HdvtManager channel list

An odji-mod that runs inside `dji_glasses` and reads (and optionally seeds) the
in-memory channel list that the stock manual channel selector uses.

## Why

On N3 0900 the stock channel path is:

```
UI -> gs_modem_settings_set_channel_idx -> hdvt_set_channel
   -> HdvtManager::modemSetChannel(index)
        nf = list[index]                 (HdvtManager +0x4a/+0x4b)
        if (nf == 0) return -1001
        send 09/0D {01, nf} to peer 0x0e
```

The list is only filled by the die's `09/1B` push. Without a link it is empty,
so the manual selector has nothing to choose from. This mod makes the list
visible and lets us seed the static 5.8 GHz plan from track F, so the stock UI
path can be exercised (and the die's `09/0D` handler/role-gating tested) without
a host DUML session.

## Safety

- **Read-only by default.** Seeding requires an explicit command-file line.
- **Build gate:** seeding is refused unless `ro.build.version.incremental` is
  `29024` (fw 0900, the only build whose offsets are verified). On 1000+ the
  mod logs the list but stays read-only.
- Only the `HdvtManager` singleton's list area is written. No DUML frames, no
  TX, no `/system`, no partitions.
- The mod never calls a setter from its own thread. The user selects a channel
  in the stock UI, which calls `hdvt_set_channel` on the UI thread.
- The loader's crash guard and `DISABLED` kill switch still apply.

## Offsets (fw 0900, `libapp_util.so`)

| Field | Offset |
|---|---|
| band | `+0x1c` (u8) |
| bandwidth | `+0x1d` (u8) |
| count | `+0x4a` (u8) |
| list | `+0x4b`, 16 × `{nf u16, rssi u16}` |
| seq_id | `+0x168` (u16) |

Static basis: `HdvtManager::modemSetChannel` @`0x2fa5d0`,
`modemSdrSignalStrengthCb` @`0x2f1d50` (see
[`analysis/track-f-channel-list-2026-12-02.md`](../../../analysis/track-f-channel-list-2026-12-02.md)).

## Commands

Write to `/data/local/tmp/odji/hdvt-channel.cmd` (the host helper does this
atomically), then wait ≤ 1 s:

| Line | Effect |
|---|---|
| `list` / `dump` | log count, band, bw, every `{nf, rssi}` + the 17 `09/40` stats at `+0x28` |
| `get` / `vt` | call `modemGetVTConfig(true)` (`09/21`, read-only) and log the applied VT config |
| `seed58` | seed the static 5.8 GHz + HAM plan |
| `seed 2584,2619,2653` | seed up to 16 NFs (decimal or `0x…`) |
| `clear` | set count = 0 |

The applied VT config is read from `+0x1b` (mode), `+0x1c` (band), `+0x1d`
(bandwidth), `+0x1e` (nf), `+0x20` (dual), `+0x21` (racing) and logged whenever
the UI's own `09/21` callback changes it; `get` additionally asks the die for a
fresh `09/21`.

The `+0x28` array is the `09/40` per-channel stat block (`modemSdrChnlStatPush`,
17 × u16). It is logged on every change, so a linked drone's channel stats and
any energy on a manually selected channel are visible without host DUML.

Log: `/data/local/tmp/odji/hdvt-channel.log` (capped at 400 lines).

## Build

```sh
./build.sh          # NDK if present, else the existing opendji-mods-builder image
./test_host.sh      # x86-64 host test, no device
```

The device artifact is `../../build/mod_hdvt_channel.so` (aarch64, bionic).
The shared `mods/Makefile` now has the rule (added 2026-12-03), so
`make docker` / `make all` builds it with the rest. `make test-hdvt` runs the
host test.

## Install / use

```sh
# after the .so is in mods/build/:
python3 mods/host/install_mods.py --probe
python3 mods/host/install_mods.py --yes --i-own-this-device
# then, from the host:
python3 mods/host/hdvt_channel.py --tail
python3 mods/host/hdvt_channel.py --list --yes --i-own-this-device
python3 mods/host/hdvt_channel.py --seed58 --yes --i-own-this-device
```

`seed58` only changes the in-memory list; it does not send anything. Open the
stock manual channel selector and pick a seeded channel to send `09/0D` on the
UI thread.
