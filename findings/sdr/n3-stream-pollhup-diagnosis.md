# N3 analog-stream blocker — diagnosis (yi5-handover, 2026-12-12)

**Verdict:** the sole blocker is **not a wrong offset / transfer size**. It is an **N3-specific
USB-TX reliability gap**: the hooked AP (`2ca3:1020`) **drops off the internal USB bus mid-epoch**
(`site=13 rc=20` = `POLLHUP`). The G3 TX big-request pool upgrade that makes sustained streaming
stable is compiled out on the N3 build. Everything else on the N3 works.

> **SWARM CORRECTION (2026-12-11, 3 Opus agents: code RE + adversarial review).**
> 1. **Mechanism is most likely a DIE RESET, not a bare link drop.** The un-upgraded stock TX path
>    costs ~20 M7 cycles/byte (`s2_ap_hook.c:318`); it saturates the M7 -> the radio's stock tasks
>    starve -> the die's ~2500 ms soft watchdog resets the chip (`reboot_reason 23 glb_rst_by_glb_sw`)
>    -> `2ca3:1020` disappears -> POLLHUP. Evidence: recovery is a FULL re-flash ("Sparrow2 hook lost"
>    x59) = the die lost its volatile RAM image = it reset; a DWC3 renegotiation would not wipe the
>    hook. Matches the documented DUAL reason-23 drop in `NIGHT_REPORT-2026-12-10.md:81/216` and
>    `s2_sdr_daemon.c:4218`. The "DWC3 link drop" framing below is only the fallback if the reason-23
>    test is negative. Same root cause (G3-only pool), same proper fix.
> 2. **Not clean single-chain.** In AUTO (`antenna=0`) the daemon fires a 4 ms dual-chain diversity
>    "blitz" nearly every field (236 blitz lines vs 5 streaming; 10/11 drops land right after one), so
>    dual-chain DMA churn is a live second trigger — it is NOT excluded by `antenna=0`.
> 3. **The proper fix is BLOCKED.** RE confirmed `sdr/dumps/ap.bin` is the **G3** image, so N3 pool
>    addresses are not derivable here — pull a decrypted N3 `ap.img` (LK `mb 0x6110bcc9 0x57`); see
>    `findings/sdr/n3-usb-pool-addrs.md`.
> **Run the 3 zero-rebuild tests in "Fix" FIRST.** The applied `cap=1` mitigation and the new
> `set-bigreq` toggle are untested and likely non-decisive on N3 (`cap=1` doesn't cut M7 cost;
> `set-bigreq` is inert on N3 — its only consumer is the G3-only pool upgrade).

## What is already proven working on N3 (do not re-chase)
Install (flat `/vendor` + DUML-RCE launch), menu, display surface + HUD on the LCD, mod loading,
RF arming (`SETUP OK`, `die=Sparrow2-Analog-RX`), RF scan (real VTX hits), and the **I/Q read
path** — `iq_inspect.py` captured real I/Q, so RXDFE/DMA offsets are N3-correct
(`DUMP_CTL 0x71202e64`, `IQ_DUMP_DST 0x731d8000`, fallback `0x50020000`; hook §run_iq_capture).

## The blocker, decoded
- All 11 failures in `sdr-daemon.log` are `site=13 rc=20`. Nothing else.
  - `site=13` = `s2_sdr_daemon.c:2572`: `ppoll` returned POLLHUP/POLLERR on the usbfs fd.
  - `rc=20` = `revents` = `POLLOUT|POLLHUP` (0x04|0x10). Daemon's own note: `s2_sdr_daemon.c:4235`
    "13 = POLLHUP: die gone".
  - **Meaning: the USB device physically disappeared mid-transfer — an AP-side reset/link drop,
    not a protocol or size error.**
- `got=` is random across the run: 24576, 75776, 172032, 294912, 303104, 368640, 557056, 679936,
  761856, 778240, 835584 of **843776** (3%→99%). A random drop point ⇒ **not** a fixed wrong size.
- `843776 B = 82.4 ms @ 10.24 Msps`, single-chain S8 = `FM_EPOCH_PAL_10M_B` (`s2_sdr_daemon.c:2185`).
  The daemon requests one continuous ~82 ms epoch per read (`:4109`). Correct for N3; not the fault.
- `analog.conf: antenna=0` ⇒ **single antenna**, so this is **not** DUAL/MRC overrun (the
  `cur_ant>=5` fallback at `s2_sdr_daemon.c:4220` does not apply, and never fired). The G3 runs
  single-chain clean — but see the SWARM CORRECTION: in AUTO the daemon fires dual-chain diversity
  blitzes nearly every field, so the N3 is NOT streaming clean single-chain; that churn is a second
  candidate trigger.

## Root cause (N3-specific, in `sdr/s2_ap_hook.c`)
The USB-TX **big-request pool upgrade** is **G3-only**:
- `usb_tx_pool_upgrade()` + the stock `USB_POOL_GET/PUT` ROM addrs (`0x21bd9`/`0x21ca9`) are inside
  `#ifdef TARGET_G3_1400` (`:316`–`:354`, no `#else`).
