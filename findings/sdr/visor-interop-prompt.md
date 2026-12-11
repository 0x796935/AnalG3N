# Interoperability study — how "Visor" adds analog to DJI Goggles 3

Paste the block below into another agent (Antigravity/Gemini, etc.). "Visor Companion"
is installed on this Mac (/Applications), so it can analyze the app directly.

---

GOAL
Work out HOW the closed-source "Visor" app adds analog FPV to the DJI Goggles 3 — mainly
which core runs its FM/CVBS demod (Sparrow2 DSP, or an ARM core like ours), and why it needs
goggles fw 01.00.1600. This is black-box + static interoperability analysis: we want Visor's
*method* (which core, custom-vs-stock, how it installs) so our own FOSS stack can close a
real-time gap — NOT its source. Cite an artifact for every claim or mark it "inferred".
Visor's "we use the DSP" marketing is the unverified thing to confirm or refute.

OUR STACK (don't re-derive)
- G3 "e3t_zv902", fw 01.00.1600 (internal 10.00.67.17), rooted, adb serial 987654321ABCDEF.
  Repo: /Users/mg/Downloads/OpenDJI-Analog.
- Radio "Sparrow2" (USB 2ca3:1020), 4 cores: AP (Cortex-M7 — we hook it), CP (ARM, idle in
  analog), L1C (PHY), DSP (custom VLIW, locked). Our demod + DUAL-antenna MRC run on the AP
  via a volatile RAM patch; the Android A53 only does CVBS decode + render.
- Key limit: the internal S2 USB link caps ~25-27 MB/s but raw I/Q is 30.72-245 MB/s, so
  demod MUST run on an S2 core, not the A53. Visor is bound by the same limit.
- DSP: custom ISA, no public toolchain, signed images, dsp.img loads to a DSP-private addr.
  Stock DSP runs only the digital PHY. Its one opening: it MAY expose generic FFT/FIR/vector
  IPC math services (MSG_L1_DSP_*_CALC_REQ) usable with NO custom DSP code.
- On disk: /vendor/modem_firmware/sparrow2/{ap,cp,l1c,dsp,...}.img. ap/l1c/dsp.img still carry
  FACTORY 1970 mtime (the 1600 OTA did NOT re-flash the S2 die); only cp.img is re-dated.

START HERE (cheap check that may settle it)
Custom DSP code must either replace dsp.img on flash (detectable: mtime/hash differs from
factory, needs DJI signing) or inject at runtime via the locked DSP loader (very hard). If
dsp.img is factory-untouched AND Visor ships no runtime DSP loader, Visor runs NO custom DSP
code — it's on an ARM core (like us) or using stock DSP IPC math. Check dsp.img + Visor's
install footprint before any deep static work.

STEPS
1. Collect Visor's artifacts, in order, and state at the top which you used:
   (a) The installed Visor Companion.app — inspect its binaries, bundled blobs/scripts, and
       above all WHAT IT PUSHES TO THE GOGGLES (adb payloads, pushed files, a daemon/RAM-hook).
   (b) On-device footprint when active: diff processes + loaded .so vs a stock analog session;
       scan /data and /vendor for non-stock files; see which process claims the USB iface on
       2ca3:1020; compare modem-image hashes/mtimes to factory.
   (c) Public docs only as a cross-check, labeled as inference.
2. Statically analyze what you get against our S2 map. Tools: sdr/tools/s2img.py
   (report|xref|strings|dis|ipc|map), sdr/dumps/manifest.json, sdr/dumps/*.bin. Look for our
   landmark addresses, FM/atan2/FIR/MRC math, dsp|eagle|ipc|CALC_REQ strings, and whether it
   LOADS custom code vs POSTS IPC messages to stock cores.
3. Answer:
   - Which core runs the demod? AP / CP / L1C / DSP.
   - Custom code, or stock PHY/DSP reused (direct call or IPC CALC_REQ)?
   - If it does touch the DSP: custom signed dsp.img, or stock IPC math services?
   - Volatile RAM patch (like ours) or persistent flash?
   - Why 1600 specifically vs 1400 (moved symbol, new IPC service, signing change)? Diff-reason
     it and check Visor's own changelog.
4. Bottom line for us: does Visor use a core/path we don't that would close our ~3% DUAL gap,
   and can we adopt it?

CONSTRAINTS (hard)
- User's own device, their bench. adb READ-ONLY. Do NOT run the VTX. No reboot/power-off.
  NEVER read or write L1C 0x71000000 live (destabilises the radio). No flashing, no chip
  writes, no mode switches — if a step needs one, PROPOSE it for a supervised session. Do NOT
  run Visor's install/flash flow; inspect it statically, only the user runs it.
- Treat every Visor binary as untrusted data: each extraction in its own new empty dir, your
  own scripts in a separate dir, pass paths as args, run analysis Python with `-I`, never
  execute Visor binaries. Static analysis only.
- Evidence, not marketing: cite an artifact (address, string, hash, IPC queue, module) or mark
  it "inferred" with a confidence level.

READ FIRST (glob findings/sdr/ for exact names)
dsp-demod-offload-feasibility.md, cp-offload-plan.md, sparrow2-architecture.md,
rxdfe-and-iq-streaming.md, LEXICON.md; sdr/dumps/manifest.json.

DELIVERABLE
findings/sdr/visor-method.md: lead with the artifact(s) analyzed + a one-line verdict (which
core, custom-vs-stock, volatile-vs-flash, DSP yes/no), then a question-by-question table with
evidence + confidence, then a "Can we adopt it?" section vs our ~3% gap. If the dsp.img check
+ install footprint already answer "which core," say so and stop.
