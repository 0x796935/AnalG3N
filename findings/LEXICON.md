# OpenDJI Technical Lexicon

Compact reference of protocol terms, wire formats, addresses, hardware IDs, device paths, and scoped negative findings. Status key: ✅ live-verified on hardware · ⚠️ static / partial · ❌ disproven (with date and scope).

---

## 1. Core Terms

| Term | Meaning |
|---|---|
| **DUML** | DJI's physical framing protocol (`0x55` sync, CRC-8/CRC-16, 8-bit `pack-id` sender/receiver). |
| **DUSS** | DJI's service layer above DUML (events, routing, 16-bit `host-id` / `logiid`). |
| **mb** | Message bus — DUSS transport layer (`mb_send_message_logic`, `@/duss/mb/<host-id>`). |
| **host-id (`logiid`)** | 16-bit DUSS address: `(machine << 8) \| service_index` (e.g., `0x1c05`). |
| **pack-id** | 8-bit DUML wire address: `((index & 7) << 5) \| (machine & 0x1f)`. |
| **Sparrow2 ("C5")** | DJI's internal 5.8 GHz SDR/modem die (`2ca3:1020`, USB 3.0 `5000M`, 11 `ff/43/01` interfaces). |
| **BootROM / LK** | Sparrow2 recovery/flash states: BootROM `2ca3:0040` (`brload`), Little Kernel `18d1:d00d` (`eagle-fpga`). |
| **RXDFE2 / RXDFE3** | Active N3 receive front-end chains (`0x52043000` / `0x52044000`, `ANT2` / `ANT3`) feeding `0x50020000` Ch1 DMA → SHARERAM `0x731d8000`. |
| **S2Whole** | Sparrow2 internal binary telemetry (`iface 7`, `s2_da`, magic `0x64f6`, 64 opcodes, no raw I/Q). |
| **UNR0** | Ping-pong dual-copy KV format used on `env`, `factory_raw`, and `cali_raw1` (CRC-32, generation ordinal). |
| **ZV300 / ZV902** | Platform codenames: `ZV300` = Goggles N3 (`e3t_zv300`), `ZV902` = Goggles 3 (`e3t_zv902`), `ZV900` = Goggles 2, `ZV901` = Integra. |
| **sys_perf** | `/blackbox/system/sys_perf/{0..3}` — rotating log directory used by `sys_perf_monitor` (`tar` filename hook). |
| **odji-mods** | MIT `LD_PRELOAD` mod loader (`libodji_loader.so`) + C mod API (`odji_mod_t`) + UI/SDR mods. |
| **Bionic `LD_PRELOAD` trap** | On Android 9 (bionic API 28), an `LD_PRELOAD`ed `.so` referencing `stdio`/`pthread`/`dirent` deadlocks at startup (`futex_wait`). |
| **R1–R5 (Rejected)** | Rejected external analog workarounds (`kepyur`/RTL8812BU, OpenVRX/C5VRX, HDMI/AVIN, paid plugin ecosystems). Analog is solved 100% internally via Sparrow2. |

---

## 2. DUML v1 Frame & Multiprotocol Demux ✅

```text
[0]      0x55
[1..2]   length (u16 LE): byte1 | ((byte2 & 0x03) << 8)   [byte2 bits 2..7 = version nibble, V1 = 0x04]
[3]      crc8 over bytes[0:3]   (seed 0x77, reflected poly 0x8c)
[4]      sender   (pack-id)
[5]      receiver (pack-id)
[6..7]   seq      (u16 LE)
[8]      cmd_type (1 byte: 0x40=REQ_ACK, 0xC0=RSP, 0x42=NO_ACK, 0xC2=NO_ACK_RSP, 0x00=PUSH)
[9]      cmd_set
[10]     cmd_id
[11..]   payload  (XOR'd with seq if (cmd_type & 0x0f) == 3)
[..]     crc16    (u16 LE over all preceding bytes; seed 0x3692, poly 0x8408)
```

`libduml_frwk.so` byte-stream demux also accepts `0x5a` (Apple **iAP2**), `AA 55` (**CAN** frames), and `0xff` (escape).

---

## 3. DUSS Addressing & Service Map (N3 / G3) ✅

- `packid = ((index & 7) << 5) | (machine & 0x1f)` (`logiid2packid @ 0x1069d0`)
- `host_id = ((packid >> 5) & 7) | ((packid & 0x1f) << 8)`

| Service | Machine | Index | `host-id` | `pack-id` | Live Status |
|---|---|---:|---|---|---|
| `glass_service` (`dji_glasses`) | `0x1c` | 0 | `0x1c00` | `0x1c` | `WM150 GL` |
| `system_service` (`dji_sys`) | `0x1c` | 1 | `0x1c01` | `0x3c` | `zv300 gl Ver.02` |
| `amt_service` | `0x1c` | 2 | `0x1c02` | `0x5c` | `e0` |
| `upgrade_agent` | `0x1c` | 3 | `0x1c03` | `0x7c` | Silent |
| `sec_service` | `0x1c` | 4 | `0x1c04` | `0x9c` | Zeros |
| `upgrade_service` (`0xbc`) | `0x1c` | 5 | `0x1c05` | `0xbc` | `zv300 gl Ver.02` / `zv902 gl Ver.04` |
| `hdvt_gnd` (Sparrow2 die) | `0x0e` | 0 | `0x0e00` | `0x0e` | `zv300_gls rc Ver` |
| `gfsk_agent` | `0x0e` | 3 | `0x0e03` | `0x6e` | `00/01` |
| `sdrs_agent` | `0x0e` | 4 | `0x0e04` | `0x8e` | `00/00`, `00/01`, `00/ff`, `06/76,79` |
| `wlm` | `0x0e` | 7 | `0x0e07` | `0xee` | Uses `0x51xx` |

