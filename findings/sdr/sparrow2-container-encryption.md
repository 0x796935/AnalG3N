# Sparrow2 IM\*H v2 Container Encryption (TBIE Family) — Format and Verification

**Status:** ✅ verified offline (self-authenticating containers; no hardware required)
**Scope:** Sparrow2 radio images (`ap/cp/dsp/l1c/scp.img` + variants) — G3 (`ZV902`) and
N3 (`ZV300`) product generations.

> **Scope:** container structure and verification only. Static/offline analysis (RX-side only,
> no RF transmission).

---

## 1. Container scheme

1. **Content key unwrap:** `content_key = AES-128-ECB-Decrypt(K_fourcc, header.scramble_key_encrypted)`
   — `scramble_key_encrypted` = 16 B at header `+0x30`, unique per file; the unwrapped content
   key is stable per build.
2. **Payload cipher:** `AES-128-CTR` over the payload area at `header_size + signature_size`
   (typically `0xE0 + 0x180 = 0x260`), **zero 12-byte nonce + 32-bit big-endian counter from 0**,
   **single cipher instance across all chunks**; chunks 32-byte aligned with zero padding
   (`pkg_format ≥ 2018`).
3. **Self-verification (no hardware needed):** decrypted output must match `plain_cksum`
   (`+0x98`) and SHA-256 `payload_digest` (`+0xa0`). This is what makes the format
   checkable without trusting any external oracle: a correct unwrap verifies against the
   header's own checksums.
4. Chunk layout (G3 `1400`): `ap`=BLLK; `cp`=BLLK+`CP2`; `dsp`=BLLK; `l1c`=BLLK+`L1C2`;
   `scp`=BLM0.

## 2. Key hierarchy as observed in the container format

The format defines three separate layers, and they are visible in the headers alone:

| Layer | Where it lives | What the header shows |
|---|---|---|
| Fourcc / cipher family | header `+0x2c` | `tbie` / `TBIE` / `TKIE` / `FCIE` tag selects the unwrap family |
| Product-generation tag | appended to the fourcc field | G3 and N3 builds carry **different key tags** for otherwise identical plaintext |
| Per-file content key | header `+0x30`, 16 B, encrypted | unique per file; unwrap yields a key stable per build |

A controlled comparison on `scp.img` shows the same plaintext checksum (`0x590559B3`) across
N3 `0900`, N3 `1000` and G3 `1400`: identical plaintext and identical scheme, with a
different generation tag in the header. The radio blobs are otherwise version-invariant
within a generation; only the per-file nonce differs. Each generation tag selects a
separate per-product key set, which is why the same plaintext carries a different tag per product.

## 3. Release lineage: image inventory per release

The ZV902 release history — `01.00.0029, 0100, 0200, 0300, 0900, 1000, 1300, 1400` — was
inventoried from sha256-verified packages obtained from the public community DDD mirror
(dankdronedownloader.com; scripted HTML-form API, no vendor tooling). For each release the
vendor partition retains multiple radio-firmware generations in old/free blocks:

| Release | Unique IM\*H images in vendor | Radio-layer containers | Other key layer |
|---|---|---|---|
| 0029 / 0100 / 0200 | 28 each | 21 | 7 |
| 0300 | 42 | 35 | 7 |
| 0900 | 48 | 41 | 7 |
| 1000 | 53 | 46 | 7 |
| 1300 | 58 | 51 | 7 |
| **Total** | | **236 unique** | |

- The constant 7 per release are `djita`/`teeta` (TEE TAs) and `dspimage` ×5 —
  SoC-side material on a different key layer, which fixes the radio-layer boundary.
- The radio die's **`bootloader` (LK stage) image is container-wrapped per release** —
  previously only reachable via live LK dumps, now addressable as a normal container.
- The OTA `1403`/`2803` modules are **unencrypted** IM\*H containers (1403 payload = small
  Cortex-M radio boot image, SP `0x20005678`), and each 2805 system payload is a plaintext
  SignApk ZIP (`system.new.dat.br` + `vendor.new.dat.br` + the TBIE containers) — the only
  radio-layer encryption is the per-image TBIE container.
- `vendor.new.dat` uses the standard v4 transfer-list block format with a 12-byte binary
  version header (int32 LE `1,2,3`) prepended — decoded by a stock-style sdat2img.

### 3.1 Per-release core-chunk table (container metadata)

