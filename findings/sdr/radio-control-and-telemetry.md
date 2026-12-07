# Radio Control Surface, `dji_sdrs_agent`, WLM, Telemetry & GFSK (1403)

Covers the stock control plane surrounding Sparrow2 on N3/G3: `dji_sdrs_agent`, `hdvt_gnd`, `dji_wlm`, `/dev/ttyS1` runtime telemetry, `S2Whole` logs, and the GFSK `1403` module.

---

## 1. `dji_sdrs_agent` (`0x0e04` / wire `0x8e`) & `hdvt_gnd` (`0x0e00` / wire `0x0e`)

**Confirmed live & statically:**
- **DUML addressing:** Machine `0x0e` (`vt_gnd`) represents the Sparrow2 die and its AP proxies:
  - `0x0e00` (`packid 0x0e`): **`hdvt_gnd`** (the die itself). Replies `00/01` → `zv300_gls rc Ver`, `00/ff` → build `2025-04-15|21:28:56`.
  - `0x0e03` (`packid 0x6e`): **`dji_gfsk_agent`**.
  - `0x0e04` (`packid 0x8e`): **`dji_sdrs_agent`**. Directly addressable from PC on `0x8e` (`00/00` ping, `00/01` version, `00/ff` build, `06/79` 402 B fw table, `06/76` opts 0–2, and param-manager `set 0x03`/`0x01`).
  - `0x0e07` (`packid 0xee`): **`dji_wlm`** (Wireless Link Manager).
- **`dji_sdrs_agent` ownership:** Owns `/dev/ttyS1` @ 921600, `/dev/bulk_usb` (via `usbpri_host_*`), GPIO reset/power/FEM pins, and `bootctrl` (flashing the 12 images via `brload` + `fastboot`).
  - `sa_reset_pin_init` (`0x00132e70`) and `sa_reset_modem` (`0x00133240`, 11 ms pulse) reset the die on initial agent bringup, though `sa_bootctrl_task_entry` skips re-flashing an already-booted `2ca3:1020` die if `dji.sdrs_agent_service_startup=1`.
  - Has **no** IQ/FFT/spectrum commands.
- **PC → die relay chain:**
  `gadget /dev/usb-ffs/bulk` → `usbpri_slave_*` → `libduml_frwk` parser → `duss_mb_find_route_item` → `dji_sdrs_agent` (`0x0e04`) → `usbpri_host_send` → `/dev/bulk_usb` → die (`0x0e`).

---

## 2. Die `set 0x09` & Factory Console (`09/55`) Surface

Live probes on N3 (`fw 0900`) and G3 (`fw 1400`) via USB MI4 (`0x2a → 0x0e`) and `duss_event_shell` (`0/0x89` `msg_send` from `0x1c01`/`0x0e04`):

| Command | Behavior (Unlinked) | Behavior (O4 Linked) | Notes |
|---|---|---|---|
| `09/45` | `01 00 02 00 00 00 00 00 00 00` | `01 00 02 2a 03 00 00 00 00 00` | Radio/link status (`b3=0x2a` ch 42, `b4=0x03` 5.8G) |
| `09/a4` | `00 00` | `00 00` or `00 01` | Link/audience flag (`handleGndWatchModeConfig`) |
| `09/2c` | `"Sparrow"` (`f05`) / `1` (`f06`) | `"Sparrow"` (`f05`) / `1` (`f06`) | TM protocol (`54 4D 19 <field> 00 00 00 00`) |
| `09/55 0002` | `00 01 07` (`Search`) | Live CP state | Auto-test CP state (`00` Idle .. `0a` L1C_ERR) |
| `09/55 00640018 <cmd>` | Silent (`0x2a`) / `-1002` (`msg_send`) | Silent / `-1002` | Factory console gated inside the die beyond transport/source |
| `09/0d` | Silent | Ack `00` (UI-mode dependent on N3) | **Parallel surface:** acked by die, **ignored by stock UI** (`HdvtManager::modemSetChannel` via UI is authoritative) |
| `09/21`, `09/1b`, `09/40` | Silent from host | Silent from host | VT config, channel list (`65 B`), per-channel stats — internal MB only |
| `09/a5`, `09/a7` | Ack `00` | Ack `00` | Watch-mode scan/select; does not tune N3 channel |

