# Sparrow2 Radio Die Architecture, BootROM, LK Console & Plaintext Extraction

**Confirmed live (retail Goggles N3 `e3t_zv300`, fw `01.00.0900` build `29024`, and Goggles 3 `e3t_zv902`, fw `01.00.1400` build `32055`, `SE_PRODUCT_LCS`):**
1. **Internal USB 3.0 topology:** The booted Sparrow2 die ("C5") enumerates on the goggles' internal xHCI bus (`2-1`) as **`2ca3:1020`** (`5000 Mbps`, USB composite class `EF`, 11 vendor-specific `ff/43/01` interfaces). Interfaces **4, 7, 8, 9** are held by `usbfs` (`dji_sdrs_agent`), while **0, 1, 2, 3, 5, 6, 10** are unclaimed. Goggles 3 (`ZV902`, fw `1400`) shares the exact same `2ca3:1020` C5 die and 11-interface map.
2. **Volatile BootROM → LK recovery/entry path:** Stopping `dji_sdrs_agent` (`setprop dji.sdrs_agent_service 0`) and pulsing `gpio0` (`0 → 11 ms → 1`) resets Sparrow2 into BootROM **`2ca3:0040`** on USB bus `1-1`. Our freestanding `usbfs`-only loader [`sdr/die-usb/die_probe.c`](../../sdr/die-usb/die_probe.c) executes the full `brload` handshake (`enuflag 0x7c2a5260`, `'D'` → `'J'` → `'I'`), bringing up Little Kernel (LK) fastboot **`18d1:d00d`** (`product: eagle-fpga`, `version: 0.5`).
3. **Interactive LK UART console (`] `) on `/dev/ttyS1` (921600 8N1):** During the volatile LK window, `/dev/ttyS1` is a bidirectional console with **20 built-in commands** (`help`, `dw`/`dh`/`db`, `mw`/`mh`/`mb`, `fw`/`fh`/`fb`, `mc`, `hexdump`, `hexdump8_ex`, `chain <addr>`, etc.).
4. **100% plaintext decryption of all 6 Sparrow2 firmware images:** By staging stock signed images through LK's `fastboot flash` (which verifies and decrypts them in RAM using the die's own hardware keys) and reading RAM via [`sdr/sparrow2_lk_dump.py`](../../sdr/sparrow2_lk_dump.py), N3 (`1.77 MB`) and G3 (`lk_bllk`, `ap_bllk`, `l1c_bllk`, `l1c_seg1`) images were dumped live in plaintext (`mb 0x6110bcc9 0x57` patch is identical on N3 `0900` and G3 `1400`). G3 uses a newer firmware build (`ap.img` `317,344 B`, `l1c.img` `644,736 B`, `cp.img` `509,312 B`, `dsp.img` `255,648 B`, `bootarea.img` `131,072 B`, `scp.img` `46,816 B`).

**Untested / Scoped:** `cmd-addr` validation in unsigned `SDRH` modules via `fastboot flash`.

---

## 1. Internal USB & Reset Hardware Map

| Item | Value | Notes |
|---|---|---|
| Booted Sparrow2 USB ID | `2ca3:1020` ("C5") | USB 3.0 SuperSpeed (`5000M`), bus `2-1`, 11 `ff/43/01` interfaces |
| Active stock interfaces | `4` (`/bulk/s2`), `7` (`s2_da` / S2Whole), `8` (`s2_remotefile`), `9` | Held by `dji_sdrs_agent` (`usbfs`) |
| Free stock interfaces | `0, 1, 2, 3, 5, 6, 10` | `iface 6` (`s2_sdrdump`) is device-initiated crash dump; `iface 10` (`usb0bulk10`) is used by our AP hook |
| Reset pin (`dji.json`) | `reset_pin` `g0/p0/i0` → `/sys/class/gpio/gpio0` | Active-low `11 ms` pulse resets die to BootROM (`1-1`, `2ca3:0040`) |
| BootROM USB ID | `2ca3:0040` | `ff/ff/00`, `EP 0x01` OUT / `EP 0x81` IN, 64 B max packet; flaps (~1.8 s on / ~2.8 s off) until `enuflag` |
| LK fastboot USB ID | `18d1:d00d` (Google VID) | `ff/42/03`, `EP 0x01`/`0x81`, 512 B; `getvar:all` returns `version: 0.5`, `serialno: 0x123456`, `kernel: lk`, `product: eagle-fpga` |

> **Why stock `/system/bin/brload` fails from `su:s0`:** `brload` uses `libusb` and returns `rc=1` (likely `GET_CAPABILITIES` xperm restriction in `su:s0` vs `dji_services`). Raw `usbfs` ioctls in `die_probe.c` bypass `libusb` and succeed deterministically.

---

## 2. BootROM Handshake (`brload`) & `SDRH` Container

Reconstructed statically from `/system/bin/brload` (byte-identical on N3 `1000` and G3 `1400`):

