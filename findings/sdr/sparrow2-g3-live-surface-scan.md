# Sparrow2 G3 Live Surface Scan — Full-Device Census on a Production Unit (`ZV902`, fw `01.00.1400`)

**Status:** ✅ live-verified on hardware (production G3, `hw_version 04.04.01.00`, `mp_state=production`)
**Companion docs:** [`sparrow2-firmware-map.md`](sparrow2-firmware-map.md) (static census),
[`sparrow2-container-encryption.md`](sparrow2-container-encryption.md) (container scheme + efuse),
[`sparrow2-architecture.md`](sparrow2-architecture.md) (boot chain, LK console),
[`g3-root-and-comparison.md`](../root-and-security/g3-root-and-comparison.md) (root method).

> Read off a live production unit (ADB root session) and from its own flash contents.

---

## 1. Firmware rip verification: offline corpus == on-unit flash 1:1

All six core radio images were pulled from the live unit (`/vendor/modem_firmware/sparrow2/`,
12 files) plus all nine variant directories (72 files), and compared by SHA-256 against the
offline-decrypted release corpus:

- **All 6 core images (`ap/cp/dsp/l1c/scp/bootarea`) are byte-identical** to the offline
  decrypted `1400` set. The static census in `sparrow2-firmware-map.md` therefore applies
  verbatim to shipping hardware — no live-only patching, no per-unit firmware drift.