- Its call `if (flags & 4096u) usb_tx_pool_upgrade(dev);` is G3-only (`:2003`–`:2005`).
- The per-`DEV_WRITE` cap clamp (`cap = USB_REQ_BIG_SZ/TX_SLOT_BYTES`) is G3-only (`:382`).

Consequence on N3:
- The daemon still sets `FM_FLAG_BIGREQ` (`g_bigreq=1`, `s2_sdr_daemon.c:2310`/`:4011`), but the hook
  ignores it → the TX pool stays at the **stock 2048 B** request size.
- The TX coalescer still batches **up to 8 × 8192 = 64 KiB per `DEV_WRITE`** (`cap=8`, `:380`), and
  `usb_send_all` passes that as a single ≤64 KiB `DEV_WRITE` (`:2728`, N3 `DEV_WRITE`=`0xe5e1`).
- So N3 streams ~10 MB/s continuously through the un-upgraded stock pool with oversized writes —
  exactly the condition the G3 pool upgrade was written to remove. Under sustained load the stock
  USB stack under-runs / exhausts its request pool and the DWC3 link drops → `POLLHUP` at a random
  point. The G3 avoids this because the pool is swapped to 24 KiB buffers and each write is capped.

## Why "the chip offsets are wrong" is half-right
The Sparrow2 fw **is** different on N3 (`fw_offset`: `[NEW_SPARROW2_FIRMWARE]`, all images DIFF) and
`libew_gls.so` symbols are shifted (`vmt_uav_switch -0xa9e9c0`, `got_get/set_uav -0x9a7f30`). But
those shifted offsets are the **HUD / display-hook** injection points, not the stream. The I/Q
*read* offsets are already N3-correct (verified). The stream blocker is a **compiled-out code path**,
not a bad address.

## Fix — in order of effort
**Run these 3 zero-rebuild tests FIRST — they decide the mechanism and whether any rebuild helps:**
- **0a (die-reset vs link-drop):** after a POLLHUP, read the die's radio log for reset reason **23** /
  "CP assert" / "last wakeup tick" via the daemon's `readmem`. PRESENT → the die is resetting (M7
  starvation) → the pool port is the fix and `cap=1` will NOT help. ABSENT (USB drops, die stays up)
  → a genuine link drop → chase DWC3.
- **0b (sustained-TX vs diversity churn):** `echo "set-antenna ant2" >> /data/local/tmp/odji/analog.cmd`
  (or `rx1`) — pins single-chain AND disables the per-field diversity blitzes. POLLHUP STOPS →
  blitz/dual-chain churn is the trigger (pool port won't fix it). CONTINUES → sustained single-chain
  TX pressure confirmed.
- **0c (load sanity):** `echo "set-vmode 1" >> …/analog.cmd` → 7.68 Msps + 2:1 decim + 622592 epoch.
1. **Proper fix (if 0a/0b point at the pool):** port `usb_tx_pool_upgrade()` to N3 (24 KiB pool + cap
   clamp, as on G3). **BLOCKED:** `sdr/dumps/ap.bin` is the G3 image (RE-confirmed), so the N3
   `pool_get`/`pool_put`/`dev+0x98`/stock-capacity values are not derivable here — pull a decrypted
   N3 `ap.img` (LK `mb 0x6110bcc9 0x57`); exact procedure + byte-signatures in
   `findings/sdr/n3-usb-pool-addrs.md`.
2. **Applied but UNPROVEN** (in tree, uncommitted, built): N3 `#else cap = 1u` coalesce clamp
   (`s2_ap_hook.c`). Helps only if the cause is per-write pool depth; if it's M7 starvation it won't
   help and adds 8× more `usb_send_all` ioctls. Gate it on test 0a; don't rely on it.
3. **`set-bigreq 0/1` live toggle** (in tree, uncommitted, `s2_sdr_daemon.c`): useful on G3, but
   **inert on N3** — its only consumer (`usb_tx_pool_upgrade`) is G3-only, so it changes nothing on N3.
4. **Secondary (testability):** a stuck `rf-switch` lock ("another rf-switch operation is already
   running") thrashes recovery and prolongs the snow after each drop — worth hardening.

## Direct answers to the handoff's QUESTIONS FOR YI5
1. **EP/iface/DMA the daemon assumes:** iface 10, EP `0x0b`/`0x8b` (matches N3 per `s2_usb3_ctl.c`).
   The stream endpoint is the same on N3; the daemon is not G3-hardcoded here.
2. **Is the N3 `s2_ap_hook.bin` meant to fully set up USB3 streaming?** It sets up the I/Q DMA
   (verified) but **not** the big-request TX pool — that's G3-only. That omission is the blocker.
3. **Does the daemon/`s2_usb3_ctl` need N3 params?** No — the daemon is fine. The **hook** needs the
   N3 TX-pool upgrade (or the cap clamp).
4. **Is `843776`/`24576` correct for N3?** Yes — `843776` is the normal 82 ms 4-field PAL epoch;
   `24576` was just the first failing `got=` sample, not a configured size.
5. **Is flat-`/vendor` + RCE-trigger the right N3 path?** Yes; nothing here contradicts it.
6. **`post-bringup ping failed`:** a symptom of the re-arm thrash that follows each stream drop, not
   an independent cause.
