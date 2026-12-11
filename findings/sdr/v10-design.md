# v10 goggle-side rebuild — design (branch `v10-rebuild`)

Inputs: `v10-current-decoder-spec.md` (what v9.2 does + 53 invariants), `reports/Analog FPV RF and code review.md`
(what references do, what is wrong). Scope stage 1: goggle side only (decoder + daemon worker/control).
Radio hooks (AP/CP) and the int8 baseband stream format stay as they are. Old code is replaced in place.

## Goals
1. One live path, no dead code: int8 FM baseband ring -> line-locked strips -> field rows -> SHM3 / DVR canvas.
2. Latency: render each strip as soon as its lines (+1 line comb look-ahead) are in the ring; a stalled last
   strip never costs a whole refresh (deadline present); concealment never shows a stale scene after a cut.
3. Picture: per-line robust levels, fitted line grid (no per-line tears), windowed-sinc resampling at every
   rate, 3-line chroma comb, ACC for both standards, correct PAL levels, audio-subcarrier rejection.
4. Clean: one decoder object (no file-scope state), small files, each stage host-tested.

## Layout (`sdr/cvbs/`)
| File | Owns |
|---|---|
| `cvbs.h` | public API, config, stats; the only header the daemon includes |
| `cvbs_std.h` | NTSC/PAL constants (line rate, fsc, lines, active window, sync/burst windows, level ratios, V centroids) |
| `cvbs_sync.c` | levels (medians), sub-sample H edges, robust grid fit, V-sync + parity vote, pause/re-anchor |
| `cvbs_line.c` | clamp+despike, luma filter w/ 6.0-6.5 MHz rejection, polyphase sinc resampler, comb, burst/ACC/killer, YUV->ARGB |
| `cvbs_field.c` | row map, concealment (scene-cut aware), deinterlace history + BOB/ELA/WEAVE/ADAPTIVE, native rows, 640x360 blit |
| `cvbs.c` | state machine: acquire -> track strips -> field close; stream view with holes |
| `test_cvbs.c` | signal generator (NTSC/PAL, 525i/625i/240p, bars+ramp+OSD, noise, clicks, holes, pauses, cuts) + tests |

## Stream model
The decoder reads straight from the daemon's ring through a view: `{buf, mask, wr, floor, holes[]}` in absolute
sample positions (no window copies). `floor` = epoch start (nothing before it is contiguous). Holes = gap-fill
ranges (blank-filled by the daemon, as now). Unfilled discontinuities (ring wrap, 3 ms) are found by the tracker as
H-phase steps (kept from v9: known pause lengths, 1.2 us no-pause window, keep-vertical/adopt-H on no model).

## State machine (`cvbs_step`)
- ACQUIRE: newest >= 1.2 fields after `floor` -> edges -> grid (L, phase) -> V-sync + parity -> lock at strip 0 of
  the next complete field (never reaching back over `floor`/a pause).
- TRACK: strip k (4 per field) is processed when `wr` passes its last line + 1 (comb look-ahead). Per line:
  edge near prediction, median levels, lock test. Strip fit updates L (slow) and V (per strip, zero drift).
  Rows are written and reported as staged rows; strip 0 also checks V-sync (+-4 lines) and parity.
- FIELD CLOSE: after the last strip, or forced by `cvbs_field_deadline()` (daemon calls it when the last strip's
  samples are later than the deadline). Missing rows are concealed; result is presented; V += field step.
- Errors keep v9 semantics: coastable (hole / short lock) vs re-acquire; never touch pixels on a failed strip.

## Fixes vs v9 (report refs)
- Levels: per-line median tip/porch; span ratio NTSC 2.5 / PAL 2.333; PAL burst 5.6-7.85 us.
- Discriminator output clamped to [tip - m, white + m] before filtering; 2-sample despike kept.
- Lines rendered at the fitted grid position; per-line edge only used if residual is small (no single-line tears).
- NTSC/PAL parity by vote over the half-line pattern of several V-interval lines (not one line).
- 8-tap windowed-sinc polyphase resampler at 15.36 / 10.24 / 7.68 MSPS (Q15, NEON).
- Luma filter with zeros near 6.0/6.5 MHz at 15.36 MSPS; chroma 3-line adaptive comb (NTSC n-1/n+1, PAL n-2/n+2).
- ACC on NTSC too; colour killer hysteresis kept.
- Seam rows after a hole are marked for concealment (djAI prime_only equivalent).
- Concealment: scene-cut test (temporal vs spatial row-profile error) -> vertical interpolation between the good
  rows around the gap; otherwise motion-compensated from the newest shown field with an edge-matched offset.
  Black-row guard only next to holes.
- BOB output always parity-correct (native rows and 640x360).

## Daemon changes (stage 2)
- Worker loop: `need = cvbs_need(); wait(wr >= need || deadline); cvbs_step(); stage/present`.
- Deadline present for the last strip; perf line keeps the v9 fields that the analysis tools read.
- AUTO gain: act only on lock (or a clear no-signal state), settle one epoch after a change, cap at idx 12,
  target window instead of two thresholds, gain sent with the queued stream request.