- **G3 vs N3:** G3 (`fw 1400`) answers 11 IDs in empty `set 0x09` sweep (`00, 09, 0d, 15, 1a, 2f, 39, 5c, 27, 28, 45`), N3 answers 16 (`00, 09, 15, 1a, 27, 28, 2f, 45, 80, 94, a4, a5, a7, b8, ec, ee`). Both share identical `09/45`, `09/2c`, `09/0d` gating, and silent `09/55 00640018`.
- **Sender allowlist on die:** Only `0x0a` / `0x2a` from PC receive replies; `0x1c`/`0x2e`/`0x3c`/`0x6e`/`0xee` are ignored.

---

## 3. WLM (`dji_wlm`, `0x0e07` / `0xee`) — Why AP-Side Band Control Failed

- Ability negotiation (`0x5141`) logs named band fields (`freq_band_2_4G`, `freq_band_5_8G`, `freq_band_5_2G`, `freq_band_sub2g`, `freq_band_ham`, `band_width_0_5M..80M`) and confirmed `5.8G=1`, `5.2G=1`, `10/20M=1` with a linked drone.
- **No manual frequency control via WLM (negative finding 2026-12-01):** `manual_select_freq`/`manual_select_band` are read-only peer capability fields (zero setters in any binary). `wlm_lk_ctrl_set_sdr_param` (`0x20b200`) derives the band from Wi-Fi mode (`0x900ec`), not arbitrary MHz values.
- `wlm_test.cfg.json` property override does not enable `data_fwd`/`enable_dls` in `dji_wlm`.
- **Note on `wlm_ds_common_dump`:** The logged `freq` field is actually `recv_cnt`, and `bitrate` is `recv_bytes << 3` (log format bug in `0x19dbd0`).

---

## 4. Runtime Telemetry (`/dev/ttyS1` & `S2Whole`)

- **Runtime `/dev/ttyS1` (after AP boot):** One-way die → AP plain-text stream (`921600 8N1`), split by `<seconds.millis>` timestamps (`uart_log_store`). Carries `cp_role`/`cp state`/`sdr state`/`ssfn`, `<sdrap>[t=...]` (`ext_fc` pitch/roll/yaw, `temperature`, `link_state`), `[static][capture]` internal MB traffic, and `gfsk` stats. State transitions observed: `linked (7/6) -> transient (8/6) -> unlinked (2/4)`.
- **`S2Whole` (`iface 7`, `s2_da`):** Binary telemetry framed with magic `u16 0x64f6` + `0xB480` marker + opcode + `payload_len`. Contains 64 opcodes (~1.4M records/100 MB, e.g., `0x1020`, `0x103a`, `0x1005/07/09/0b` quad). **No raw I/Q or frequency field** (low entropy `0.5–2.1`; `{240, 480}` / `{512, 576, 640, 192}` correlate with link bandwidth).
- **`sdr_dump` (`iface 6`, `s2_sdrdump`):** Driven by `logsave_fastdump.c` / `fault_dump` (device-initiated crash dump with `` `~!@#$^&Dump Data: `` framing), explaining why blind host OUT writes time out (`ETIMEDOUT`).

---

## 5. GFSK Module `1403` (`ZV300_GFSK v48.00.07.47`)

Static RE of `zv300_1403_v48.00.07.47_20260113.pro.fw.sig` (`88,128 B`, IM\*H `PRAK` plaintext, XIP flat at `0x260`, SP `0x20006000`):
- **Capabilities:** SPI command counters (`ping`, `activate`, `upgrade`, `up41`, `up42`, `up4F`, `up81..85`), Direct Test Mode (`Enter DTM mode.`, `DTM Fix Freq:%d`), `AES-128/192/256-CCM` + `ECB` (S-box `@0x12a08`, T-tables `@0x12b08..0x13b08` mathematically verified), and `v1` framing (`APP_PAIR_STATE`, `APP_SLEEP_STATE`).
- **Refuted claims (adversarial review):**
  - The `"KEY:%02x...IV:%02x..."` string at `0x12828` is **dead data with zero xrefs** — it does not print cleartext keys.
  - Contains zero CVBS/FM/NTSC/PAL/IQ strings — `1403` is the 2.4 GHz GFSK control link, not an analog video path.
- **Safety:** DTM / TX functions are never exercised (receive-only policy).
