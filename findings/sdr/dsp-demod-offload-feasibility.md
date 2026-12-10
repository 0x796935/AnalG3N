# Running the analog FM demod on the Sparrow2 DSP — feasibility & plan

**Goal.** Move the FM/CVBS demodulation off the radio AP (Cortex-M7, where our hook runs) onto
the Sparrow2 DSP, so the AP is no longer the bottleneck. The concrete payoff is **DUAL antenna**:
2-chain MRC is ~3% short of real time on the M7 today (27–34% of 82 ms epochs drop one 6 ms
chunk). It would **not** fix the 6 ms stock-receiver stalls (those are the stock O4 receiver
seizing the RX front end; a separate problem — see section 0 of the night report).

Status: **NO-GO as a direct offload (2026-12-10).** The IPC path to the DSP is now fully mapped and
verified, but getting demod code *onto* the DSP is blocked on three independent walls. See the
verdict. Written from the images we have; no DSP code was run, and `dsp.img` could not be dumped.

## Verdict (2026-12-10): no-go as a direct offload; one conditional path; AP-side optimization is the feasible fallback

**Bottom line.** Running our FM/CVBS demod *on the DSP* is **not reachable** with what we have. The
IPC plumbing to the DSP is ready — but a channel is useless without demod code *running on* the DSP,
and every route to put code there is blocked:

1. **Can't load our own code onto the DSP.** The ISA is a custom VLIW with no identified toolchain
   (we can't compile a demod for it); the images are signed; and the DSP loader and `dsp.img` itself
   sit at a DSP-private address the LK dump method cannot read (tried 3×, all failed). Three walls,
   any one fatal on its own.
2. **Nothing stock to reuse.** The DSP's built-in processing is the *digital* O4 PHY
   (PDSCH/RACH/sync/BCH-RS); it has **no** analog FM/CVBS demod, and in analog mode the DSP core(s)
   are idle/parked. So "offload to the DSP" means *new* code on the DSP — i.e. wall #1.
3. **q17's DSP-side contract is unknowable** from our dumps (its consumer lives in the undumped
   `dsp.img`), so we can't even confirm the stock DSP would read what we send on the direct AP→DSP
   channel.

**What is proven and ready** (so the host side is done if a DSP-code path ever opens): the full
4-core IPC map, the verified core↔bank binding, the both-direction SPSC byte-ring transport
(enqueue/dequeue/notify), the **direct AP↔DSP channel (q17/q18)**, and the AP-reachable DSP DTCM at
`0x72000000`.

**The one conditional go-path.** If the stock DSP exposes *generic* primitives (FFT / FIR / vector
MAC) as IPC services — the `MSG_L1_DSP_*_CALC_REQ` family hints such a mechanism exists for the
digital PHY — we could offload the heavy filtering (MRC combine, FM-discriminator filtering)
*without writing DSP code*, by calling those services from the AP over q17. Probability:
**low-to-moderate and unknown** until the DSP's IPC service table can be enumerated — which needs a
`dsp.img` dump (LK-blocked; would need another method) or live IPC probing with the VTX on.

**The feasible fallback (recommended).** Optimize the demod where it already runs — the AP. The
Cortex-M7 has the ARM DSP extension (SIMD `SMLAD`/`SMUAD`, saturating MACs) and we have the
toolchain. Fixed-point + SIMD on the hot loops (per-chain FIR, MRC combine) is the realistic route to
claw back the ~3% for real-time DUAL, with **zero** dependence on the DSP or any blocked piece.

**What would flip this to go:** (a) a `dsp.img` dump by some non-LK method — exposes the DSP's IPC
services + q17 format; (b) a live q17-ring snapshot with the VTX on — reveals the stock q17 contract;
(c) an `eagle_dsp` toolchain/ISA reference surfacing — unblocks custom DSP code. None are in reach
today.

### Correction (2026-12-10): it's a wrong-core problem, not a dead end

Re-checked our own code after the point that others offload demod. The DSP was the wrong target:

- **The demod is already split and already partly offloaded.** The FM discriminator + DUAL MRC run
  on the Sparrow2 **M7 AP** (`s2_ap_hook.c` — itself a *volatile RAM-only ITCM patch* at `0x51000`,
  installed by flipping one word in `do_system_init`); the E3T A53 does only CVBS/PAL-NTSC decode +
  render. The M7 discriminator is the ~3%-short-for-DUAL bottleneck.
