# DUML v1, DUSS Routing, `duss_event_shell` & USB Composition

Reference protocol architecture for DJI Goggles N3 (`ZV300`) and Goggles 3 (`ZV902`), derived from live captures and `libduml_frwk.so` / `dji.json`.

---

## 1. DUML v1 Framing & Multiprotocol Demux ✅

Validated against live N3/G3 replies and unit-tested in [`tools/duml/duml/frame.py`](../../tools/duml/duml/frame.py):

```text
[0]      0x55                  Sync byte
[1..2]   length (u16 LE)       byte1 | ((byte2 & 0x03) << 8) — full frame len (incl. sync + CRC16)
                               byte2 bits 2..7 = version nibble (V1 = 0x04)
[3]      crc8                  over bytes[0:3] (seed 0x77, reflected poly 0x8c)
[4]      sender   (pack-id)    8-bit packed address
[5]      receiver (pack-id)    8-bit packed address
[6..7]   seq      (u16 LE)     sequence number
[8]      cmd_type (1 byte!)    0x40=REQ_ACK, 0xC0=RSP, 0x42=NO_ACK, 0xC2=NO_ACK_RSP, 0x00=PUSH
[9]      cmd_set
[10]     cmd_id
[11..]   payload               optional; if (cmd_type & 0x0f) == 3, XOR-encrypted with seq
[..]     crc16    (u16 LE)    over all preceding bytes (seed 0x3692, reflected poly 0x8408)
```

- **Max frame length:** `1023 B` (V1 cap).
- **Multiprotocol byte-stream demux (`libduml_frwk.so`):** The stream parser accepts `0x55` (DUML v1), `0x5a` (Apple MFi **iAP2**, 9 B header + `Iap2_CalChecksum`), `AA 55` (**CAN** frames via `mb_can_channel_recv`), and `0xff` (escape).

---

## 2. DUSS Addressing & `mb_route_table` ✅

From `logiid2packid()` (`libduml_frwk.so @ 0x1069d0`) and `dji.json`:
- **`host-id` (`logiid`, 16-bit):** `(machine << 8) | service_index` (e.g., `0x1c05`).
- **`pack-id` (8-bit DUML address):** `((index & 7) << 5) | (machine & 0x1f)`
- **Inverse:** `host_id = ((packid >> 5) & 7) | ((packid & 0x1f) << 8)`
- **DUSS event struct (`0x14 B` header):** `msg_id = (cmd_set << 16) | cmd_id` (`+0x00`), `machine` (`+0x04`), `host` (`+0x06`), `attr` (`+0x08`), `seq` (`+0x0c`), `msg_len` (`+0x10`), `payload` (`+0x14`). Internal MB packets add a `0x18 B` header with magic `0xdead1221`.

### Service Map (N3 `ZV300`)

| Service | Machine | Index | `host-id` | `pack-id` | Live `00/01` Reply |
|---|---|---:|---|---|---|
| `glass_service` (`dji_glasses`) | `0x1c` | 0 | `0x1c00` | `0x1c` | `WM150 GL` |
| `system_service` (`dji_sys`) | `0x1c` | 1 | `0x1c01` | `0x3c` | `zv300 gl Ver.02` |
| `amt_service` (`dji_amt`) | `0x1c` | 2 | `0x1c02` | `0x5c` | `e0` |
| `upgrade_agent` (`dji_agent`) | `0x1c` | 3 | `0x1c03` | `0x7c` | Silent |
| `sec_service` (`dji_sec`) | `0x1c` | 4 | `0x1c04` | `0x9c` | Zeros |
| `upgrade_service` (`dji_upgrade`) | `0x1c` | 5 | `0x1c05` | `0xbc` | `zv300 gl Ver.02` |
| `hdvt_gnd` (Sparrow2 die) | `0x0e` | 0 | `0x0e00` | `0x0e` | `zv300_gls rc Ver` |
| `gfsk_agent` (`dji_gfsk_agent`) | `0x0e` | 3 | `0x0e03` | `0x6e` | `00/01` |
| `sdrs_agent` (`dji_sdrs_agent`) | `0x0e` | 4 | `0x0e04` | `0x8e` | Full param table (`06/76,79`, `03/*`) |
| `wlm` (`dji_wlm`) | `0x0e` | 7 | `0x0e07` | `0xee` | Uses `0x51xx` |

Live mailboxes on `/proc/net/unix`: `@/duss/mb/0x0`, `0x1c00`–`0x1c07`, `0x1d02`, `0x1f00`, `0x500`, `0xe03`, `0xe04`, `0xe07`, `0x1704`.

---

## 3. `duss_event_shell` (`00/89` → `00/8a`) & `dji_mb_ctrl` ✅

`duss_event_create_dynamic_cmd_tbl` (`libduml_frwk.so @ 0x29dd40`) exposes `00/89` (`duss_event_shell @ 0x2a2570`) directly over USB DUML from PC (`0x2a`) on AP hosts (`0xbc -> 0x1c05`, `0x3c -> 0x1c01`, `0x8e -> 0x0e04`). Asynchronous output arrives as `00/8a` push frames:
- **Subcommands:** `dump`, `stat --show|--reset`, `capture`, `log`, `ping`, `route_control`, and `msg_send host_id=<hex> cmd_set=<hex> cmd_id=<hex> [data=<hex>]`.
- **Why local `dji_mb_ctrl` returns `-1002` / flock errors:** `dji_mb_ctrl` requires `/tmp/dji_mb_ctrl_0x<logiid>.flock` (denied in `su:s0`) and a valid route key `-g` in `dji.json` (`-1007` = no route, `-1002` = timeout).
- **`duss_event_log_control` (`0x2a90e0`):** `subcmd 0/8` sets global log level, `1/2` steps debug level across 140 modules (`0x8c` = ALL), `3/4` sets/reads per-module level.

---

## 4. USB Composition (`setup_usb.sh`) & AOA / GUI `0x53`

- **External USB `2ca3:0020` (N3 & G3 stock PC mode):** `IF0` RNDIS control, `IF1` RNDIS data (`192.168.60.2`), `IF2` Mass Storage, **`IF4` vendor-bulk (`ff/43/01`, `EP 0x04` OUT / `0x85` IN — the DUML pipe)**.
- **`setup_usb.sh` branching:** Controlled by kernel cmdline (`mp_state=production`, `secure_debug=0`) and `/data/wifi_factory` — `persist.sys.usb.config` is a factory default (`prop.default`), not the runtime carrier.
- **AOA & GUI `0x53` (2026-11-04/05):** `cmd_set 0x53` exposes the 52-node GUI accessibility tree (`0x53/00` root read), and action requests return `0x00`, but state changes are ignored in unprivileged PC/AOA mode.
