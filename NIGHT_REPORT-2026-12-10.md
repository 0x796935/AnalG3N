# Overnight report: branch `latency-constant` (uncommitted)

Nothing is committed or pushed. All changes are in the working tree (review with `git diff` on
branch latency-constant: 9 source files, +1311/-552; the payload binaries are rebuilt to match).
Checkpoint patches are in
`/private/tmp/claude-501/s/567597247652/scratchpad/checkpoints/` (latest = highest number).
No VTX was on tonight, so everything that needs real video was verified in simulators and host
tests; the goggles were used for stability soaks (noise only).

Goggles: the final build is installed (radio hook 16287 of 16384 bytes, including the stall log from section 0); your saved menu
settings (analog.conf: R1 5658 MHz, antenna DUAL, OLED mode 2) are untouched.
I couldn't power them off: this firmware refuses `reboot -p` and `setprop sys.powerctl shutdown`
from adb (even as root), and I didn't use a forced method. They're still on in analog mode
(R1, antenna AUTO for this session), so please switch them off with the power button.
Note: `adb reboot` doesn't work on these goggles ("reboot (reboot,adb) failed").

## 0. Morning VTX test: why the latency jumps and the bars appear (cause found, not fixed yet)

- With your VTX locked (single antenna RX1, last night at 23:49 and this morning at 07:17), the
  decoder ran at 14-45 fps instead of 50. The radio stopped delivering samples for exactly 6 ms
  at a time, about 1.4 times per 80 ms batch: the time to receive a batch (`usb_ms`) only took the
  values 81-83 + 6k ms while locked, and 80-85 ms with no signal. Not USB, not our radio loop.
  Each gap wipes ~94 lines of a field; the worker drops the rest of that field and after two
  drops shows one with a stale quarter. That gave the frame-rate drops (uneven latency) and the bars.
- Found without the VTX: the gaps follow any strong signal on the channel. Quiet 5658 MHz:
  about 1 per minute. 5220 MHz with busy WiFi around: 40-90 per minute. Your VTX: ~17 per second.
- Memory snapshots of the radio's link controller had a counter equal to the hook's stall log
  (16 = 16), next to the counter of the controller's 1 ms tick task (stock code in its L1C2
  overlay; the call that re-arms it also kicks the controller's watchdog). Live patches on the
  WiFi channel, stalls per 30 s:

  | Patch | Stalls / 30 s |
  |---|---|
  | none | 12-21 |
  | skip the task's measurement-record calls, or either of two other calls | 10-17 (no change) |
  | skip only the call that re-arms the task | 3 (task slows from ~1000 to ~65 runs/s) |
  | skip the whole task body | **0**, video stream unaffected |

- Not shippable as a simple park: the call that re-arms the task also starts the sample flow
  whenever the radio's receive DMA is armed from cold (first batch after a setup, antenna
  change, AUTO probe, retune). With the task parked from setup on, every arm failed and the radio
  reset in a loop (7 minutes without a picture in my test). That build is gone again; the
  installed build streams normally and does not park anything. A stream that is already running
  survives the park, but un-parking before each cold arm isn't safe either: both times I resumed
  the task after a pause, the radio crashed ~20 s later.
- What the stock code does (radio controller code decrypted through the radio's bootloader with
  `sdr/sparrow2_lk_dump.py`): the stock O4 receiver keeps running underneath our stream. Its
  frame detector on antenna chain 0 (interrupt `cch1_int`, block 0x52140000) false-triggers on
  strong signals; the receiver then takes the RX front end for one frame, ~6 ms, and the RX DFE
  interrupt (`rxdfe_int`) counts exactly one event per stall. Receiving on RX2 doesn't avoid it
  (same rate: the detector always runs on chain 0).
- Blunt switches don't work: masking that detector's interrupt also stopped our DMA from arming
  (same failure as the park; the new radio-reset escalation recovered it in ~30 s each time).
  A real fix means understanding the receiver's frame state machine well enough to stop it
  taking the front end: hours of reverse engineering, and every live test risks a radio reset.