- **Why not demod raw I/Q on the E3T (the chart's SDR+CPU model)?** The internal Sparrow2 USB link
  caps at **~25–27 MB/s** (`rxdfe-and-iq-streaming.md`), while raw I/Q needs **30.72 MB/s (bw3, one
  antenna) up to 245 MB/s (bw5)**. Raw I/Q physically cannot cross to the E3T, so the discriminator
  *must* run on the Sparrow2 die, upstream of USB. (External SDR users demod on a PC because real
  USB3 gives ~400 MB/s; the goggles' internal link does not.)
- **DSP stays blocked, and RAM-only does not unblock it** — the walls are no-toolchain + a
  DSP-private code region, not flash-vs-RAM.
- **Viable RAM-only offload = the other Sparrow2 ARM cores (CP, L1C).** They are M-profile ARM, so
  our existing toolchain compiles for them (unlike the VLIW DSP); they can address the I/Q/SHARERAM
  window (verified: `cp.bin` 79 refs, `l1c_bllk` 169 refs incl `0x73000000`); and they can be
  volatile-hooked exactly like the M7. **CP is the best spare-compute candidate** (digital MAC/RRM,
  idle in analog mode); L1C has deeper I/Q wiring but less spare time. Split the DUAL discriminator
  across M7 + CP (one antenna each, or block-interleaved) and coordinate over the AP↔CP IPC (16
  queues) → closes the gap with zero flash writes and zero brick risk.
- **To prove it:** (1) confirm CP is idle in analog (scheduler/task state); (2) find a CP
  volatile-hook point (an init-table word like the M7's) in `cp.bin`; (3) confirm CP timing +
  cache-coherency on the shared I/Q DMA ring.

## What we know (from `sparrow2-firmware-map.md`, `rxdfe-and-iq-streaming.md`, live scan)

- **Two DSP cores** on the die (`eagle_dsp0/1` in the live device tree). One `dsp.img` (BLLK,
  255,040 B G3-1400), loaded at **`0x20730000`**, plus **5 `dspimage` overlays** in the signed
  container.
- **Not ARM.** Custom VLIW-ish ISA, header `{0x00000001, 0x00001000}`, dominant 32-bit words
  `0x3ca03ca0` (almost certainly NOP/pad) and `0xf8000000`. No public toolchain identified.
- **Role today:** the digital half of the O4 PHY — PDSCH/RACH/BEACON sync, DAGC, SRS, BCH/RS,
  `MSG_L1_DSP_WIFI_DATA_CALC_REQ`. L1C (M-profile) controls it; the DSP crunches samples. In our
  **analog** mode this PHY is idle, so the DSP core(s) are likely powered down or parked.
- **Data path that helps us:** the DSP **DTCM at `0x72000000` (512 KiB) is directly reachable
  from the radio AP** (rxdfe doc, R7 region, "RW, XN, directly reachable from AP"). So our hook
  could hand IQ to the DSP and read results back through shared DTCM without going through IPC
  for the bulk data.
- **Control path:** 25 IPC queues defined by `ipc.bin` at `0x61000000` across AP/CP/L1C/DSP; AP
  rings doorbells at `0x40001000` (`+0x64/+0x7c/+0x3c0`, then `dsb sy`). The SCP owns the DSP
  power domain (`CP_DSP`), so bringing a parked DSP up means talking to SCP.
- Images are **signed**; LK verifies and decrypts them on `fastboot flash`. We can decrypt to
  plaintext in RAM (that is how every image was dumped), but running **modified/unsigned** DSP
  code is unproven (`cmd-addr validation in unsigned SDRH modules` is listed untested).

## The two hard blockers

1. **ISA + toolchain.** To run our demod we need to emit DSP machine code. There is no
   disassembler or assembler for this core. Building one from a 255 KB blob with no reference is
   the bulk of the effort and the main risk — VLIW bundle encoding is painful to hand-RE, and it
   may never be clean enough to trust for a signal-processing inner loop.
2. **Loading our code.** Even with a toolchain, we must get our code onto the DSP past image
   signing — either an unsigned-load path, a signature bypass, or patching the in-RAM image after
   LK decrypts it but before the DSP starts. None of these is established for the DSP.

Either blocker alone is weeks of work; both are uncertain. This is why it is the "big goal," not
a quick win.

## Dependency-ordered plan (each step gates the next)

1. **Dump a decrypted `dsp.img` + `cp.img`** (needs you present: it stages through LK, which takes
   the radio offline for a few minutes; the dumper restores `dji.sdrs_agent_service 1` on exit).
   Ready-to-paste (run from the Mac; put the daemon in `set-mode digital` first). Images decrypt
   into RAM as they are flashed, so stage the full chain in order up to `cp`, then dump the three
   regions:

   ```bash
   python3 sdr/sparrow2_lk_dump.py --outdir /tmp/s2-plain \
     --stage modem-pub_key:/vendor/modem_firmware/sparrow2/bootarea.img \
     --stage modem-sparrow-cp:/vendor/modem_firmware/sparrow2/cp.img \
     --stage modem-sparrow-dsp:/vendor/modem_firmware/sparrow2/dsp.img \
     --region cp:0x70000000:0x6e490 \
     --region cp2:0x73078000:0xde44 \
     --region dsp:0x20730000:0x3e440
   ```

   **NOTE (2026-12-10): the `dsp` region at `0x20730000` does NOT read back** — see "Dump
   results" below. `cp`/`cp2` are in the LK-visible global window (like `l1c` at `0x71000000`)
   and should dump fine, so they are ordered FIRST now; the `dsp` region is last and will abort
   the run on failure after the others are written. Do not add `--region dsp` until its real
   LK-visible address is known (see results).

   This mirrors the proven l1c dump, which staged only `pub_key` (bootarea) + the target image —
   each image decrypts into its own RAM region independently, so `pub_key + dsp + cp` is enough
   and avoids staging the whole chain. Device filenames confirmed on this G3:
   `bootarea.img dsp.img cp.img l1c.img` are `.img`; `pwr.bin ipc.bin amt.bin cp_nvram.bin`
   are `.bin` (only matters if a fuller chain is ever needed). The 5 `dspimage` overlays are
   extra regions whose load addresses we don't know yet — read them from the container index
   after this first dump. Low risk, recoverable, but disruptive: maintenance window, not during a
   flight. Helper: `sdr/tools/dump_dsp_cp.sh <adb-serial>`.
2. **Fingerprint the core.** Opcode/bundle histogram, entropy, reset-vector shape; compare the
   `{1, 0x1000}` header and dominant words against CEVA (X/XC/TeakLite), Cadence Tensilica/HiFi,
   and DJI/Pixelworks custom cores. Decides whether any existing toolchain applies (days).
3. **Map the control interface.** Checked 2026-12-10 against the images on disk: the **L1C2
   overlay only runs the DSP clock/PLL** (`dsp_clk adjust start/end`, `dsp_pll already lock`),
   and L1C base only names the `dsp_2_l1c` IPC channel — neither has refs to the load address
   `0x20730000`, the IPC doorbell `0x40001000`, or DSP DTCM `0x72000000`.

   **UPDATED 2026-12-10 — `cp.img` dumped and this hypothesis is WRONG.** G3 `cp` plaintext is now
   in hand (`scratchpad/re/dump/cp.bin`, 451728 B, valid Cortex-M image: SP `0x2006de50`, reset
   handler at image-offset `0x544`; it runs in CP-local `0x0`-based space). **CP has ZERO refs to
   `0x20730000`, `0x72000000`, or `0x40001000`** — it is RRM/MAC code (`rrm_power_control.c`). So
   the DSP loader is **not** in CP. In normal boot LK itself decrypts every image and places it, so
   **the loader is LK's `flash:modem-sparrow-dsp` handler** (already in hand: `lk_bllk.bin` /
   `lk.dis`; the "kick off" sequencing is there too). The runtime **sample feed** is therefore not
   CP's either — most likely **L1C via the `dsp_2_l1c` IPC channel** (ipc.bin's 25 queues,
   `0x61000000`). Next for this step: (a) trace the dsp placement + kick in `lk_bllk`'s flash
   handler; (b) get a plaintext L1C (pieces exist: `scratchpad/re/lkdump/l1c_bllk.bin`,
   `l1c2_live.bin`, `l1c.dis`, `l1c2.dis`) and find the IPC feed to the DSP. `cp2` overlay is only
   mapped for its first 32 KB (`0x73078000`–`0x73080000`); the rest doesn't read back.

   **Feed located 2026-12-10:** `l1c_bllk.bin` (the L1C base, 313984 B of the 644736 B `l1c.img`)
   is where the DSP data path lives: 2 refs to ipc.bin `0x61000000` at file offsets `0x44f04` and
   `0x453f4`, plus the strings `ipcm` and `dsp_2_l1c`. So the **stock L1C↔DSP path is IPC-queue
   based** (not raw DTCM/doorbell — `l1c_bllk` has no ref to `0x72000000` or `0x40001000`). The
   `l1c2` overlay is clock/PLL only (`dsp_clk adjust`, `dsp_pll already lock`), confirmed. Two
   consequences: (1) to ride the stock feed we'd use those IPC queues — next step is to
   disassemble `l1c_bllk` at `0x44f04`/`0x453f4` for the queue ids + message format (offline, have
   the image); (2) the DTCM `0x72000000` route (AP-reachable, from earlier) is a *separate* direct
   path we could use for our own offload, bypassing stock IPC. The raw-DTCM/doorbell feed, if the
   stock stack uses one, would be in `l1c_seg1` (the other ~331 KB of `l1c.img`, not yet dumped on
   G3) — so a future dump should add `l1c` at `0x71000000` and the seg1 address.
4. **Confirm the DSP is usable in analog mode:** read DTCM `0x72000000` live (CPU reads only —
   but *carefully*: if the core is power-gated the read may bus-fault and reset the radio, so do
   it with you watching and the recovery path armed). Decide whether to power it via SCP or ride
   an already-running core.
5. **Prove unsigned/modified DSP code can run** (patch-in-RAM or unsigned module). Hard gate: if
   this fails, the project stops here.
6. **Port the inner loop, not the whole pipeline.** Smallest useful offload first: the per-sample
   phase discriminator (atan2 LUT) + decimation, or the DUAL MRC combine. Hand IQ via shared
   DTCM, read phase back, keep sync/TBC on the AP. Measure DUAL overrun rate.

## Safe things I can do now without you (next session)

- **Find the DSP plaintext address offline** from `scratchpad/re/dump/lk_bllk.bin` (already in
  hand): disassemble the verify handler (`0x6110bba0`) and trace where it stages the decrypted
  bytes it hashes. That address, dumped right after staging `dsp`, is the likeliest way to get
  `dsp.img` on G3. This is the top offline task now — it unblocks step 2 without another guess-cycle.
- Draft the opcode-histogram / ISA-fingerprint tooling for step 2 so it is ready the moment we
  have a decrypted image.
- Prep the `sparrow2_lk_dump.py` command lines for `cp.img` + the 5 overlays (regions reordered so
  readable partitions dump before `dsp`) so the supervised dump (step 1) is one paste.
- (Static mapping of the loader needs `cp.img`, so it cannot start until the dump — see step 3.)

## Dump results (2026-12-10) — mechanism proven, DSP code address is the wall

Ran three supervised LK cycles on the G3 (`987654321ABCDEF`). **Every cycle recovered cleanly**:
daemon to `set-mode digital` (releases the radio — `revert_to_stock_digital` closes the bulk fd),
dump, then `restore_stock` (`setprop dji.sdrs_agent_service 1` → stock `2ca3:1020`), then
`set-mode analog R1 5658 auto` back to streaming (TBC ~47 fps, no new `stream USB error`). This is
a service restart, **not an `adb reboot`** — it respects the no-reboot rule and is safe unattended.

What worked:
- **Staging + decryption**: `flash:modem-sparrow-dsp` → `verify secure image` → `Verify success`
  every time. The die decrypts the signed image in RAM exactly as for the other partitions.
- **`lk_bllk` dumped**: `0x61100000:0x15430` (87088 B) read back fine → saved at
  `scratchpad/re/dump/lk_bllk.bin`, disassembled to `scratchpad/re/dump/lk.dis`.
- Confirmed the documented LK patch **`mb 0x6110bcc9 0x57`** applies to G3 1400 (it rewrites one
  `tbb` jump-table entry at `0x6110bcc4` in the flash/verify dispatch) — passed via
  `sparrow2_lk_dump.py --pre-cmd "mb 0x6110bcc9 0x57"`, LK echoed it and the prompt returned.

What did NOT work — **the DSP image never read back**:
- `dsp` at `0x20730000` (its load addr from the firmware map): "Failed to dump after 4 retries" —
  with AND without the `mb` patch.
- `dsp` alias `0x70930000` (local `0x20730000` + CP window `+0x50200000`): same clean failure.

Interpretation: unlike **L1C** (`0x71000000`) and **CP** (`0x70000000`), which are M-profile cores
sharing the LK/AP bus and read back fine, the **DSP's decrypt/load target is private to the DSP
core and not mapped into the LK/AP CPU's address space**. `lk_bllk`'s name table (30 entries at
`0x61107c30`) is just name pointers with no parallel address array — each signed image carries its
own load address in its header and the die decrypts straight to it, so for the DSP that is
DSP-private RAM we can't reach from LK. This also means the standard RAM-dump method cannot
retrieve `dsp.img` at its load address.

Open contradiction to resolve next (all offline / no chip write):
- The firmware map DOES record `dsp` content (`{1,0x1000}` header, size 255040 B). So a prior dump
  got it somehow. Two live candidates: (a) it was the **N3** image set, not G3; (b) it was read
  from the **`verify` routine's plaintext scratch buffer** (the verifier must hash the decrypted
  bytes in LK-readable RAM) at an address nobody recorded. **Next step: disassemble the verify
  handler in `lk_bllk.bin` (`0x6110bba0`, xref to "verify secure image" `0x6111455b`) to find that
  scratch-buffer address, then one supervised cycle dumping THAT right after staging `dsp`.** The
  image is already in hand (`lk_bllk.bin`), so this needs no device.