- Diversity probe: only when an FM video signal is present (h-sync lock on some chain), backoff not reset by
  switches made on noise, scores on one scale.

## Kept invariants (spec section 6)
All 53 apply unless a fix above replaces them on purpose (K1 PAL ratio, K5 black-row guard scope, K8 parity,
K9 seam rows, K4 BOB parity). Tests port: TEST9-14 (pauses), 15 (colour/V sign), 16 (snow), 18 (deinterlace),
19 (VBI/ring wrap), 20 (10.24), 22 (native rows), 23 (blips), 24-26 (conceal/holes) + new: PAL strip loop with
holes, scene-cut concealment, deadline close, PAL levels, audio-subcarrier rejection.

## Findings on the real capture (2026-12-11, Mobula8 NTSC, captures/ntsc_strong_1.bbd)
- 525i, 262.5-line fields, L = 976.177 samples (-34 ppm), edge jitter 0.12 samples; fsc/fh = 227.49993 (locked).
- Levels: tip -50, blank -29, sync 22 codes, white = blank + 2.5 sync; OSD super-white (~+62). Burst 0.6 x standard
  (receiver attenuates 3.58 MHz) -> ACC needed; v9 had none on NTSC (colours ~1.7x paler than standard).
- Holes: 6.000 ms, ~29/s (17.6 % of samples); grid continuous across them (< 2 samples).
- Receiver spurs at blank level: 1.75 MHz (-24 dB, DC offset at f_inst) and 3.5 MHz (-20 dB, I/Q imbalance at 2 f_inst).
  The 3.5 MHz one is false chroma near black (and near peak white). Radio-stage fix: I/Q-imbalance correction
  before the FM discriminator (CP hook). Goggle side: shadow/highlight chroma fade.
- Burst phase steps: after a hole the line timing is off by 0.3-1.1 samples (25-95 deg of NTSC carrier), and the
  camera's timing wanders ~0.5 sample over tens of lines. Placing each line from its own measured edges was worse
  (burst rms 10.5 vs 9.1 deg): the burst does not follow the edges line by line. Fix in the burst reference:
  a > 30 deg step confirmed by the next two lines is taken at once, a lone outlier skipped. Strong hue streaks over
  the capture: 49 rows -> 5.
- The first 2 samples after each marker run are discriminator-restart garbage (+-60 codes): holes reach 8 samples
  past each edge.

## Status (2026-12-11)
- Ground truth (`cvbs/test_cvbs.c`, ALL PASS): NTSC and PAL, clean / 6 ms holes every 35 ms / CNR 20 dB: colour
  gain within 1 %, hue within 2 deg, step edge at 480.0 px, frame-row parity exact, moving-bar concealment.
  Noise cases use bars clear of 0/1 (RGB clipping of noise biases measured saturation, not the decoder).
- Real capture: 97/97 fields, no slips, 17.3 % rows concealed (28 % with deadline closes, `cvbs_replay -D`).
- Cost on the A55 (single thread, CPU time): 26.4 ms/field (load 6.8, render 14.4, conceal 3.2, measure 1.2);
  parallel load+render over the daemon's 3 threads -> ~11 ms wall, parity with v9. Not yet ahead.
- Daemon: v9 worker (strip windows, full-field TBC, coherent-strip gate) replaced by the cvbs_need/cvbs_step loop
  with the deadline close; v9 decoder, analog_offline and the --analog raw-I/Q CLI test removed.

## v9 vs v10 on the same capture (2026-12-11, `findings/sdr/v9_vs_v10.png`)
- v9 reference rendered through its full-field TBC path (scratch harness, v9 sources from commit 4f153d1).
  Frames registered at (1, -1) px.
- Luma: same levels (percentiles within a few codes). v10 sharper horizontally; no v9 black line artefacts.
- Colour: standard (burst-referenced) level was 1.8x v9 and looked garish (user: too much red/green/blue).
  Default now 60 % of standard (`set-sat <pct>`, 0-200) plus soft chroma coring m^2/(m^2+0.03^2), which takes
  the camera's grey-wall tint down without touching real colour. Per-region U/V now within ~15 % of v9.
- Noise: temporal noise reduction on decoded rows (still pixels 50/50 with the last same-parity field, fades
  out between 8 and 16 luma codes of change). Static wall field-to-field noise: v9 2.2, v10 1.1 (v9 12.5 on
  the left wall: its geometry wobbles).
- Cross-colour (OSD rainbow edges): chroma x (1 - 0.8 comb-disagreement) x fade at sharp luma steps.
- Weave combing (per-32-px-block max): median v9 1984, v10 655.
- Long gaps (field closed early): block vectors are now re-checked per 8-row band against history (at the
  vector's source, H3 moved by 2v vs H1); static where the history clearly shows no such motion. Fixed the
  shifted OSD block that also spread forward through the static fill.

## Known limits / next
- Cost: render (comb/demod/LP) and Lanczos resample are the big items; TNR + cross-colour add ~15 % on the Mac.
- The 3.5 MHz receiver spur wants the radio-side I/Q correction.
