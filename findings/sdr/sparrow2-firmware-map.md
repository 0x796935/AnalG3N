# Sparrow2 G3 Firmware Map — Static Census of All Radio Images

**Status:** ⚠️ static RE (offline decrypt + disassembly + strings; no hardware required)
**Scope:** every G3-generation (`ZV902`) Sparrow2 radio image set: `ap`, `cp` (+`CP2`),
`dsp`, `l1c` (+`L1C2`), `scp`, radio `bootloader` — across releases `0029`–`1400` and all
nine radio-module variants shipped in the `fw-1400zv902` vendor partition
(`wa020/wa140/wa233/wa520/wa521/wa530/wm1695/za530_lite/za530_pro`).
Companion documents: [`sparrow2-architecture.md`](sparrow2-architecture.md) (live boot chain,
LK console), [`sparrow2-container-encryption.md`](sparrow2-container-encryption.md)
(container scheme + release lineage), [`sparrow2-scp-firmware.md`](sparrow2-scp-firmware.md)
(SCP deep-dive), [`rxdfe-and-iq-streaming.md`](rxdfe-and-iq-streaming.md) (RX path, live).

> Static analysis of the radio image payloads.

---

## 1. Core census (what actually runs on the radio die)

Every image starts with a Cortex-M-style vector table (`initial SP`, `Reset`, ...) except the
DSP. Vector-table decoding of the G3 `1400` set:

| Image | Core | Initial SP | Reset | Load address | Size (1400) | Notes |
|---|---|---|---|---|---|---|
| `ap` BLLK | **Cortex-M7** (FreeRTOS) | `0x2006e500` | `0x3889` | `0x00000000` | 316,716 | SDRAP application core |
| `cp` BLLK | M-profile (ARMv7-M) | `0x2006de50` | `0x545` | `0x70000000` (global alias; code linked at `0x200xxxxx`) | 451,728 | MAC/RRM |
| `cp` CP2 | M-profile overlay | — | — | `0x73078000` | 56,900 | RRM overlay |
| `l1c` BLLK | M-profile | `0x2008fa48` | `0x689` | `0x71000000` | 313,984 | PHY controller |
| `l1c` L1C2 | M-profile overlay | — | — | `0x73018000` | 330,104 | RF front-end overlay |
| `dsp` BLLK | **not ARM** | — | — | `0x20730000` | 255,040 | L1-PHY DSP, custom VLIW-ish ISA (header `{0x00000001, 0x00001000}`; dominant words `0x3ca03ca0`, `0xf8000000`) |
| `scp` BLM0 | Cortex-M0-class | `0x0000fc00` | `0x000000e9` | SRAM `0x5FFEC000` | 46,188 | ARM SCP-firmware |
| `bootloader` BLLK | LK stage | — | — | `0x61100000` | 87,088 | radio-side LK (see architecture doc) |

The vector tables are small (8 entries before code starts), i.e. bare-metal FreeRTOS-style
images, not Linux. The CP's startup code contains an address-translation helper mapping
local `0x2000xxxx` → global `0x7xxxxxxx` (`+0x70000000` for offsets `< 0x70000`,
`+0x50200000` for the `0x20000000+` window), confirming the alias relationship between the
CP's link address and its load address.

## 2. Memory map of the radio die (as referenced by the firmware itself)