- Separately, the **offload** path doesn't actually need `dsp.img` first — it needs `cp.img` (the
  loader + sample feed, step 3) and DTCM `0x72000000` (step 4). `cp`/`cp2` dump fine (global
  window); get them on the next cycle with the reordered command above. `dsp.img` is for ISA-RE
  (step 2), which is the long pole regardless.

## Offline analysis tooling + findings (2026-12-10)

Re-analysis is now one command. **`sdr/tools/s2img.py`** reads the memory map and dump corpus from
**`sdr/dumps/manifest.json`**, so any image (current or future) is analyzable without re-deriving
bases or addresses — add a row to the manifest and go.

```
sdr/tools/s2img.py list                              # the dump corpus
sdr/tools/s2img.py report  sdr/dumps/cp.bin          # vectors, map-xrefs, histogram, name/jump tables, keyword strings
sdr/tools/s2img.py xref    sdr/dumps/l1c_bllk.bin 0x61000000   # every literal == addr, with descriptor dump
sdr/tools/s2img.py strings sdr/dumps/l1c_bllk.bin --grep dsp
sdr/tools/s2img.py dis     sdr/dumps/l1c_bllk.bin --start 0x44e90 --len 0x90
sdr/tools/s2img.py map --grep dsp                    # the known-address map + notes
```

