# Goggles 3 (`ZV902`) Root Path & Hardware Comparison vs N3

**Confirmed live (Goggles 3 `e3t_zv902`, fw `01.00.1400`, build `32055`, `userdebug/test-keys`):**
1. **Session ADB root (`adb_enable.py` / toolya scan):** Sending DUML `target 0x1b`, `cmd_set 0x07`, payload `0x01` scanning `cmd_id 0x60..0x6f` succeeded at `0x60–0x64`, disconnecting on `0x65` (the success signal) and re-enumerating ~5 s later with `adb shell id` → `uid=0(root) context=u:r:su:s0`.
2. **Shared Sparrow2 SDR die:** G3 uses the **exact same `2ca3:1020` ("C5") Sparrow2 die** on its internal USB bus (`11` `ff/43/01` interfaces, `5000M`; held `4/7/8/9`, free `0/1/2/3/5/6/10`), identical `s2_fastboot.json` 12-stage boot order, identical `/etc/commands.json` (23 sets), and identical unlinked/linked `09/45`, `09/a4`, `09/0d` gating.
3. **USB composition persistence difference on G3:** Enabling ADB puts G3 into the `acm,adb` composition (`MI_00` serial + `MI_02` ADB, dropping vendor-bulk `MI_04` / DUML until `persist.sys.usb.config` / factory state is cleared and the unit is power-cycled). Note: `setup_usb.sh` chooses `acm,adb` via `mp_state=production` + `/data/wifi_factory` rather than `persist.sys.usb.config`.
4. **Blackbox RCE & `sys_perf`:** G3 `fw 1400` includes `bb_misc_path_char_whitelist_check` in `dji_blackbox` (same sanitization as N3 `fw 1000`), closing `19/31`. Statically, `sys_perf_monitor` on G3 `1400` still retains the unquoted `busybox tar -zvcf ...` sink in `u:r:dji_services:s0` (untested live on G3).

---

## 1. Hardware & Firmware Differences (G3 `ZV902` vs N3 `ZV300`)

| Feature | Goggles N3 (`ZV300`) | Goggles 3 (`ZV902`) |
|---|---|---|
| Session ADB root (`fw 0900` / `1400`) | `exp_blackbox_rce.py` (`19/31`) | `adb_enable.py` (`0x1b`, `07/60..65`) |
| Sparrow2 die & `dji.json` | `2ca3:1020` C5, 11 interfaces, `wa520` | Identical `2ca3:1020` C5, 11 interfaces, `wa521` |
| Video transport (G3↔O4 Pro verified) | USB `2-1:1.0/1.3 → wl_prot_vdec → Hantro` | Same USB `wl_prot_vdec` path (not MIPI switch) |
| Pixelworks Iris6 (`irisdbgd`, `i2c-8`/`i2c-1 @ 0x26`) | Absent | Present (modes `1|2|4|6`) |
| CPLD (`2803`) + dual OLED panels | Absent | Present (`v22.11.11.52`) |
| `/etc/plugins.conf` (`dcam` passthrough camera) | Absent | Present (`49,580 B`) |
| `gui_input.json` key mapping (`158/28/108/103/106/105`) | 5 devices (`gpio/omc/wheel/ext_touch/ext_key`) | Identical 5 devices & key mappings (100% mod-compatible) |
| `dji_display` ioctls (`/dev/dji_display`) | Shared E3T display driver | 51 `'I'` ioctls verified in `libdji_display.so` |
| `dji_config_store` (`/system/bin/dji_config_store`) | Label `system_file` (no `_exec`) | Label `system_file` (no `_exec`) |

---

## 2. Sparrow2 SDR Verification (G3 `fw 01.00.1400`, build `32055`)

All Sparrow2 SDR stages have been executed and verified live on retail Goggles 3 (`e3t_zv902`, `fw 01.00.1400`, build `32055`) from a Windows host (`libusb-win32` `MI_04` endpoint selection + WSL2 toolchain):

1. **Sparrow2 firmware images (distinct build from N3 `01.00.0900`):**
   - `/vendor/modem_firmware/sparrow2/` images differ in size/SHA-256 from N3 `0900`: `ap.img` (`317,344 B` vs `298,688 B`), `l1c.img` (`644,736 B` vs `547,616 B`), `cp.img` (`509,312 B` vs `411,200 B`), `dsp.img` (`255,648 B` vs `358,784 B`), `bootarea.img` (`131,072 B`), and `scp.img` (`46,816 B`).