1. **Bulk OUT `EP 0x01` (4 B):** `enuflag = 0x7c2a5260` (LE `60 52 2a 7c`).
2. **Bulk IN `EP 0x81` (1 B):** Wait for `'D'` (`0x44`).
3. **Bulk OUT `EP 0x01` (16 B header):**
   - `+0x00` `u32`: `0x7c2a5242` (`"BR*|"`)
   - `+0x04` `u32`: `file_size` ($\le \text{0x38000}$ / 229,376 B; `bootarea.img` is `0x20000` / 131,072 B)
   - `+0x08` `u32`: `sum32` ($\sum \text{u32\_le}(\text{image}[4i])$)
   - `+0x0c` `u32`: `(0x7c2a5242 + file_size + sum32) & 0xffffffff`
4. **Bulk IN `EP 0x81` (1 B):** Wait for `'J'` (`0x4a`).
5. **Bulk OUT `EP 0x01`:** Send full `bootarea.img` payload.
6. **Bulk IN `EP 0x81` (1 B):** Wait for `'I'` (`0x49`). (Acknowledgements literally spell `D-J-I`.)

### Plaintext `SDRH` Modules (`pwr.bin`, `ipc.bin`, NVRAM)
- `SDRH` v1.3 containers carry dual XOR checksums (`w[8..11] -> w[12]` and `code ^ addr ^ off ^ len -> cksum`) plus an 18-byte trailer (`u16` + `"SDRH\0"*...`).
- `pwr.bin` (`0x73000000`, 15 × 8,192 B): signed `int8` power tables (`-100` / `0x9c` = disabled sentinel), **not** ASCII strings.
- `ipc.bin` (`0x61000000`, `0xdeadbeef`): defines 25 shared IPC queues across Sparrow2's four cores (`AP`, `CP`, `L1C`, `DSP`).

---

## 3. Interactive LK UART Console (`/dev/ttyS1`)

Configure host/E3T UART before reading/writing:

```sh
stty -F /dev/ttyS1 921600 raw -echo -iuclc
```

Verified 20-command `] ` menu:
- Memory read: `dw`, `dh`, `db`, `hexdump`, `hexdump8_ex`
- Memory write/copy: `mw`, `mh`, `mb`, `fw`, `fh`, `fb`, `mc`
- Execution & utility: `chain <address>`, `sleep`, `sleepm`, `run_test`, `mtests`, `crash`, `stackstomp`, `help`

Reading `0x61100000` recovers LK's decrypted Cortex-M7 vector table (`SP=0x61116440`, `Reset=0x61100de1`, `HardFault=0x61100da5`). Fastboot staging order (`etc/s2_fastboot.json`, 12 partitions): `modem-pub_key`, `scp`, `info`, `amt`, `pwr`, `cpnvram`, `rfnvram`, `ipc`, `dsp`, `l1c`, `cp`, `ap`.

---

## 4. Plaintext Firmware Memory Map (Decrypted Live on Retail N3)

By staging images without jumping (volatile byte patch `mb 0x6110bcc9 0x57` in LK's `tbb` dispatch table prevents `flash:modem-sparrow-ap` from chaining immediately into `ap.img`), all 6 firmware binaries were dumped in plaintext:

| Core / Binary | Load Address | Architecture / Key Subsystems |
|---|---|---|
| **LK** (`lk_bllk` / `lk_blfa`) | `0x61100000` / `0x00057000` | Little Kernel bootloader (`eagle-fpga`), fastboot, UART console |
| **AP** (`ap_bllk`) | `0x00000400` | FreeRTOS Cortex-M7 `r0p1`, CherryUSB (`usb0bulk0..10`, `usb0video3`), `logsave_fastdump.c` (`usb0bulk6`), `fwd_svc_data.c` (`usb0bulk7`), `09/55` auto-test |
| **L1C** (`l1c_bllk` / `l1c_seg1`) | `0x71000000` / `0x73018000` | PHY/DFE controller, `RXDFE` dump engine (`0x50020000` / `0x52081000`), `g_link_ctx`, Band 4 table (`0x71047e0c`) |
| **CP** (`cp_bllk` / `cp_seg1`) | `0x70000000` / `0x73078000` | Higher MAC / RRM / AMT (`rrm_dl_freq_sel.c`, `hlc_amt.c`, `local_cmd.c`, `channel_api.c`) |
| **DSP** (`dsp`) | (DSP core RAM) | Signal processing core |
| **SCP** (`scp_blm0`) | (SCP core RAM) | System Control Processor (`scp_console#`: `pd_list`, `pd_get`, `pd_set`, `MODEM_SUBSYS`, `CP_DSP`) |

**Restoration:** `setprop dji.sdrs_agent_service 1` (or power-cycle) resets and re-boots stock `2ca3:1020` in ~3–8 s. Nothing is written to flash.