---

## 4. Key Memory & Hardware Registers (Sparrow2 N3 `fw 0900`)

| Address | Meaning | Status |
|---|---|---|
| `0x00000400` / `0x00000890` | Stock AP entry / `do_system_init[omc_init]` (`0x00028781 -> 0x00051001`) | ✅ |
| `0x00051000` / `0x61180000` | Volatile AP hook `s2_ap_hook.bin` ITCM / `.bss` in former LK-SRAM | ✅ |
| `0x61100000` / `0x6110bcc9` | LK base (`eagle-fpga`) / `tbb[ap]` no-jump patch (`0x57`) | ✅ |
| `0x71047e0c` (`0x71047e3c`/`b058`) | L1C Band 4 table (expanded `NF 0x08ec..0x0adf` = `5470.5..5969.5 MHz`) | ✅ (patch in LK only!) |
| `0x71201ddc` / `0x50020000` | Live dump-engine base pointer / Ch1 DMA controller | ✅ |
| `0x71202e64` | `RXDFE_DUMP_CTRL` (`+0x2e` tap, `+0x2f` enable, `+0x30` `ant_mask`) | ✅ |
| `0x71252a18` (`+0x904/90c/910`) | `g_link_ctx[0]`: `bw_cfg` (`0x7125331c`), `scan_freq_0/1` (`0x71253324/28`) | ✅ |
| `0x52043000` / `0x52044000` | Active `RXDFE2` (`ANT2`) and `RXDFE3` (`ANT3`) | ✅ |
| `0x52080000..0x5209ffff` | `TXDFE` MMIO (**hard-blocked in `s2_ap_hook.c` — receive-only**) | ✅ |
| `0x731d8000..0x733bffff` | SHARERAM I/Q DMA ring (mapped RW via AP MPU `R12`) | ✅ |

---

## 5. Key DUML `set/id` Commands

| `set/id` | Target | Meaning | Status |
|---|---|---|---|
| `00/00`, `00/01`, `00/ff` | All / `0x0e` / `0x8e` | Ping / Get Version / Build String | ✅ |
| `00/4f` | `0xbc` | Pull firmware identity XML (24 chunks, `3,360 B`) | ✅ |
| `00/89` → `00/8a` | AP hosts (`0xbc`, `0x3c`, `0x8e`) | `duss_event_shell` (`dump`, `stat`, `msg_send`, `capture`) | ✅ |
| `07/60..07/65` | `0x1b` | G3 (`ZV902`) session ADB root enable | ✅ |
| `19/31` | `0x5d` (`dji_blackbox`) | N3 `fw 0900` log-export RCE (`bb_event_cb_log_export_ext`) | ✅ (`0900`) / ❌ (`1000+`) |
| `09/45`, `09/a4` | `0x0e` | Radio/link status (`b3=chan`, `b4=band`) / watch/link flag | ✅ |
| `09/2c` | `0x0e` | Die TM identity (`54 4D 19 05` → `"Sparrow"`) | ✅ |
| `09/55 0002` | `0x0e` | CP state (`00` Idle .. `07` Search .. `0a` L1C_ERR) | ✅ |
| `09/55 00640018` | `0x0e` | Factory console (silent / `-1002` on retail N3 & G3) | ❌ (retail gated) |
| `09/0d` | `0x0e` | Parallel channel select (acked when linked, ignored by stock UI) | ⚠️ |
| `53/00` | `0x1c` | GUI accessibility tree (52 nodes) | ✅ |

---

## 6. Device Paths & Hardware Files

| Path | Purpose | Status |
|---|---|---|
| `/data/local/tmp/odji/` | `odji-mods` runtime dir, `analog.*`, `sdr-canvas.bin`, `menu.cmd`, `DISABLED` | ✅ |
| `/data/dji/boot-adb.sh` | Boot ADB switch script (`service.adb.root=1`) | ✅ |
| `/blackbox/system/sys_perf/{0..3}` | `sys_perf_monitor` tar hook directories | ✅ |
| `/dev/ttyS1` (`921600`) | Sparrow2 LK interactive `] ` console (boot) / one-way telemetry (runtime) | ✅ |
| `/sys/class/gpio/gpio0` | Sparrow2 `reset_pin` (`0 → 11 ms → 1` → BootROM) | ✅ |
| `/sys/class/backlight/aw99703-bl/brightness` | Screen backlight (`0..2047`, default `1453`) | ✅ |
| `/vendor/modem_firmware/sparrow2/` | Encrypted Sparrow2 images (`bootarea`, `ap`, `cp`, `dsp`, `l1c`, `scp`, `pwr`, `ipc`) | ✅ |
| `/dev/dji_display` / `/dev/unrd` | Display driver (51 `'D'` ioctls) / UNR0 driver (`10:120`, `u:object_r:device:s0`) | ✅ |