| Region | Used by | Evidence |
|---|---|---|
| `0x00000000` | AP code (XIP from flash-mapped region) | AP vector table at image offset 0 |
| `0x20000000–0x2006xxxx` | AP + CP data RAM (SPs `0x2006e500`/`0x2006de50`) | vector tables |
| `0x20730000` | DSP image load address | DSP header + entry |
| `0x40001000` | IPC doorbell/block (AP writes doorbell words at `+0x64`, `+0x7c`, `+0x3c0`, followed by `dsb sy`) | AP disassembly |
| `0x48020000…0x48036000` | efuse controller group block (6 sub-blocks, 12-byte set/clear pairs) | LK disassembly (see encryption doc §5) |
| `0x50020000` | RX/DMA dump engine (channel 1 → `0x731d8000`) | RXDFE document + L1C reference |
| `0x51200000` | L1C data-RAM pool (allocator returns offsets into it; objects at `base+offset`) | L1C disassembly (`bl 0x710453fc` + `add r4, =0x51200000`) |
| `0x5200C000` | L1C interrupt controller: enable/disable register at `+0x810 + 4*(irq>>3)`, bit `irq&7` | L1C disassembly (paired enable/orr + disable/bic functions) |
| `0x52080000` | **TXDFE** registers (see §5) | L1C disassembly |
| `0x52081000` | TX DMA engine | L1C disassembly |
| `0x5FFEC000` | SCP SRAM | SCP string `sram-0x5FFEC000` |
| `0x61100000` | radio LK load address | LK disassembly |
| `0x70000000` | CP load address (global alias of `0x200xxxxx`) | CP image + AP translation helper |
| `0x71000000` | L1C code | L1C image |
| `0x73000000` | `pwr.bin` EIRP tables (15 × 8 KiB) | pwr.bin container (see §6) |
| `0x73018000` | L1C2 overlay | L1C2 image |
| `0x73078000` | CP2 overlay | CP2 image |

## 3. Per-core module inventory (from plaintext strings)

### 3.1 AP — `SDRAP` application (Cortex-M7, FreeRTOS)

- **Pairing state machine**: `NON_PAIR` / `REMOTE_PAIR` / enhanced-pairing states, pairing
  request/confirm flows.
- **Power control**: `pwr_ctrl` with `dtx`/`tx0`/`tx1`/`pwr_level` states; `eirp_power_tab`
  with `eirp_power_level`, `fine_tune_min/max` — the AP owns the regulatory TX-power policy
  and pushes per-channel limits down the stack.
- **GFSK glue** (`gls2rc`/`rc2gls` delays + `ssfn`): the analog/GFSK side-link path.
- **Services**: HMS, `P2MP_V1`, `0944` sdr state/role, `TOPO_MGR` (topology manager), OMC
  (PA temperature monitoring), TSYNC (time sync).
- Same daily-build string as SCP: `v2.3.0_2023-03-28_12-19-23-daily_build/
  eagle-v00.05.39.06-20230310010013-1-gad8dbe9e-dirty` → AP and SCP are built and shipped
  together.

### 3.2 CP — MAC/RRM (M-profile)

Full MAC stack: `lmac_tx`, `lmac_ul_tx`, `mac_rx`, `mac_ul_rx`, `mac_route`, `mac_rlc`,
`mac_rrc` plus `hlc_*` variants; `lrrc`/`trrc` (LTE-style RRC naming). RRM (radio resource
management) subsystem: power control (`rrm_pwr_table.c`, `rrm_power_control.c`), up/down
frequency selection (`u16_dl_freq_sel_nf`), band capability, antenna adjust
(`rrm_antenna_adjust.c`), MCS selection, QoS, topology-adaptive scheduling. `local_cmd.c`
provides a local command surface.

### 3.3 L1C — PHY controller (M-profile)

- **Band/frequency plan** (decoded data table, see §4).
- **TXDFE interface** (see §5).
- **RX side**: see `rxdfe-and-iq-streaming.md` (`bw_code` table at `0x47670`,
  `g_link_ctx 0x20052a18`, G3 scan slots `0x71286ab0`).

### 3.4 L1C2 overlay — RF front-end (M-profile, `0x73018000`)

Register/SPI/RFFE timing-queue engine: `reg`/`spi`/`rffe` modules, `dsp_pll`, `IqCali`
(IQ calibration), RSSI indication, `rf_ctrl_branch`, `PbchR2/R3TimeAdj` (PBCH timing
adjust). The overlay is pure higher-level logic — it contains no direct MMIO base
references; all hardware access goes through L1C-base functions.

### 3.5 CP2 overlay — RRM extension (M-profile, `0x73078000`)

`rrm_antenna_adjust.c`, `u16_dl_freq_sel_nf`, `local_cmd.c` — an RRM overlay patching the
CP base image (same module names, different code).

### 3.6 DSP — L1-PHY DSP (custom ISA, `0x20730000`)