Corpus (plaintext, in `sdr/dumps/`, git-ignored): `cp.bin` (CP @0x70000000), `lk_bllk.bin`
(LK @0x61100000), `l1c_bllk.bin` (L1C base @0x71000000), `l1c2.bin` (L1C2 overlay @0x73018000).

What this pass established:
- **CP (`cp.bin`)** is RRM/MAC and sits on the IPC mesh (3 refs to `0x61000000`); the **IPC region
  descriptor `{0x61000000, 0xdeadbeef}` is at `0x7001be90`** — the handle a core uses to find the
  25 shared queues. CP has **no** DSP load/DTCM/doorbell refs, so it is not the DSP loader or feeder.
- **L1C (`l1c_bllk`)** owns the DSP side of IPC. The task table at `~0x4a460` lists the IPC-rx tasks
  **`dsp_2_l1c`** and `cp_2_l1c`, i.e. `dsp_2_l1c` is the L1C task that **consumes messages FROM the
  DSP**. The **L1C→DSP send** path (how IQ would be handed to the DSP) is a queue whose consumer runs
  on the DSP, not in this image. The same task table contains **`cch1_int`** — the frame-detector
  IRQ task behind the 6 ms stalls — tying the latency bug to this image.
- **L1C2 (`l1c2.bin`)** is DSP clock/PLL only (confirmed again).
- **Loader** is LK's generic signed-image placer in `lk_bllk` (`mb 0x6110bcc9 0x57` opens the
  plaintext dump path); the DSP load target `0x20730000` is DSP-core-private and never reads back.

