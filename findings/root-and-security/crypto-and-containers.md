# Container Encryption (`IM*H` v2 / `UFIE`), Flight Logs & Credentials

Summary of static and cryptographic findings across firmware containers, keys, flight records, and service credentials.

---

## 1. Firmware Container Encryption (`IM*H` v2)

| Component / Version | `enc_key` / Slot | Payload State | Notes |
|---|---|---|---|
| ZV300 `0112`–`1000` system modules (`2805`) | *(empty)* / `PRAK` | **Plaintext ZIP** (`system.new.dat.br`) | Unpackable offline with `dji_imah_fwsig -u -f` (`PRAK` RSA-3072 signature key > 2021-09 is private; 12 PRAK-2021-09 PSS/PKCS1v1.5 combos 0/12). |
| ZV300 **`1100` & `1300`** system modules (`2805`) | **`UFIE`** | **Encrypted** (entropy `8.00`) | None of the 6 leaked UFIE keys (`2018-01`..`2021-08`) decrypt `1100`/`1300`. `zv300.cfg.sig` (`3,360 B`) remains plaintext XML with `antirollback="0"`, `enforce="0"`, and `md5_unsign` (`db240754...` for `1100`, `c98c86ef...` for `1300`). |
| Sparrow2 radio blobs (`ap/cp/dsp/l1c/scp.img`, `bootarea` bootloader) | `TBIE` / `TKIE` / `FCIE` (`STUE`/`UFIE`) | **Encrypted** (per-file random `0x38` nonce, 16-byte CBC or CTR; **not ECB**) | Plaintext recovered live via Sparrow2 LK fastboot RAM staging (`findings/sdr/sparrow2-architecture.md`). Offline `0x180` auth block does not match RSA-1024/2048 PKCS#1 against bootarea moduli. |
| Sparrow2 `pwr/amt/ipc/nvram/share_info` | `SDRH` v1.3 | **Plaintext** | Dual XOR checksums (`sparrow2-architecture.md` §2). |
| Bootchain 864-byte header blob (`boot0`) | Custom `0x60` header + `701 B` body | **Encrypted** | 68 offline AES-ECB/CBC combinations across 14 published keys yielded 0 structure hits; likely wrapped with family TEE material. |

- **Sparrow2 offline blob stability:** Across all 8 archived ZV300 releases (`0112`–`1000`), the 5 radio images (`ap/cp/dsp/l1c/scp`) have **identical plaintext checksums** (`0x98` in `IM*H` v2) — only the per-file nonce differs. Only the Sparrow2 bootloader updates across releases (`0300+`).

---

## 2. Flight Record (`flight_record/*.txt`) & Credentials (Static RE)

- **`flight_record/*.txt` container (solved statically 2026-11-29):** Standard DJI flight log **v14** (`details` + per-record XOR cipher layer); decodable offline using recovered header/record framing. Raw flight logs must never be committed.
- **`dji_ftpd` & credentials:** `dji_ftpd` enforces an auth gate requiring `/etc/ftp.conf` (absent on retail N3 stock `/etc/`, though session credentials appear in DUML log-info flows).
- **App key / whitebox store:** Whitebox credential tables in DJI Fly / Assistant 2 were analyzed statically; no unauthenticated `open_api` key exists without an account/login flow.