| Release | ap BLLK | cp BLLK | l1c BLLK | scp BLM0 | bootloader BLLK | l1c sha[:8] |
|---|---|---|---|---|---|---|
| 0029 | 263,408 | 438,804 | 319,132 | 57,552 | 86,064 | `becc6221` |
| 0100 | 268,276 | 396,576 | 324,812 | 57,552 | 86,064 | `6ebb8962` |
| 0200 | 268,276 | 396,608 | 324,812 | 46,188 | 86,064 | `6ebb8962` |
| 0300 | 334,128 | 428,536 | 322,020 | 46,188 | 87,088 | `73530182` |
| 0900 | 325,436 | 396,608 | 324,812 | 46,188 | 87,088 | `6ebb8962` |
| 1000 | 325,436 | 418,816 | 319,792 | 46,188 | 87,088 | `484df215` |
| 1300 | 265,164 | 448,368 | 308,600 | 57,552 | 87,088 | `1328fa2e` |
| 1400 (live) | 316,716 | 451,728 | 313,984 | 46,188 | 87,088 | `2d3026e0` |

Lineage observations: `l1c BLLK` is **byte-identical across 0100/0200/0900** (`6ebb8962`) — the
PHY did not change between those releases; `scp BLM0` shrank at `0200` (57,552→46,188) and
grew back at `1300` (57,552); the radio LK grew at `0300` (86,064→87,088). These plaintext
sizes are the diff base for G3↔N3 structural translation. Real radio FW version strings
appear in some builds (`v64.01.08.81`/`.83` in release `0300`); others carry `v0.0.0.0`
placeholders.

## 4. Payloads documented here for the first time

- **SCP firmware** (`BLM0`, 46,188 B, G3 `1400`; checksum-invariant across G3/N3 → also the
  N3-era SCP) — ARM SCP-firmware framework, M0-class core at SRAM `0x5FFEC000`, console
  `pd_get/pd_set/pd_list/pd_start`, `readl`/`writel`, panic console, SCMI/PSCI/IPCM/PMCTRL_V0;
  see [`sparrow2-scp-firmware.md`](sparrow2-scp-firmware.md).
- **`L1C2`** (330,104 B) and **`CP2`** (56,900 B) second segments — not present in any live
  dump captured so far.
- Per-release radio `bootloader` images (LK stage) — previously live-dump only.
- AP build identity (1400): `v2.3.0_2023-03-28_12-19-23-daily_build/
  eagle-v00.05.39.06-20230310010013-1-gad8dbe9e-dirty`.

## 5. On-die decryptor structure

Disassembly of the plaintext radio LK (`lk_bllk`, base `0x61100000`, decrypt routine
`0x6110ada8`–`0x6110b03e`): fourcc from header `+0x2c` (`tbie`/`TBIE`/`TKIE`/`FCIE` strings at
`0x14dc4..0x14e10`) → key lookup (`0x6110b39c`, efuse/OTP-backed; ROM-key path rejected via
`"Not support ROM Key."` unless flag `0x00800000`) → HW-AES scram unwrap (`0x6110ac88`, control
word `0x1180`) → HW cipher init (`0x6110ab4c`; engine base `0x11001080` encrypted vs
`0x11000000` plaintext) → total-length set (`0x6110abc8`) → per-chunk decrypt + hash →
`plain_cksum` + SHA-256 digest verify. Failure strings `0x13ec3..0x13fcb`.

Efuse driver: group table at LK `+0x14b54` (32 entries) → controller MMIO bases
`0x48020000/0x48021000/0x48028000/0x48029000/0x4802a000/0x48036000`, 12-byte-stride
set/clear register pairs, bit `1 << (group & 0x1f)`, groups limited to `0..0x1f`
(`"Efuse verify fail, group %d, expect 0x%x, wrong 0x%x"`). The efuse holds the per-generation
key material; that is why it never appears in a firmware image.

**Read-only observations from a live production G3** (all reads, no efuse writes):
the console memory window cannot reach the fused rows — the `0x4802xxxx` banks alias every
`0x100` bytes and expose only control words, reads are latched in-process (poll a ready bit,
then read), and the efuse group table has **no console and no fastboot command** in the
shipping build (the `efuse` fastboot string is a *partition name*; the efuse-group entry is
the factory OTP programming path, never exercised). Additional facts: the tag registry in
runtime LK RAM is byte-identical to the static image; the LK-embedded fallback key blob is
unchanged after boot (not efuse-overwritten); and the "key available" hardware flag
(bit 25 of `0x4804003c`) reads **clear** at console time. Runtime key descriptors live in a
RAM table (stride `0x340`) filled by boot-time latched reads. Window dump semantics:
[`sparrow2-g3-live-surface-scan.md`](sparrow2-g3-live-surface-scan.md) §6.

## 6. Scope boundaries

This covers the radio-layer TBIE container only. Out of scope, by layer: SoC-side TBIE
(`normal/tos/scp`) for either product; TA files; UFIE `2805` modules (fw `1100`/`1300`); the
`bootarea.img` outer BootROM container (custom header, not `IM*H`; separate parser needed);
N3-generation radio-layer containers; and RF air-interface (link-layer AES-CCM) keys —
a separate layer, out of scope per the RX-only policy.