**IPC mechanics decoded (from `cp.bin`):** the queues are single-producer/single-consumer **ring
buffers**. Struct fields (derived from `0x7001be98`/`0x7001bea4`/`0x7001bee4`): `+0x00` ring-header
ptr, `+0x08` capacity, `+0x0c` data buffer/handler, `+0x20` write index, `+0x24` read index.
`empty = (wr == rd)`; `free = capacity − (wr − rd)`; the copy+notify primitive is `0x70001f04`, the
block/yield-when-full is `0x70000cd0`, and the region is validated by magic `0xdeadbeef`. So to feed
the DSP we'd write the IQ into a queue's `+0x0c` buffer, bump `+0x20`, and notify.

**IPC registry decoded (`ipc.bin`, 2026-12-10).** `ipc.bin` is **plaintext on disk** (608 B,
`SDRH`-wrapped — `adb pull /vendor/modem_firmware/sparrow2/ipc.bin`, no chip dump needed). It holds
**24 queue records** (magic `0xdeadbeef`), parsed by **`s2img.py ipc sdr/dumps/ipc.bin`**. Four cores
map to four memory banks (`0x00/0x20/0x40/0x60`). **Binding VERIFIED 2026-12-10** by disassembling
the L1C IPC-receive tasks in `l1c_bllk`: the `cp_2_l1c` task (fn `0x43604`) opens queues **19/20**
→ CP=bank `0x20`; the `dsp_2_l1c` task (fn `0x43718`) opens queues **21/22** → DSP=bank `0x60`;
L1C=`0x40` runs `l1c_bllk`; AP=`0x00` by elimination. The queue indices hard-coded in the tasks
match `ipc.bin`'s table exactly, cross-validating both dumps. Topology:

