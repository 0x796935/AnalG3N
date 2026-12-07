# duml — a small DUML v1 client for DJI Goggles N3

Dependency-light DUML client written for the Goggles N3 (`2ca3:0020`) in PC/OTG
mode, talking to the DUML pipe on interface MI4 (bulk OUT `0x04`, IN `0x85`).
Frame codec is pure stdlib; only the USB transport needs
[PyUSB](https://pypi.org/project/pyusb/) (1.3.1 tested).

**Read-only by policy.** The implemented queries are ones proven safe on this
device (get-version, identity XML pull, heartbeat probe, passive listening).
There is no session registration, no keepalive answering, no AMT
authentication, and `raw` needs both `--hex` and `--yes`. Never send firmware
update, format, erase or write commands through it.

## Running

```sh
cd tools/duml

# unit tests (no hardware, no pyusb needed)
python3 -m unittest discover -s tests -v

# codec selftest (also without hardware)
python3 -m duml selftest

# hardware commands (pyusb needed):
python3 -m duml identify --xml --drain 3
python3 -m duml version --target identity
python3 -m duml heartbeat
python3 -m duml listen 10
```

`python -m duml` must run from this directory (package layout) or with
`PYTHONPATH=tools/duml`. `--help` documents all flags, including `--source`
(our sender address, default `0x2a` = pc in the N3 MB route table) and
`--seq` (start sequence, default `0x2711` like the proven passes).

## What `identify` does

1. Sends `00/01` get-version to each target in the known-target map
   (`0xBC` identity module, `0x3C`, `0x1C`, `0x1F`, `0x5C`, `0x9C`) and prints
   the decoded model/firmware string or `E0`/timeout.
2. With `--xml`: pulls the firmware identity XML from `0xBC` via 24
   read-only `00/4F` chunk reads — the document with `formal=`, antirollback
   and enforce windows, module list (this N3: `01.00.1000`, module 2805
   `ZV300_E3T` v10.00.62.24).
3. With `--drain SECONDS`: passively prints device-initiated pushes (the
   device periodically asks `00/82` with its model + capability blob; this
   tool logs them but never answers them).

Every request/reply is printed as `TX <hex>` / `RX <hex>` lines for easy
protocol inspection and logging.

## Protocol notes (proven, not assumed)

```
[55][len_lo][len_hi][crc8][sender][receiver][seq u16 LE][type][set][id][payload][crc16 LE]
```

- `length` = **whole frame length** (sync + len bytes + crc8 + body + crc16);
  `len_hi` low bits carry bits 8–9, bits 2–7 are the version nibble (V1 = 1).
- `crc8` over the first 3 bytes: seed `0x77`, reflected poly `0x8c`.
- `crc16` over everything before it: seed `0x3692`, reflected poly `0x8408`.
- **`type` (cmd_type) is ONE byte** — third-party sheets saying u16 LE are
  wrong (proven against toolya's vector + live N3 replies). `0x40` = request
  wanting reply, `0xC0` = reply, `0x42`/`0xC2` pair = no-reply variants,
  `0x00` = push.
- Replies match by swapped sender/receiver, same seq, same (set, id).
- Payload layouts (live-verified, see payload.py docstrings): `00/01` =
  `[status][len][name NUL-padded][extra]`; `00/4F` chunks =
  `[status][size u32 LE][offset-from-END u32 LE][data]` — the reassembled
  3360-byte identity document is an `IM*H` firmware-signature blob followed
  by the `<dji>` XML; the `00/82` push payload is `"ZV300"` NUL-padded
  followed by a capability blob; errors are a single `0xE0` byte
  (unsupported, per DJI Onboard SDK naming).
- Wire tracing: the transport calls `on_wire(direction, bytes)` for every
  transfer; the CLI prints those as `TX <hex>` / `RX <hex>` lines, so any
  session log is a complete byte transcript.

Timeouts are bounded everywhere: `request()` polls with `read_slice_ms`
reads until its deadline (default 1 s) and returns `None`; the transport's
`read()` is always a single bounded `dev.read()` call.

## Layout

```
duml/frame.py      CRC8/16 + Frame encode/decode/decode_stream (stdlib only)
duml/payload.py    get-version / identity XML / 00-82 push decoders
duml/transport.py  MI4 USB transport (pyusb, lazy import, bounded reads)
duml/client.py     request/reply matching, get_version, identity_xml, drain
duml/cli.py        identify / version / heartbeat / listen / raw / selftest
tests/             unittest suite (no hardware; pins LIVE transcript bytes)
```

Related repo tools (not part of this package): `tools/root/adb_enable.py`
(session ADB enable scan, guarded), `tools/duml/exp_blackbox_rce.py` (N3 fw 0900
blackbox RCE client), `tools/duml/perma_root_fast.py` (sys_perf hook armer),
and `tools/root/die_status.py` (read-only Sparrow2 die status reader).
