# Sparrow2 SCP Firmware (`scp.img` / `BLM0`) — First Plaintext Analysis

**Status:** ⚠️ static (offline decrypt + strings/disassembly; no hardware required)
**Applies to:** G3 `fw 1400` SCP (`scp.img` → chunk `BLM0`, 46,188 B); scp plaintext is
checksum-invariant across the G3/N3 generations (see
[`sparrow2-container-encryption.md`](sparrow2-container-encryption.md) §2), so this is also
the N3-era SCP.

---

## 1. Identity & runtime

| Item | Value |
|---|---|
| Framework | **ARM SCP-firmware** (open-source; `fwk_module_init`, `fwk_module_bind`, `fwk_module_check_call`, `fwk_module_get_state`, `fwk_thread_put_event`, `fwk_notification_subscribe/notify`) |
| Core / memory | Cortex-M-class, runs from SRAM at **`0x5FFEC000`** (string `sram-0x5FFEC000`), reset vector `0x000000e9`, initial SP `0x0000fc00` |
| Build | `S2_local_build_Debug`, `v2.3.0_2023-03-28_12-19-23-daily_build/eagle-v00.05.39.06-20230310010013-1-gad8dbe9e-dirty` — identical build string to the AP image (built together) |
| Boot | `Entered ROM Firmware` → SCP-framework init; manages the M7 (`M7 enter WFI 0x%x timeout`) |
| Console | UART `board-uart1`, `DWAPB_UART` (DesignWare), `RAM_LOG` ring (`log_pos:%d`, `log_full size:%d`, `readl log from sram`), panic console (`panic_console# `, `enter scp panic console:`, `wait for input...`) |
| Modules/elements | framework ops: `init_module(s)`, `bind_module(s)`, `start_module(s)`, `init/bind_elements`, `check_irqs`, `put_event`, `process_next_event`, `__fwk_thread_init`, `__fwk_notification_init` |
| Fault handling | `Dump stacked registers:`, `PSR : 0x%x`, `current LR : 0x%x`, `current sp : 0x%x`, `m0 have entry exception`, `start/end dump fault stack`, `m0 wdt exception` |

## 2. SCP console command set (the S2's power-domain control surface)

| Command | Prototype / notes |
|---|---|
| `pd_get` | `pd: %s is off`, `pd: %s state has error`, `Not supported pd_id`, `name:%s pd_id:%d` |
| `pd_set` | `power on pd %s failed`, `power off pd %s failed`, `power set pd %s success` |
| `pd_list` | `pd test support list:` |
| `pd_start` | `denied by driver.`, `state:%s` |
| `reset` | `reset cmd: %d`, `unsupport reset type`; subcommands include `reset test` |
| `suspend` | `suspend test`; `system_pre_suspend`, `system warm reboot...` |
| `wake_irq_set` | `scmi_wakeup_irq_set_handler`, `sleep_irq_test 0(disable)/1(enable)` |
| `writel` / `readl` | `writel val addr(32-bit)` / `readl addr(32-bit)` — **arbitrary MMIO peek/poke from the SCP console** |
| `help` | `help cmd_name`, `Commands supported:`, `command prototype:%s` |
| misc | `m0_sw_rst`, `sys_rst`, `sys_reset`, `config_reset`, `reset_dly_req_irq`, `dw_timer`, `uart_log`, `readl log from sram`, `config_reset`, `sw_state/clk_state/iso_state/rst_state/crg_scctrl:%x` |

## 3. Power domains & system entities (strings = live entity list)

`OSPM`, `SERVICE_AP_RTOS`, `IPCM_NSEC`, `MODEM_SUBSYS`, `CP_DSP`, `CP_VIRTUAL`,
`M0_watchdog`, `M0_timer`, `M0_NOTIFY`, `M0_SYSTEM`, `GLB_RST_REQ`, `PERI_WDT0..3_REQ`,
`DJI_SYSTEM_POWER`, `POWER DOMAIN`, `SLEEP`, `OSPM`, `SCMI`, `PSCI`, `IPCM`, `PMCTRL_V0`,
`MANAGEMENT`, `OTHER`.

Protocols present: **SCMI Power Domain Management Protocol**, **SCMI Wakeup Irq Management
Protocol**, PSCI, IPCM, PMCTRL_V0. The SCP is an M0-class core managing the M7 radio AP's
power domains (`m0_sw_rst`, `M7 enter WFI 0x%x timeout`, `m0 wdt exception`).

Error table (framework): `SUCCESS E_PARAM E_ALIGN E_SIZE E_HANDLER E_ACCESS E_RANGE E_TIMEOUT
E_NOMEM E_PWRSTATE E_SUPPORT E_DEVICE E_BUSY E_DATA E_STATE E_INIT E_OVERWRITTEN E_PANIC`.

## 4. Why this matters

- The SCP is the S2's **power-domain/system manager** (M0-class, SRAM `0x5FFEC000`): every
  power-gating decision for the radio AP (M7), CP, DSP and peripherals goes through its
  `pd_*` surface. Its console (`writel/readl` at arbitrary addresses) is the S2's most direct
  hardware-introspection path — from the **radio** side, orthogonal to the AP-side ADB/USB
  surface the project normally uses.
- Same daily-build string as the AP (`v2.3.0_2023-03-28`) → SCP and AP are built and shipped
  together; per-release SCP diffs track AP changes.
- scp plaintext is checksum-invariant across N3/G3 generations
  ([`sparrow2-container-encryption.md`](sparrow2-container-encryption.md) §2) — this analysis
  covers both products.
- The SCMI/PSCI/IPCM/PMCTRL protocol set documents how the M7 AP negotiates power states —
  directly relevant to the S2's low-power RX behavior (idle scan duty cycles etc.).