Cellular-style OFDM PHY: PDSCH/RACH/BEACON sync (`algo_sync_prsch_*`), DAGC, SRS,
BCH/RS decoding, `MSG_L1_DSP_WIFI_DATA_CALC_REQ`. This is the DSP half of the O4-style
PHY: the L1C (M-profile) controls it, the DSP crunches samples. Image format: 8-byte
header `{format=1, 0x1000}`, non-ARM instruction stream (ISA not yet identified; vendor
DSP core).

### 3.7 SCP — system/power manager

ARM SCP-firmware framework on an M0-class core; full analysis in
[`sparrow2-scp-firmware.md`](sparrow2-scp-firmware.md). Key point: it owns all power-domain
decisions (`pd_get/pd_set/pd_list`, SCMI/PSCI/IPCM/PMCTRL_V0) and exposes `readl`/`writel`
arbitrary-MMIO commands on its console.

## 4. Frequency plan — decoded L1C band table

The L1C image contains an 8-entry band table (16-byte records) at file offset `0x47054`
(G3 1400) / `0x47e0c` (N3 arch):

```
struct band_entry { u16 nf_min; u16 nf_max; u32 base_khz; u32 step_khz; };
freq_khz = base_khz + (nf - nf_min) * step_khz
```

| # | Band | nf range | Base | Step | Coverage |
|---|---|---|---|---|---|
| 1 | 2.4 G | 1001–1200 | 2,400,504 kHz | 1000 kHz | 2400.5–2599.5 MHz |
| 2 | 5.1 G | 2064–2183 | 5,130,000 kHz | 1000 kHz | 5130.0–5249.0 MHz |
| 3 | 5.3 G | 2184–2283 | 5,250,000 kHz | 1000 kHz | 5250.0–5369.0 MHz |
| 4 | 5.47 G | 2284–2538 | 5,470,000 kHz | 1000 kHz | 5470.0–5724.0 MHz |
| 5 | Band 4 (stock) | 2539–2688 | 5,725,500 kHz | 1000 kHz | 5725.5–5874.5 MHz |
| 6 | 5.9 G | 2689–2739 | 5,875,500 kHz | 1000 kHz | 5875.5–5925.5 MHz |
| 7 | 820 M | 30–580 | 820,000 kHz | 200 kHz | 820.0–930.0 MHz |
| 8 | 1.4 G L-band | 590–990 | 1,400,000 kHz | 200 kHz | 1400.0–1500.0 MHz |

This confirms (and generalizes) the live-derived relation `nf = freq_MHz − 3186.5` for the
5 GHz bands: bands 2–6 are contiguous 1-MHz-step ranges from 5130 to 5925.5 MHz. Band 4
matches the live-documented stock range exactly; the `Band-4 expansion` patch in
[`rxdfe-and-iq-streaming.md`](rxdfe-and-iq-streaming.md) effectively redirects requests into
the band-4/5.47 G rows. The sub-GHz rows (820 MHz / 1.4 GHz L-band) exist in the table with
200 kHz steps — the hardware is frequency-plan-capable there even though no public DJI
product uses those bands.

## 5. TX path — TXDFE register interface (L1C)

Four L1C functions (addresses from the G3 1400 image, base `0x71000000`) touch the TXDFE
block at `0x52080000`:

| Function | Behaviour |
|---|---|
| `0x71018284` | writes `0x0FFFFFFF` to `TXDFE+0x14`, `+0x28`, `+0x3c` — **IRQ enable** masks (three groups) |
| `0x71018984` | writes `+0x10`, `+0x24`, `+0x38` — **IRQ disable** masks (same three groups) |
| `0x71018298` | 1,676-byte **TX descriptor builder** — bitfield-packs 13-bit fields per antenna into 4 stack slots = **4 TX paths** |
| `0x71018dd0` | reads `TXDFE+0x1c` (per-path status), extracts 4 per-path nibbles, calls the mask writers |

Register map established so far:

| Offset | Meaning |
|---|---|
| `+0x10 / +0x14` | IRQ mask group A (disable / enable) |
| `+0x24 / +0x28` | IRQ mask group B (disable / enable) |
| `+0x38 / +0x3c` | IRQ mask group C (disable / enable) |
| `+0x1c` | per-path status (4 nibbles, one per TX path) |

