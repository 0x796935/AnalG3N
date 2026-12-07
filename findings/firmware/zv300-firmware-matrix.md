# ZV300 Firmware Matrix (`0112`–`1300`), Security Audit & Downgrade Routes

Comprehensive comparison of DJI Goggles N3 (`ZV300`) firmware releases `01.00.0112` through `01.00.1300`.

---

## 1. Verified Package Archive (`ZV300`, `antirollback = 0` on all)

| Version | Package File | Size (B) | SHA-256 | ELF Count | Payload Crypto | Root Status |
|---|---|---:|---|---:|---|---|
| `01.00.0112` | `V01.00.0112_zv300_dji_system.bin` | 206,100,480 | `F379AFD95B38C53B952686D4D4163056F3849EBADE67FE41CE56EAE41A258313` | 600 | Plaintext ZIP | Binary-identical system to `0200` |
| `01.00.0200` | `V01.00.0200_zv300_dji_system.bin` | 206,100,480 | `04296C06000498D429118AAE09BE5222B8B3AD8DDEF6E98C7FB32911DF290712` | 600 | Plaintext ZIP | Identical to `0112` |
| `01.00.0300` | `V01.00.0300_zv300_dji_system.bin` | 206,776,320 | `6F607603153081FFA7A1F8C6D3E57FC3A5AC595CC4313EB5BA6DB5880FAD9C69` | 600 | Plaintext ZIP | 91 changed files |
| `01.00.0400` | `V01.00.0400_zv300_dji_system.bin` | 208,291,840 | `FCD17B42EF06183E5BCFE454F6D87CB034B9028A924C4425B0FCE29796D081ED` | 600 | Plaintext ZIP | 85 changed files |
| `01.00.0500` | `V01.00.0500_zv300_dji_system.bin` | 208,435,200 | `C753D6CABD030F5C1F7C7B799CDBEBAC450F15FACED48EFAE8931BF438784FC6` | 600 | Plaintext ZIP | 102 changed files |
| `01.00.0600` | `V01.00.0600_zv300_dji_system.bin` | 212,264,960 | `2B6091F730F9E002E5DCABB92DEA8B2E3A79AD867DA6352DED72E3BA94C668EF` | 600 | Plaintext ZIP | 114 changed files |
| **`01.00.0900`** | `V01.00.0900_zv300_dji_system.bin` | 222,156,800 | `21E352920CECD774B3CF4D7CB9D62E9C6B3148B8613E76A0BA6D71EACD3D59E0` | 601 | Plaintext ZIP | **Target root build (`19/31` RCE active)** |
| `01.00.1000` | `V01.00.1000_zv300_dji_system.bin` | 222,412,800 | `BCECE3F22A24EF3D0D1EB2FBC57FA8687C3A176458E6250ADE26EE46B631040B` | 601 | Plaintext ZIP | `19/31` sanitized; `sys_perf` hooks survive OTA |
| `01.00.1100` | `zv300_2805_v10.00.62.25_...sig` | 223,251,040 | `a4ee4c17...89cb8` | — | **`UFIE` encrypted** | `antirollback=0`, `md5_unsign` `db240754...` |
| `01.00.1300` | `zv300_2805_v10.00.67.15_...sig` | 295,949,920 | `8ab88840...872c` | — | **`UFIE` encrypted** | `antirollback=0`, `md5_unsign` `c98c86ef...` |

---

## 2. 12-Dimension Audit (`0112` → `1000`) & `0900` → `1000` Diff

- **Security baseline across all 8 plaintext releases (`0112`–`1000`):**
  - 41 init services, SELinux policy, `dji_fw_verify`, and `check_secure_debug` remain identical.
  - `otacerts.zip` uses standard AOSP **testkey** (`CN=Android`, valid through 2035) across all versions.
  - `/xbin/su` (`04750 root:2000`), `/xbin/procmem` (`06755`), `gdbserver`, `strace`, `tcpdump`, `fastboot`, `kexec`, and 149 test binaries remain present in all builds `0112`–`1000`.
- **`0900` → `1000` diff (`91` modified files, `0` added/removed):**
  - `dji_blackbox` (+1,176 B) added `bb_misc_path_char_whitelist_check` (`0x381f0`, 360 B), called from all three export paths (`0x60608`, `0x60a6c`, `0x62b2c`).
  - `dji_wlm` added a 12–20 B length check in `wlm_link_switch_handler`; `libwlm.so` and `dji_sdrs_agent` had **0** changed functions.

---

## 3. Downgrading to `01.00.0900`

Because `antirollback="0"` and `enforce="0"` remain set even in `01.00.1300`, downgrading an unrooted N3 to `01.00.0900` is supported via **DJI Assistant 2 (Consumer Drones Series)** under **GOGGLES → Firmware Update** (select `01.00.0900` and flash; verify SHA-256 first if archiving offline). Note: `enable_storage_upgrading` is disabled in `/system/etc/upgrade.json`.
