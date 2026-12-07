# ZV300 `01.00.0900` System Inventory & Decompilation Map

Full static inventory of the Goggles N3 (`ZV300`) `01.00.0900` system and vendor images (`1,266` files in `system.img`, `601` ELF binaries, `18 MB` `vendor.img`), all 601 ELFs decompiled offline (`335,189` functions, `645 MB` C) for reference.

---

## 1. Key Binaries & Function Counts

| Binary / Library | Functions | Subsystem / Role |
|---|---:|---|
| `libew_gls.so` | 31,798 | Embedded Wizard UI application (`1,820` debug symbols in `.gnu_debugdata`, `13,014` `Device*` exports) |
| `libapp_util.so` | 9,650 | Shared app logic, `HdvtManager::modemSetChannel`, `PushManager`, `buzzer_play`/`buzzer_stop` |
| `libduml_fastrtps.so` | 8,414 | DDS publish/subscribe middleware (`duss_ps_*`, 19 topics in `/etc/topics.json`) |
| `libduml_frwk.so` | 3,553 | DUML v1/iAP2/CAN parser, MB router (`mb_pack_message_logic`), `duss_event_shell` (`00/89`) |
| `dji_sys` | 2,636 | System orchestrator, USB gadget & power-off (`dji_sdrs_agent` shutdown relay) |
| `dji_update_engine` | 2,360 | A/B OTA engine, `unrd` + `MMC_IOC_CMD` slot switcher, `bootarea` updater |
| `dji_wlm` | 1,705 | Wireless Link Manager master (`libwlm_module_id 0x0e07`, `sdr_threshold_kbps=4000`, `lv_host_id=0x0800`) |
| `dji_glasses` | 1,197 | Main UI host process (`gs_gui_init`, `dji_display`, `vc8000d` OMX consumer) |
| `dji_sdrs_agent` | 722 | Sparrow2 die proxy (`0x0e04`/`0x8e`), `brload`/`fastboot` `bootctrl`, `/dev/ttyS1`, `/dev/bulk_usb` |
| `dji_gfsk_agent` | 246 | 2.4 GHz GFSK control link agent (`0x0e03`/`0x6e`) |
| `dji_sec` / `libdji_secure.so` | 235 / 1,047 | Security / attestation daemon & library |

---

## 2. Media, Video Decoder & Display Glue

- **Video pipeline:** `libduml_frwk.so` (`wl_prot_vdec`, `prot_type 0x14` = `usbv2`) + `libOmxWlVdecSource.so` → Hantro hardware decoder (`OMX.dji.video_decoder.avc.vc8000d`) → `OMX.dji.iv_renderer.yuv.extra_blending`.
- **EW display agent (`libewplatform_unity.so`):** `disp_agent::addFboChannel(type, ...)` maps channel types to `WaylandClientSender` (`4`), `MdcClientSender` (`5`), `VirtualSender` (`6`), and `CompositorClientSender` (default).
- **WLM link budget (`etc/wlm_cfg.json`):** SDR link `4,000 kbps`, LTE max `3,600,000 bps`, liveview min `512,000 bps`, common command `50,000 bps`, `sdr_agent_host_id 0x0e00`.