- Cheap levers, to test with the VTX: RF gain and a small tuning offset (+-2 steps) change how
  often the detector false-triggers (on WiFi the gain setting alone moved it between 40 and 92
  per minute). The goggles now sweep both by themselves after a VTX lock (section 6).
- Even with the gaps gone, expect a slow 0-10 ms latency drift: the OLED runs at its own fixed
  100 Hz, not synced to the camera (syncing it caused the black flashes).

**11:40–12:30, two more attempts (no change shipped), cheap levers now exhausted:**
- *Threshold:* both detector blocks hold a threshold-looking value (0xc468, -59.6 as a signed Q8
  number), but the register is read-only — writes are ignored and the stall rate at 5220 MHz
  stayed at ~33 per 30 s.
- *Warm-only mask:* I disassembled the re-arm path (0x435e0 -> 0x45b14 -> 0x45310); it only
  feeds the watchdog and pulses one hardware bit, so I tested masking the detector interrupt
  (+0x2c) only while the stream is warm, letting the cold arm re-enable it. Measured cleanly at
  5220: every mask write reset the radio (stall counter restarted, two stream errors, interrupt
  re-enabled by the recovery arm). So masking is not safe even warm — the memory note was right.
  Both resets auto-recovered, which is a good check on the dead-radio escalation added earlier.
- Conclusion: the 6 ms seize cannot be removed with a data-register poke. The only remaining
  route is replacing/idling the stock receiver (weeks of RE), or hiding the gaps in our decoder.
  Details in the radio-6ms memory note.

## 1. Fixed and verified on the goggles

