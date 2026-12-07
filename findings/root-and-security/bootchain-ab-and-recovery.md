# Bootchain A/B Slots, `UNR0` Format & Safe Recovery

**Confirmed (static `dji_update_engine` RE + live read-only dumps on N3 `fw 0900`):**
The goggles have **no recovery partition**. Redundancy consists of A/B GPT slots (`normal`, `system`, `vendor`, `scp`, `tos` + `*_2`), dual hardware eMMC boot partitions (`mmcblk0boot0`/`boot1`, 4 MiB each outside GPT containing LK + TOS), and a dual-copy `UNR0` key-value `env` partition (`16 MiB` at `mmcblk0p2`).

---

## 1. Partition Map & Brick Vectors

- **GPT (`mmcblk0p1..p24`):** `gpt`, `env`, `panic`, `factory`, `cali`, `meta_raw`, `scp`/`scp_2`, `tos`/`tos_2`, `normal`/`normal_2`, `system`/`system_2`, `vendor`/`vendor_2`, `factory_raw`, `cali_raw1`, `cali_raw2`, `cache`, `blackbox`, `userdata`, `upgrade`, `media`.
- **Outside GPT:** `mmcblk0boot0`, `mmcblk0boot1` (4 MiB each; bit-exact match to `bootarea.img` from OTA packages), and `mmcblk0rpmb` (write-once hardware — **never touch**).
- **Highest brick risks:** Corrupting both `boot0` and `boot1` (no AP BootROM recovery exists; Sparrow2 BootROM `2ca3:0040` rescues **only** the radio die), or corrupting `env`.

---

## 2. `UNR0` Key-Value Format (`env`, `factory_raw`, `cali_raw1`)

Verified live against both dual copies (`@0x0` Copy A, `@0x800000` Copy B on `env`):

| Offset | Size | Field | Notes |
|---|---:|---|---|
| `0x00` | 4 | `magic` | `"UNR0"` |
| `0x04` | 2 | `magic2` | `0x5aa5` |
| `0x06` | 2 | `pad` | `0x0000` |
| `0x08` | 4 | `reserved` | `0` |
| `0x0c` | 4 | `head_size` | `0x24` (36 bytes) |
| `0x10` | 4 | `head_crc` | `crc32(head[0x00:0x24])` with `0x10..0x13` zeroed (ISO-HDLC) |
| `0x14` | 4 | `generation` | Write commit ordinal (`B = A - 1`; bumps even on no-op writes; highest wins) |
| `0x18` | 4 | `item_count` | Number of appended KV items |
| `0x1c` | 4 | `data_len` | Total byte length of items |
| `0x20` | 4 | `items_crc` | `crc32(items[0x24 : 0x24 + data_len])` (little-endian `u32`, unauthenticated) |

Each KV item at `0x24+`: `[type u8][flags u8][klen u16][vlen u32]` + 32-byte key area (`+0x08`) + value (`+0x28`), padded to 4-byte alignment (`0x28 + align4(vlen)`).

---

## 3. A/B Slot Read & Write Chain (`dji_update_engine`)

1. **Read order (`getCurrentBootPartition @ 0x21e340`):**
   `/proc/cmdline` (`slot_suffix`) is read **first** as default → `env` (`boot_partition1/2.slot`) acts as override/mapping → `EXT_CSD` (`mmc_utils_read_boot_en`) is read **only** if both `env` items are absent.
2. **Write path (`setActiveBootSlot @ 0x21e920` + `setEnBootPartition @ 0x21e640`):**
   Updates `slot_<N>.status_active`, `slot_<N>.status_bootable`, `slot_<N>.status_successful` via `unrd_set_string` + `unrd_flush` **AND** writes eMMC `EXT_CSD[179]` via `ioctl(fd, 0xc048b300, ...)` (`MMC_IOC_CMD`) on the main block node (with `/sys/block/mmcblk0boot{0,1}/force_ro` toggles).
3. **Readback note:** `dji_update_engine`'s MD5 readback check logs `"check fail!"` on mismatch but still prints `"update ok"` — never interrupt a live flash.

---

## 4. Safe Backup, Restore & Die Rescue

- [`tools/safe-restore/safe_restore.py`](../../tools/safe-restore/safe_restore.py) implements double-verified SHA-256 partition backups and a **9-gate** restore flow (`--write`, SHA-256/size/SKU checks, active-slot guard, `--allow-bootloader`, `--allow-env`, hard `rpmb` block, rw-mount check, and mandatory post-write readback).
- [`tools/safe-restore/rescue_die.py`](../../tools/safe-restore/rescue_die.py) automates the volatile BootROM → LK rescue verification for a looping or unresponsive Sparrow2 die.