TX DMA engine at `0x52081000` (single reference site `0x71018b0c`). The descriptor builder's
13-bit packed fields × 4 antenna paths is the TX-side equivalent of the RXDFE2/3 structures
documented in `rxdfe-and-iq-streaming.md`. This is documented for completeness — the
project's RF policy is receive-only; nothing here enables transmission.

## 6. TX power tables — `pwr.bin` decoded

`pwr.bin` (inside the `SDRH` container of each radio-module variant) is a set of **15
tables × 8192 bytes of signed int8** loaded to `0x73000000 + k*0x2000`; per-table header
records `{crc24=0x014a42, seq, dst, len=0x2000}`. Value `−100` (0x9c) is the
*disabled* sentinel. These are the per-channel TX-power/EIRP limit tables that back the
AP's `eirp_power_tab` (§3.1).

Across the 9 module variants shipped with G3 `1400` there are only **5 distinct tables**
(md5 groups) — i.e. regulatory-domain variants, not per-hardware calibration:

| Group | Variants |
|---|---|
| A | `wa020` = `wa530` |
| B | `wa140` = `wa233` |
| C | `wa520` |
| D | `wa521` = `za530_lite` = `za530_pro` |
| E | `wm1695` |

## 7. Interrupts & IPC

- **L1C interrupt controller** at `0x5200C000`: enable/disable via RMW on
  `0x810 + 4*(irq>>3)`, bit `irq&7` (paired enable/disable functions wrap a common
  irq-number decoder at `0x71011108`). At least 32 IRQs (4 registers).
- **AP↔CP doorbells** at `0x40001000` (offsets `+0x64`, `+0x7c`, `+0x3c0`), each write
  followed by `dsb sy`.
- **Address translation** (AP-side helper): CP-local `0x2000xxxx` ↔ global `0x70xxxxxx`
  (window `0x70000`), second window → `0x5020xxxx`.
- **IPC topology**: 25 message queues with a dedicated `l1c2cp` channel (from the L1C/CP
  IPC tables) — the PHY controller and the MAC exchange work items through these queues.

## 8. Cross-release identity (what changes between firmware versions)

Grouping all decrypted G3-generation images by md5 across the seven DDD releases
(`0029`–`1300`) plus live `1400`:

| Component | Behaviour across releases |
|---|---|
| `scp` BLM0 | **only 2 distinct binaries in the entire G3 corpus** (46,188 B and 57,552 B); flips between releases, identical within a release |
| `l1c` BLLK | byte-identical across 0100/0200/0900 (`6ebb8962`); new build at 0300, 1000, 1300, 1400 |
| `l1c` L1C2 | G3 `1400` L1C2 is byte-identical to the `za530_lite` variant set's; otherwise one build per release/variant family |
| `ap` BLLK | new build almost every release (sizes 263–334 KB); variant-specific builds for `wa140`/`wa233`/`wm1695` |
| `cp` BLLK | new build almost every release (sizes 396–454 KB) |
| `dsp` BLLK | new build most releases (sizes 244–359 KB) |
| `bootloader` | unique per release; grew 86,064 → 87,088 at release `0300` |

Build-epoch observation: older generations (`0029`–`0300` era source paths) carry build
strings from `/home/build/jenkins/code/S2_AP_FPGA/SOURCE_CODE/sparrow_app_demo/UlcAp/...`
(builds `v00.01.97.14-20210806000024-2-g3b20163-dirty`, `v2.3.0_2021-08-27`), while newer
generations use `rtos-sdk/rtos/...` with
`v2.3.0_2023-03-28_12-19-23-daily_build/eagle-v00.05.39.06-...`. The codebase migrated
between the `0300` and `1400` generations.

## 9. What remains unknown

- DSP instruction set (custom core; would need a disassembler — candidate for emulation).
- Full TXDFE register map beyond the IRQ masks / status / descriptor format (§5).
- The exact semantics of each of the 25 IPC queues (names known, message formats not yet).
- `bootarea.img` outer BootROM container (separate parser; see encryption doc §6).
- N3-generation radio images (separate generation, out of scope here).

*Analysis tooling: offline container decryption + capstone/radare2 static disassembly +
string/table extraction. All addresses refer to the G3 `1400` image set unless stated
otherwise.*