- **`pwr.bin` variant groups confirmed live, exactly as predicted offline** (5 regulatory
  groups over 9 variants; group identity by hash):
  `wa020 = wa530`, `wa140 = wa233`, `wa520` (own), `wa521 = za530_lite = za530_pro`
  (this last group is also the root unit's `pwr.bin`), `wm1695` (own).

## 2. Files on the unit that are absent from the OTA/vendor corpus

Pulled live; all are `SDRH`-sectioned containers (see §3):

| File | Size | Content (entropy + structure) |
|---|---|---|
| `amt.bin` | 428,128 B | near-zero entropy (0.02) — sparse per-channel RF/gain tables (dominant words `0x3201_3201`, `0x04000400`, `0x14141414`); device-class calibration payload, section id `0x21` |
| `rf_nvram.bin` | 10,336 B | RF calibration NVRAM, section id `0x20`, low entropy — per-channel cal rows |
| `cp_nvram.bin` | 1,120 B | CP NVRAM, section id `0x1d` |
| `ipc.bin` | 608 B | IPC/shared-memory init blob, section id `0x1e` |
| `share_info.bin` | 80 B | 32 B payload after SDRH header, contains `SBHJ` magic — cross-core shared-info record |

**SDRH container header decoded (live samples):**
`{'SDRH', u8 ver=0xfe, pad8, u32 total_size}` (16 B), followed by per-section records
`{'SDRH', u32 section_id, u16 flags, u16 subtype, u32 payload_offset, u32 payload_size}`.
`share_info.bin` additionally nests an `SBHJ` record inside its section.

## 3. Host SoC inventory (the goggle main board, not the radio die)

- **SoC: UNISOC (Spreadtrum) quad Cortex-A55** — kernel modules `sprd-mtty`, `sprd-wlan`;
  DSPs `eagle_dsp0/1`; codecs `HevcEnc/H264Enc/VcDec/VcEnc`; SCMI mailbox (`scmi_shmem@fffef200`),
  `tzasc@f5f00000` TrustZone address-space controller, `gnss_common_ctl`.
- **Kernel:** `5.4.123-rt59-g9f5c230d0af7-ab32055 SMP PREEMPT_RT` — PREEMPT_RT on a display
  device, Android-side.
- **Display:** dual DSI hosts (`dsi_host0/1@f3502000/f3506000`) driving two micro-OLED panels:
  `seeya_049wd0x/y` (SeeYa 0.49" 1920×1080 class) and `boe_vx049fhp` (BOE 0.49"); external
  `pxlw,iris` (Pixelworks) display processor node → confirms the G3's dual-panel + Iris6
  display pipeline.
- **Boot cmdline (full, live):** `chip_sn=0a1e50303542484350`, `board_sn=7A7XN9D00103LJ`,
  `production_sn=753XNAD702G1G8`, `hw_version=04.04.01.00`, `mp_state=production`,
  `verity=enforcing`, `secure_debug=0`, `slot_suffix=2` (B-slot active).

## 4. Partition map (mmcblk0, 7.6 GB eMMC, 24 partitions)

A/B pairs for every boot-critical image; unique partitions in *italics*:

```
gpt · env · panic · meta_raw · factory(+raw) · cali(+raw1/raw2) ·
*blackbox* (p21, 4.1 GB) · cache ·
normal(±2) · system(±2) · tos(±2) · scp(±2) · vendor(±2) ·
*upgrade* (p23) · *userdata* (p22) · *media* (p24)
```

Pulled offline for analysis: `normal(±2)`, `tos(±2)`, `scp(±2)`, `env`, `factory(±raw)`,
`cali(+raw1/raw2)`, `panic`, `meta_raw`. The `cali`/`cali_raw*` set is the factory
calibration store; `blackbox` is DJI's flight-log partition (4.1 GB — larger than `system`).

## 5. Security posture (production unit, root `su` domain)

Tighter than the N3 in every checked dimension:

- `getenforce`, `dmesg`/`klogctl`, `/proc/iomem` — **denied even to root `su`** (policy-gated).
- `/dev/mem` exists but `STRICT_DEVMEM` returns `Bad address` for all useful ranges.
- No `nvmem` device nodes; **no efuse controller node in the device tree** — only an
  `efuse_power` regulator at the top level. The host SoC's efuse is invisible to Android.
- `su` cannot write `/vendor` (verity enforcing, B-slot active): persistence must use the
  established mod/`LD_PRELOAD` route, not vendor-image patching.

## 6. Radio-die efuse surface (LK console hexdump captures)

Dumps taken via the live LK console flow (`brload → 18d1:d00d → hexdump`), 6×4 KB regions:
`0x48020000–0x48024000` (`efuse_a..e`) and `0x48036000` (`efuse_hi`), 24 KB total.

Findings:

1. **Repeating 0x100-stride register pattern** in `efuse_a..e`: each 4 KB window reads as 16
   identical 0x100-byte blocks with the same value skeleton
   (`c1000000 03000000 … 0000000020000000 …`), i.e. the address wraps/aliases — a plain
   memory window read does not expose bank-row data directly; reads must go through the
   efuse driver's own row-read path (or `dw`-style word reads at computed group offsets).
2. **`0x48036000` is probably not efuse** — the LK function using the
   `{0x48036000, 0x48037000, 0x40006000}` table performs divide-by-1000 scaling
   typical of charger/PMIC registers; the ASCII timestamp-like rows seen there are
   charger data. The efuse controller proper = `0x48020000–0x4802a000`.
3. **Deterministic LK hexdump fault** when dumping `0x48025000+` (3 runs, byte-exact same
   failure point): the upper efuse group block is either unmapped or fault-traps the LK
   dump engine — do not blindly raise dump lengths past `0x48025000`.
4. **No `efuse`/`efuse_group` console commands exist in the shipping radio LK build**
   (all attempts return `command not found`). The `efuse` strings in the `1300` LK binary
   belong to the *fastboot* command table (USB `oem` path), not the UART console.
5. **No fused rows are visible in any captured window**: the `0x100`-stride alias exposes only
   control words, while the data rows sit behind the latched read path described in §6.1 —
   consistent with the hardware-AES scramble model in
   [`sparrow2-container-encryption.md`](sparrow2-container-encryption.md) §5 (control word
   `0x1180`).

### 6.1 Radio LK efuse driver, decoded (offline disassembly of the `1300` LK)

All addresses are VAs in the decrypted `bootloader_BLLK.bin` (base `0x61100000`):

- **Bit set/clear API** (`0x61102fd0`, wrappers `0x6110306c/0x6110307e`):
  `efuse_group_bit_op(group ≤ 0x1f, bit, set?, enable)` — group base from the table at
  `LK+0x14b54`, slot = `base + 12*bit`, write `slot+0` (set variant) or `slot+4`
  (clear variant). **Each efuse bit = a 12-byte register slot `{+0 set, +4 clear, +8 status}`.**
  These registers are one-time-programmable — memory writes into this window are dangerous.
- **Byte read/write on the shadow window** (`0x61103618` write, `0x6110362c` read):
  per-access descriptor table at `LK+0x14bb0`, entries
  `{addr=0x48020000, 0x03197500, shift=2}` / `{0x48021000, 0x03197500, 2}`;
  access address = `entry.addr + (entry.shift << arg)`, granularity = byte.
- **Read path is latched, not free-running** (`0x6110364a`): poll a ready bit
  (byte descriptor, shift 5, bit 7; timeout 16 iterations), then read the data bytes.
  A raw console `hexdump` of the window never latches the shadow — which is exactly why
  the live dumps show only aliased control words and no data rows beyond `efuse_hi`.
- **Window aliasing**: the driver model confirms the `0x100`-stride repetition is address
  aliasing; the entire visible efuse = the first `0x100` bytes of each region. The
  `0x48036000` "hi" window has a control/status register at `0x40006000` (`0x611043c8`).
- **Runtime cross-check against the static image**: the container headers on the unit carry
  the same family tag at `+0x2c` for all six core images, preceded by a constant 4-char field
  at `+0x28`, plus a per-image 16-byte digest at `+0x30` — consistent with the
  self-authenticating header described in
  [`sparrow2-container-encryption.md`](sparrow2-container-encryption.md).
- **No efuse read API via console OR fastboot**: the radio fastboot = standard LK
  (`download:`, `flash:`, `getvar:`, `reboot`, `boot`, `boot-bootloader`) plus DJI
  names (`device_boot1/2`, `device_userdata`, `partition`, `spi`, `spi2`, `flyctrl`,
  `m7fw`, `bootloader`, `ex_bootloader`, and an efuse-group factory target). In the
  fastboot region, `efuse` is a **flash partition name**, and the efuse-group entry
  with its `write failed`/`verify failed`/`group test failed` strings is the
  **factory OTP programming path** — one-time-programmable, never exercised from
  research sessions. There is no `fastboot oem` at all in this LK.

## 7. Radio LK console & fastboot surface (from live console + `1300` BLLK strings)

- **LK provenance** (embedded source paths): upstream LK plus a `platform/dji` board
  layer — `top/init.c`, `dev/interrupt/arm_nvic/arm_nvic.c` (confirms M-profile core),
  `dev/usb_dwc/usb30_dwc{,_hw,_udc}.c` (**DWC USB3 controller** for brload/fastboot),
  `lib/fastboot/fastboot.c`, `platform/dji/dev/gpio/gpio.c`,
  `platform/dji/lib/checksum/sum32.c` (DJI's own checksum module),
  `platform/dji/lib/partition/spi_gpt_parser.c` (GPT partitions on SPI NOR).

- **Console (UART, 20-cmd set):** `hexdump, dw, dh, db, mw, mh, mb, fw, fh, fb, cp, chain,
  sleep, sleepm, run_test, mtests` (+ platform cmds). No efuse access from this surface.
- **Fastboot (USB) partition names** (from decrypted `bootloader_BLLK.bin` strings) — these
  are the OTA-write targets of the radio bootchain:
  `modem-share_info, modem-rta7_nvram, modem-rf_nvram, modem-amt, modem-dpd,
  modem-dsp_1643, modem-dsp_45000, modem-dsp_45001, modem-cp, modem-package, modem-normal,
  modem-pub_key, modem-s1-{ap,cp,amt,pwr,nvram,rf-nvram},
  modem-sparrow-{ap,cp,l1c,dsp,pwr,amt,info,scp,rfnvram,cpnvram,ipc}`.
  Notably: `modem-pub_key` (key provisioning slot), `modem-s1-*` (golden-copy slots),
  `modem-dpd` (dedicated DPD image), `modem-package` (container bundle).
- **Efuse group table** (LK image `+0x14b54`): entries
  `{0:0x48028000, 1:0x48029000, 2:0x4802a000, 23:0x48020000, 24:0x03197500, 25:2,
  26:0x48021000, 27:0x03197500, 28:2, 29:1, 30:0xffffffff, 31:0x48036000}` — groups 0/1/2
  (controller banks A/B/C), 23/26 (banks with word-count 2); group 31's `0x48036000` is
  likely charger/PMIC territory (§6.2), so treat the group-table entry as a shared
  peripheral-window table rather than pure efuse.

## 8. Live-session tooling

`sdr/sparrow2_lk_dump.py` gained `--product {e3t_zv300,e3t_zv902}` to select the correct
goggle when both are attached (shared fake ADB serial `987654321ABCDEF`, DUML `2ca3:0020`).
Root/ADB enablement and mod install gained `--product-substr` / `--transport` selection the
same way (`tools/root/adb_enable.py`, mod installers).

---

*All addresses refer to the G3 `1400` image set unless stated otherwise.*