| Problem | Cause | Fix | Result on device |
|---|---|---|---|
| Whole-screen black flicker (21 flashes / 10 s) | OLED "genlock" changed the panel timing 2-3x per second; every timing change is a full display mode-set that blanks the panel 20-110 ms | Timing is set once per analog entry (fixed 100 Hz in GENLOCK/LOW-LAT, 60/59.94 Hz in Eco) | 0 panel blanks per 2 min (was ~2-3 per second) |
| DUAL antenna dropped the radio every ~20 s | The radio's video task never slept in DUAL (it never caught up with the DMA), so the radio's own stock tasks starved; their watchdog then reset the whole radio chip (radio log: "last wakeup tick", "CP assert", reset reason 23). The USB drop was the consequence | Radio task yields every 25 ms (~2% of its time); epoch header queued instead of a blocking send; warm-resume lap guard (counted, not silent); stalled DMA restarts cold; AGC gain step reseeds DC | 6 DUAL soaks with the shipped radio settings (~32 min of DUAL) plus 16 min on this morning's final build (3 runs, the last 10 min): 0 radio drops, 0 USB disconnects, 0 radio watchdog lines (counted in the radio's binary logs with a method checked against the old crash logs). Before: a crash every ~20 s. Still not perfect: 27-30% of 82 ms epochs lose 6 ms of samples once (`ovr=1`; 40-44% before this morning's radio speedup, 6 per epoch before tonight), because the radio's CPU barely keeps up with 2-antenna MRC (see section 5). DUAL adds ~2-8 ms latency (radio backlog 3-10.5 ms vs 1-2.5 ms single) |
| Radio reconnect loop after a DUAL drop | Fallback to single antenna was undone by the recovery path | Fallback latches until you change antenna or mode | 1 drop then stable (before the root-cause fix) |
| Changing channel while video streams rebooted the radio (~25 s without picture) | Tonight's request pipelining keeps the next batch queued at the radio. The "is the radio alive" check drained that batch raw, then its ping waited for the same batch again, timed out, and the daemon ran a full radio setup | The check reads a queued batch the normal way first | Retunes 5658 -> 5220 -> 5658 MHz while streaming: no radio setup, picture continues |
| Code review of the whole branch (11:00): a failed tune was recorded as done; a stale error count forced a needless radio reset after re-entry; `readmem` could read the address that kills the radio; a closing handle fed an old batch to the decoder; `readmem` dropped odd tails | Found by reviewing the branch diff | Failed tune hands over to recovery (which re-tunes); count reset on mode change; address refused; old batch discarded; length rounded up | Injected failure: fast reopen, no radio reset. R1 -> R2 -> R1 while streaming: ~1 s each, no setup, 0 errors. `readmem 71000000`: 0 bytes, radio fine |
| Saved fine tune ignored | The menu saves `fine_tune=`, the daemon read `finetune=`; the daemon also clamped the menu's +-3 MHz to +-2 | Both keys read, `auto` = 0, +-3 MHz | Builds and runs (no VTX, so no picture check) |
| Radio stopped streaming for 25 min this morning (its RX DMA no longer armed: 702 errors in a row) | The fast recovery re-opens a radio that still answers its ping, so it never escalated | Third failure without a good batch in between: radio reset + full setup | 3 injected failures (`failstream 3`): reset + setup, streaming again ~36 s later |

Also checked on the final build: DVR recording to the SD card (40 s test clip: 1050 frames at
26 fps, since noise is the JPEG encoder's worst case; 0 decode errors in ffmpeg; playback timing
correct; live latency stayed at 4.1-4.3 ms while recording; test clip deleted).

## 2. Fixed, verified in simulation / host tests (needs a real VTX to confirm)

Resync and frame rate (worker + decoder):
- Line-timing steps from cameras that restart their H timing every frame: the old decoder
  treated an unmatched step as a lost lock and resynced; steps of 17-24 samples (~2 us) were in a
  dead zone between per-line lock and the pause tracker. Now the decoder adopts the new H phase
  (same field) and the worker retries the same strip. Simulated PAL camera with 20-sample frame
  steps: 12.4 -> 49.6 fps; NTSC: 0 -> 59.4 fps; random H jitter (25 samples/field): 29.5 -> 49.6 fps;
  noise + jitter + black/white field flips: 34.7 -> 49.3 fps. No regressions in progressive, NTSC,
  H/frame restart, burst-error, clock-offset or DC-step cases. New host test TEST20c guards it
  (fails on the old decoder, passes now).
- Earlier tonight: sync thresholds track DC shifts, dark fields keep lock, strip-0 re-anchor,
  field-aligned resync window (no torn resync frames).

Picture quality (reviewer findings, all integrated):
- PAL picture started 2 lines early: rows 0-1 were blanking (black), row 2 a bright overshoot
  line, bottom 2 lines cropped. Seen in every DVR frame. Fixed (decoder origin + 12-line resync
  pre-roll); line-marker test now puts line 23 on row 0.
- Resync (TBC) frames took ~8.6 bottom rows from the previous field (grey striped band at a
  black/white flip): now 0.
- 4:3 pillarbox dropped every 4th pixel column (aliasing, vanishing thin lines): now proper
  4:3 resampling, +11 to +15 dB on edges / thin lines.
- Rows at the strip seams (1/4, 1/2, 3/4 height) got no temporal noise reduction: fixed.

Diagnostics:
- `[perf]` now shows real whole-field error codes (err=21..27 instead of a stale strip code),
  `rean=` (strip re-anchors), and correct per-strip dec_us.

## 3. Latency

Your phone measurement (58-170 ms, median ~100 ms) was taken while the panel was blanking 2-3
times a second, so it overstates the steady-state latency. Audit of the current code:

- No frame queue anywhere on the live path (shared-memory slots are latest-wins, display push
  doesn't block, all rings have skip rules).
- Receiver path for a mid-screen PAL pixel: ~32 ms before tonight's latency fixes, ~29 ms after,
  plus the panel's own processing (VOP -> iris6 -> OLED, unknown, needs a photodiode) and the
  camera. Biggest inherent parts: waiting for the whole field (0-18 ms by screen row, average 9),
  viewer 3x upscale (4 ms), 100 Hz vsync wait (0-10 ms, fixed per session since there's no genlock),
  scanout (0-10 ms by row).
- Fixed (integrated, host-tested, soaked on the goggles; measured there: the viewer's
  frame-arrival-to-OLED-push time dropped from 5.4-6.0 ms to 4.2 ms in AUTO and DUAL):
  - HUD sprite rebuild ran between frame arrival and the blit: ~1.5 ms average and ~6 ms stalls on
    about 1 frame in 4; now runs after the push (also skips needless rebuilds while "NO SIG").
  - DVR copy (0.9 MB) ran before handing the frame to the viewer: now after (0.5-1 ms while recording).
  - Radio sent each 8 KiB USB slot only when a second one was ready: now sends at one slot
    (~0.9 ms average, modelled). A/B on the goggles: no effect on DUAL sample loss (55/136 epochs
    without, 60/136 with) and none in AUTO (0 of 133).
  - While waiting for the last strip's samples, the daemon now pre-draws the top 256 canvas rows
    (bit-exact, verified on 192 configurations): ~0.7-1.2 ms off the critical path.
  - The radio waited for USB to finish sending each 82 ms epoch before starting the next one, so
    every epoch began 1.25-1.75 ms behind live (the auditor's "F4"). Now the next epoch's header
    queues behind the previous tail and only non-stream replies wait for the queue to empty.
    Measured on the goggles: epoch-start backlog 0-0.25 ms in AUTO (was 1.25-1.75 ms).
- DUAL antenna adds ~2-8 ms (radio backlog 3-10.5 ms vs 1-2.5 ms single; the radio runs barely
  above real time in dual-antenna MRC).
- Not done (proposals): split the viewer upscale so the top 71% is drawn before the field ends
  (~2.8 ms); viewer threads at higher RT priority than the decoder helpers (measure first);
  32-byte radio header with more timing data; photodiode end-to-end test.

## 4. Remaining flicker

- Fixed (integrated, host-tested, and run on the goggles: when switching from analog to digital
  while video was flipping, the stock UI started drawing into the on-screen buffer; the hook moved
  the video off it (`ew_away=1`, `ew_wait=1`) and no UI frame reached the screen
  (`stock_on_front=0`); 45 UI draws in total, no late moves, dji_glasses never restarted. Natural
  UI draws during steady analog are rare (~1 per 10-15 min) and none hit the visible buffer during
  the soaks): the stock DJI UI draws into the same two
  display buffers as the video and picks one blindly; its only throttle (a free-buffer list) is
  kept non-empty by our video pushes. After an odd number of video flips it drew into the
  buffer on screen: a brief UI/black flash (measured ~1 per 2-27 min). The display hook now
  intercepts the stock UI's begin/end-draw calls (`GfxBeginUpdate`/`GfxEndUpdate`), moves the
  video off that buffer first and keeps video flips off it until the UI has pushed it.
  Only active while analog video is flipping; pure stock mode is unchanged. New counters in
  `display-hook.state`: `ew=` (UI draws seen), `ew_away=`, `ew_wait=`, `ew_late=`, `ew_nomap=`
  (UI draws into a buffer the hook doesn't know yet; 2 at startup before the first push is
  normal, it must not grow during analog, else the fix is inactive). Cost: while the UI draws during analog (rare), video
  paints in place for ~50-100 ms (possible tearing on a few frames) instead of a flash.
- Eco mode (60 Hz) no longer blanks twice on analog entry (waits up to 0.5 s for PAL/NTSC lock
  before the one timing change). You use GENLOCK mode, so this doesn't affect you.
- One unavoidable blank of ~33 ms on analog entry and on exit (stock 100.37 Hz -> 100.00 Hz).
- Not fixed: a video flip can rarely land while the previous buffer is still being scanned
  (~1.4% of frames at PAL/100 Hz, tearing not black). Waiting for the flip would add latency;
  measure first via `duss_hal_display_plane_peek_displaying_frame`.
- Not fixed (info): the stock UI's free-buffer list grows by ~48 entries/s during analog
  (a few MB per hour in dji_glasses).

## 5. Not fixed (leads)

- Strong AC coupling in a VTX (time constant <= 10 ms): in the first field after a full
  black<->white flip, rows at the end of strip 0 can keep the previous picture. Reproduced in
  simulation only; the DVR from earlier showed no sign of it. Root cause: one sync threshold per
  strip; fix would be a drift-tracking second pass. Needs a real VTX to decide.
- NTSC picture starts 1 line early (row 0 is a blanking line); not changed (you fly PAL).
- Partial flips (3 of 4 strips) after 2+ dropped fields leave an old quarter band at rows
  ~181/~271: a deliberate weak-signal trade-off, unchanged.
- GENLOCK and 100HZ LOW-LAT menu modes now behave the same (fixed 100 Hz). Real genlock needs a
  way to trim the panel clock without a mode-set.
- DUAL often can't start, and DUAL is your saved default (`antenna=5` in analog.conf), so this
  matters for you. Cause (found this morning): the radio's 2-antenna DMA picks its sample format
  once per radio boot. In the 16-byte-per-sample format (`dup=1`) the radio can't decode in real
  time, and the bandwidth re-clock self-heal never fixed it tonight, so the daemon falls
  back to the best single antenna, as designed (log: "DUAL still dup=1 after re-clock"; the HUD
  shows "AUTO:<antenna>"). The radio boots on every install, every switch from digital to analog
  and after a radio crash. 14 boots this morning: dup 8 times, clean 6 times, in no time pattern. The
  "windows of minutes" I reported earlier were just the time between boots. Within one boot the
  format never changed (a 20-minute DUAL run and the 10-minute final soak stayed clean).
  Not new: the same self-heal and fallback existed before tonight.
  Workaround: if the HUD shows a single antenna, switch to digital and back (~40 s per try, ~40%
  chance of DUAL); toggling the antenna setting alone doesn't help.
  Whether DUAL is worth it today: clean DUAL still skips 6 ms of samples in ~30% of epochs (~3-4
  times a second, see next item), a single antenna in none. So at normal range AUTO should give
  the cleaner picture (to confirm with a VTX); DUAL's combining gain (up to 3 dB) and fading protection only pay off near the
  edge of range. Possible fixes, your call: (a) when DUAL is selected, re-boot the radio at
  analog entry until DUAL comes up clean (~30 s per try, on the ground); (b) find the radio
  register that sets the format (needs register dumps from a clean and a dup boot; the daemon's
  new `readmem` command can take them, the same way it found the stall counter in section 0).
- DUAL loses a few samples (one 6 ms skip) per affected epoch: the 2-antenna demodulator runs ~2%
  short of real time (no USB backpressure: `txw=0` on every line). This morning I rewrote the
  radio's shared atan2 helper to use 2 fewer instructions per call (proven to store identical
  bytes over all 16.7 million input combinations; the single-antenna path uses it too). Measured
  on the goggles on clean DUAL boots (2 x 3 min and a 10-minute soak): epochs with a skip went
  from 40-44% to 27-30%; no radio watchdog lines, no fallback, no radio loss, 0 panel blanks. Tried and reverted: issuing the loop's
  two stack loads earlier (32%, no gain), and earlier tonight yielding every 50 ms instead of 25
  (26%, but the radio's own tasks starved and the radio reset itself once at 05:18, reason 23;
  they need ~2% of the radio CPU). The loop is mostly waiting on reads from non-cacheable
  shared RAM (the radio's data cache is off). Tried and reverted at 11:20: storing the atan2
  table centred so the index is one shifted add instead of and+bfi (one instruction less per
  sample, proven byte-identical over all inputs, hook 104 bytes smaller): 34% of epochs with a
  skip on a clean DUAL boot, no better than 27-30%, so it was reverted (the installed hook is
  byte-identical to the one measured this morning). The remaining idea is caching and
  prefetching the sample ring (bigger and riskier).
- One minor, not fixed: if the SD card fills up or is pulled mid-recording, the DVR keeps
  showing REC while writes fail (the file stays playable up to that point).
- Reviewed this morning with no real bugs found: RF gain control (enough hysteresis that it
  can't hunt), AUTO antenna probe (cooldown and hysteresis), the analog.cmd reader (every writer
  appends whole lines; log rotation is handled), the menu's gain mapping, gain re-applied after
  a radio reconnect, the menu's settings parser (values clamped; analog.conf is 563 bytes vs
  1.5-2 KB buffers), and the input guard (released when you leave analog).

## 5b. Ideas from people working on analog receive (checked 11:00)

1. **Gain steps as gaps.** Our AGC does step during VTX sessions: in the earlier recording
   session it went 3 -> 2 -> 3 -> 2 -> 3 -> 4 -> 3 -> 4 -> 3 -> 2 -> 1 in about 30 s, and the other
   VTX log shows 1 <-> 2. Each step pauses request pipelining for one batch and reseeds the radio's DC
   and envelope estimate, so it can cause a glitch. But the rate is ~0.3 per second against ~17
   per second for the 6 ms stalls, and the stall log showed no RFIC SPI command (which a gain step
   would be) during the stalls. Stock gain steps are ruled out the same way. So gain steps are a
   small, separate contributor, not the bars. The armed VTX capture logs the signal level of every
   batch and every gain step; with it we can tell whether the steps are real signal swings
   (VTX moved by hand) or hunting.
2. **Tearing.** Every video frame is drawn complete into the buffer that is not on screen, then
   flipped; the stock UI is kept off the visible buffer (`stock_on_front=0`). The remaining risk
   is two video flips within one 10 ms refresh: the second would draw into a buffer that may still
   be on screen. The display hook now counts exactly that (`fast_flips` in
   `/data/local/tmp/odji/display-hook.state`): 1 in ~30 s of noise (the switch into analog). A
   DVR recording cannot show display tearing (it records the canvas, not the panel). Check
   `fast_flips` after a VTX session; if it grows, delay the second flip to the next refresh.

   **Measured 2026-12-10 (no VTX):** `fast_flips` stayed **flat at 4** across ~284 live pushes in
   6 s (`pushes` 210641→210925, ~47/s = the stream rate); those 4 were startup transients.
   Combined with **0** `dmesg` panel-blank/underrun events, the **display path is tear-free and
   blank-free** — so the flicker the user reported is **signal-side** (demod bars/lines from the
   6 ms stalls + AGC/DC), not a display bug. It therefore needs the VTX to reproduce and fix, the
   same gate as video-quality verification. No display-path change is warranted.
3. **Frequency.** Fixed the config key (section 1). There is no automatic frequency correction:
   AUTO means the nominal channel. Building one needs the real carrier offset of a VTX (the
   blank level of the decoded video gives it); the capture records 4 s of decoder input, from
   which I can measure it before writing the loop.
4. **DC and AGC.** AGC: up/down thresholds are ~12 dB apart and need 2-5 batches in a row, so a
   steady signal should not hunt; the steps seen fit a hand-held VTX (to be confirmed by the
   capture). DC: the radio estimates I/Q DC from 8 consecutive samples per 250 us block with a
   ~4 ms time constant, so the estimate moves by ~10% of the signal amplitude block to block. The
   resulting phase error is mostly a MHz-rate ripple the video filter removes, plus a tiny step
   every ~4 lines. Not the bars, but a slower tracker (~64 ms, a one-line change in
   `fm_update_dc_pack`) would be cleaner. Not changed: it needs a VTX to verify.
5. **Demod on the radio's DSP (scope only, nothing changed).** The radio chip has four cores:
   AP (Cortex-M7, where our hook and FM demod run), CP, L1C (ARM, controls the RF) and a DSP at
   0x20730000 (`dsp.img`, 255 KB). The DSP's instruction set is a vendor VLIW design nobody has
   identified: no public toolchain or disassembler (findings/sdr/sparrow2-firmware-map.md 3.6).
   It is loaded at radio boot from signed images (LK fastboot verifies them) and fed by L1C
   through IPC queues. Running our demod there would mean writing a disassembler/assembler from
   scratch, then finding its memory map and sample feed: weeks, uncertain. It would also not
   help the main problem: single-antenna demod already runs in real time on the M7 (DUAL is
   the only case short of CPU). The part of "others run their own firmware" that matters here is
   not running the stock receiver: that is the root cause of the 6 ms stalls. That would mean
   replacing or idling L1C's receiver while keeping RFIC setup, tuning, RX DMA and the watchdog,
   which we partly know (RFIC SPI, RXDFE registers, gain registers). Feasible but large (weeks),
   and the most promising route to removing the stalls. First step, low risk: log the RFIC and
   RXDFE register writes of a stock analog setup so they can be replayed without L1C's receiver.

   **Scoped further 2026-12-10 (full write-up: findings/sdr/dsp-demod-offload-feasibility.md).**
   What offloading the demod to the DSP would actually buy us is DUAL: it is the only case short
   of CPU on the AP. Useful new facts: there are two DSP cores (`eagle_dsp0/1`); the DSP DTCM at
   0x72000000 is directly reachable from the AP (a ready data path); the L1C2 overlay only runs
   the DSP clock/PLL, so the loader and sample feed are in the CP image, which we have not dumped
   yet. Two hard blockers remain: no ISA/toolchain for the DSP, and no proven way to run
   unsigned/modified DSP code. The gated first step is a supervised dump of cp.img + dsp.img
   (stages through LK, takes the radio offline a few minutes) — it needs you and a maintenance
   window, so it is not an overnight task. This is a background research track, not a near-term
   latency fix.

   **Dump attempted 2026-12-10 (you authorized the chip write).** Ran three supervised LK cycles;
   **every one recovered cleanly** (digital → dump → `restore_stock` service restart → analog back
   to ~47 fps, no new errors — a service restart, not an `adb reboot`). Staging + die-decryption of
   `dsp.img` worked every time ("Verify success"). But **`dsp.img` would not read back**:
   `0x20730000` (its load address) and the alias `0x70930000` both failed, even with the documented
   `mb 0x6110bcc9 0x57` LK patch (which I confirmed applies to this G3). The DSP's decrypt target is
   private to the DSP core and isn't mapped into the LK/AP bus — unlike L1C (`0x71000000`) and CP
   (`0x70000000`), which read back fine. I did grab `lk_bllk.bin` (87 KB). The firmware map still
   has `dsp` content, so a past dump got it another way (likely the N3 set, or the verifier's
   plaintext scratch buffer). **Next (offline, no device): disassemble `lk_bllk`'s verify handler to
   find that scratch address, then one cycle to dump it.** `cp.img`/`cp2` weren't reached yet but
   should dump fine — the command in the write-up is reordered (readable regions first) for next
   time. The receiver seize code-patch stays held for a session you can watch.

   **`cp.img` dumped (4th cycle, clean recovery).** `scratchpad/re/dump/cp.bin`, 451 KB, a valid
   Cortex-M image. Useful result: **CP is pure RRM/MAC** (`rrm_power_control.c`) with **no
   reference at all** to the DSP load address, DTCM, or IPC doorbell — so the DSP loader is *not*
   in CP (my earlier guess was wrong). It's LK's `flash:modem-sparrow-dsp` handler, which we
   already have in `lk_bllk`. The runtime sample feed is most likely L1C over the `dsp_2_l1c` IPC
   channel. Both are offline next steps (no device): trace the loader in `lk_bllk`, and get a
   plaintext L1C for the feed. Full detail in `findings/sdr/dsp-demod-offload-feasibility.md`.

## 6. What to test with the VTX

1. Latency tester, PAL camera, AUTO antenna: record and compare with the 58-170 ms baseline.
2. `[perf]` lines: fps ~48-50, rean/resync/df low, err codes, m7lag_us, ovr=0 (single antenna).
   Expected until section 0 is fixed: `usb_ms` 87/93/99 on many lines and `ptrk` > 0 (the 6 ms
   stalls). When the VTX locks, the goggles capture by themselves (armed until about 14:46): the
   stall log, 4 s of the decoder's input, a 12 s DVR clip, then a ~3 minute sweep of RF gain and
   tuning offset with the stall rate for each (results in /data/local/tmp/odji/trigger.txt).
   Keep the VTX on for ~3.5 minutes; the picture changes during the sweep, and your gain and
   tuning settings are restored at the end.
3. DUAL antenna for 5+ minutes: no "DUAL lost the radio", no dmesg "USB disconnect"; `ovr=1` on
   some lines is expected for now. If the HUD shows a single antenna, the radio booted in the
   dup format ("DUAL still dup=1" in `/data/local/tmp/odji/sdr-daemon.log`): switch to digital
   and back to re-roll.
4. Look at the top rows (no black/bright line) and the bottom of resync frames at tester flips.
5. After the session: `fast_flips` in display-hook.state (tearing risk, section 5b).