| link | queues | sizes (B) | note |
|------|--------|-----------|------|
| AP↔CP   | 16 (q1–14,23,24) | up to 4096 | main control plane |
| CP↔L1C  | q19/q20 | **4096**/1024 | MAC→PHY data (q19 is the big one) |
| AP↔L1C  | q15/q16 | 1024/64 | |
| **AP↔DSP**  | **q17/q18** | 1024/64 | **direct AP→DSP channel** (our code is on the AP) |
| **L1C↔DSP** | **q21/q22** | 1024/1024 | stock demod path; q22 (DSP→L1C) is what `dsp_2_l1c` drains |

**Two consequences for the offload:** (1) the AP (where our hook runs) has a **sanctioned direct IPC
link to the DSP (q17 AP→DSP, q18 DSP→AP)** — so we can talk to the DSP without going through L1C,
alongside the AP-reachable DTCM `0x72000000`; (2) the stock demod feed is the 1 KB L1C↔DSP pair
(q21/q22), so stock DSP messages are ≤1 KB. The queue *buffer base addresses* live in the live
`0x61000000` region (runtime), not this static table — read them live or from an LK dump only if we
need the exact ring addresses; the ids/sizes/directions above are enough to design the path.

### IPC transport + message format (VERIFIED 2026-12-10)

Decoded from `dsp_2_l1c`, the producer caller chain, and the ring helpers in `l1c_bllk`. **The
transport is a format-agnostic SPSC byte ring** — the enqueue/dequeue primitives verbatim-copy bytes
and track byte indices; they impose no record structure. Framing is a *per-queue caller convention*
(see below), not a property of the transport.