2. **Identical boot & memory architecture:**
   - LK fastboot `tbb` (`0x6110bcc4`, volatile bypass `mb 0x6110bcc9 0x57`), AP ITCM free slot (`0x00051000`), former LK SRAM `.bss` (`0x61180000`), unused MPU region `R12` (`n_used=12`), SHARERAM I/Q DMA target (`0x731d8000`), `gpio0` reset, `/dev/ttyS1` LK console, 12-stage `/etc/s2_fastboot.json`, and `/system/bin/brload` match N3.
3. **G3 `01.00.1400` verified AP & L1C symbols (`-DTARGET_G3_1400`):**

| Symbol / Register | G3 `01.00.1400` Address / Value | Notes |
|---|---|---|
| `do_system_init` `omc_init` slot | `0x00000898` (stock `0x0000a625`) | Patched to `0x00051001` (`odji_omc_hook`) |
| `AP_LOG` / `KAL_TASK_CREATE` | `0x00006409` / `0x0001e3d1` | Thumb-2 (`bit0=1`) |
| `VTASK_DELAY` / `XTASK_GET_TICK` | `0x00031809` / `0x000350ed` | Thumb-2 (`bit0=1`) |
| `DEV_FIND_NAME` / `OPEN_ID` / `READ` / `WRITE` | `0x0000e311` / `0xe36d` / `0xe399` / `0xe425` | `usb0bulk10` I/O |
| `L1C_DUMP_BASE_PTR` / `L1C_RXDFE_DUMP_CTL` | `0x71202780` (`-> 0x50020000`) / `0x71203634` | Identical struct offsets as N3 |
| `L1C_RF_CUR_NF` | `0x71248f7c` | `cur_bw << 16 \| cur_nf` readback |
| `g_link_ctx` stock scan slots | `0x71286ab0..c8` (`0x00040a00`, `0x08560001`, `0x5`, `0x00040a00`, `0x00050856`) | Restored by `CMD_RESTORE_DIGITAL` (`cmd=14`) |
| L1C Band 4 expansion (`5470.5–5969.5 MHz`) | `0x71047078..90` & `0x710493f4..940c` | Halfword-aligned counts (`band[6].count=0x0227` preserved) |

4. **Hardware difference & live measurements:**
   - **Active `RXDFE` chains:** Unlike N3 (`za530_lite`, where only `RXDFE2/3` tick), all 4 `RXDFE0..3` chains (`0x520410b8..40b8`) tick at `1000 Hz` on G3 (`wa521`). Probing `ant=0x03` (`RXDFE0+1`) confirmed all 4 chains receive 5.8 GHz (NTSC VTX `15.5 kHz` H-sync `8.1x` over noise), while `RXDFE2/3` (`ant_mask=0x0c`) capture works identically.
   - **Bringup & USB 3.0:** Clean `s2_ap_bringup.py` (all 12 stages OK, `2ca3:1020` `speed=5000 Mbps`, pre- and post-`sdrs_agent` `PING OK`, `dump_id=0xc4670000`, `rxdfetop/rfc_id=0xc4680000`, `dump_dst=0x731d8000`), up to **`27.47 MB/s`** USB 3.0 `bench` (`8 MiB` in `291.2 ms`), **`25.52 MB/s`** `CMD_IQ_STREAM_RAW` (`8 MiB` in `313.5 ms`), receive-only `TXDFE` guard `rb=0xe0000001`.
   - **Tuning, I/Q, Live VTX & Daemon:** Raceband R1 (`5658.5 MHz`, `92 ms`), R4 (`5769.5 MHz`, `140 ms`), R8 (`5917.5 MHz`, `163 ms`); live `15.36 MSPS` (`bw=4`, R8 `+36.5 dB` PSD delta over R1 on `ANT2`) & `30.72 MSPS` (`bw=5`) I/Q captures; **live over-the-air 5.8 GHz NTSC VTX video decode** (`5805 MHz` / Band A4, `-38 dBm`, `s2_sdr_daemon --analog 5805` -> `hsync=70..154`, `vsync=1..2`, `cvbs=1`); 47/67-ch hardware scan (`-91` to `-51 dBm`), `OSDR` `640×360` canvas, and `<100 ms` `set-mode digital` / `CMD_RESTORE_DIGITAL` resuming live O4 hopping (`0x00050856` ↔ `0x00040a00`).