Ring struct (confirmed from enqueue `0x459d0` / dequeue `0x4592c` / release `0x459a8`): `+0x08`
capacity, `+0x18`/`+0x1c` readiness flags (both `==1` ⇒ connected, poll `0x45268`), `+0x20` write
index, `+0x24` read index, `+0x28` ring data base. Indices are free-running byte counters; a position
in the buffer is `base + (idx % cap)`; `free = cap - (write - read)`.

- **Consumer** `dequeue 0x4592c(handle, &desc, wait, 10)`: ready-poll → data-check `0x451cc` →
  fills `desc{+0: read peek ptr = base+(read%cap), +8/+12: contiguous bytes to ring end}` (zero-copy
  peek). Caller copies out (`memcpy 0x2d40`, second copy from ring base on wrap), then
  `release 0x459a8` advances `read_idx` by the consumed count. (`dcache` op `0x20c8` on the base
  first, for DMA coherency.)
- **Producer** `enqueue 0x459d0(handle, src, len, _, notify)`: ready-poll → space-check `0x45222` →
  `write_off = write%cap` → `memcpy src → base+write_off` (second copy from ring base when
  `len > contiguous`) → `write_idx += len` → if `notify`: doorbell the peer core
  (`0x45298`→`0x45198`). Generic send wrapper `0x44b38` wraps it with retry-on-full and `notify=1`.
- **open** `0x45904(handle, qid)` resolves a queue id to its struct ptr (waits until registered).

**Framing is per-queue, decided by the two endpoints' code — the transport adds no header:**
- *Demod data ring q22 (DSP→L1C), seen in `dsp_2_l1c`:* length-prefixed records
  `[u16 total_len][payload]` — consumer reads the `u16`, copies that many bytes, advances by it
  (`total_len` counts the prefix). The 8-byte header the L1C task then prepends is *local*
  bookkeeping, not on the wire.
- *The only software sender in `l1c_bllk` (`0x44780` → wrapper → enqueue):* fixed **4-byte** records
  (a per-slot signal/doorbell), `len=4`, **no** `u16` prefix.
- *Command rings (kind 1, count 16/128 × 32 B):* fixed 32-byte slots per `ipc.bin` (not disassembled).

So the `u16`-length scheme is the convention on the variable-length demod rings, **not** a universal
header.

**Offload takeaway + the remaining unknown:** the byte-ring mechanics our AP hook needs for q17/q18
are fully pinned (write bytes to `base+write%cap`, bump `write_idx`, notify; mirror the consumer on
q18). **But** q17 is AP→**DSP**, so its *consumer* is stock `dsp.img` — the exact record format q17's
DSP side expects is **not confirmable from these dumps** (`dsp.img` is DSP-private / undumped). By
symmetry with q22 it is very likely `[u16 len][payload]`, but that is inference, not proof. And
feeding q17 only helps if the stock DSP already consumes it; otherwise we're back to needing custom
DSP code (still blocked). Nail it only via a `dsp.img` dump or by snapshotting q17's live ring while
the stock link runs.

Next offline steps (each a one-liner with the tool):
1. ~~Confirm the endpoint→core binding~~ **DONE**. ~~Decode the message/payload format~~ **DONE** —
   both consumer and producer byte-ring paths decoded (see above). The one thing left that these
   dumps *cannot* settle is q17's DSP-side record format (needs `dsp.img`). Optional: the kind-1
   32-byte command-slot layout, if we end up needing a control queue.
2. Dump `l1c_seg1` (the other ~331 KB of `l1c.img`) and `cp2`'s tail if a future window allows, add
   them to the manifest, and `report` them for any raw-DTCM (`0x72000000`) feed.
3. The moment a plaintext `dsp.img` exists, `s2img.py report`/`ipc` it for the ISA fingerprint (step 2).

The hard blockers are unchanged: **no DSP ISA toolchain** and **no proven unsigned/modified DSP-code
load**. What this pass bought is the *communication* layer — we now know how to reach the DSP (q17 /
DTCM) once we can run code on it.

## Honest recommendation

Pursue it as a background research track, not a latency fix with a near-term date. If the aim is
specifically "constant latency," the DSP port is the correct long-term lever for DUAL but will
not land soon; single-antenna already runs in real time on the AP today. The decrypted-image dump
(step 1) is the gate — it is quick and low-risk but has to be done with the goggles in a
maintenance window, so it waits for you.
