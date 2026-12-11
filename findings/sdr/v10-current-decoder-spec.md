# v10 rewrite input: behavioural spec of the LIVE G3 analog decoder (as of branch v10-rebuild, 4f153d1)

Scope: `sdr/fm_cvbs_demod.c` (6291 lines) + `sdr/fm_cvbs_demod.h` (256 lines), with the calling contract from
`sdr/s2_sdr_daemon.c`. Line refs: **D** = `sdr/fm_cvbs_demod.c`, **H** = `sdr/fm_cvbs_demod.h`,
**S** = `sdr/s2_sdr_daemon.c`, **T** = `sdr/test_fm_cvbs.c`. "L" = samples per line (`tbc_L_exact`),
"fs" = sample rate. All thresholds are in raw int8 FM-baseband codes after `* sign` (sign = -1 if `invert_fm`).
NEON and scalar paths are bit-for-bit intended equivalents; the scalar code is the readable reference.

---------------------------------------------------------------------------------------------------

## 0. What is live on G3

Live path (streaming ring, `demod_worker_main` S:3060-3715):
`fm_cvbs_init / set_video_mode / set_parfor / set_standard / set_deinterlace` (config) →
`fm_cvbs_decode_field_tbc_i8` (acquisition / re-lock, "TBC" mode) →
`fm_cvbs_decode_strip_tbc_i8(…, num_strips=4, …)` (steady state, "SYNC4" mode) →
`fm_cvbs_rows_ok / field_finish / conceal_field / field_end / notify_skipped_strip0 / notify_discontinuity /
last_post_lo` (field assembly) → `fm_cvbs_rows_ok_prefix / native_geometry / native_rows_ready /
render_native_rows` (SHM3 output to sdr-view) and `fm_cvbs_blit_640x360_aspect` (DVR + no-SHM fallback only).

Legacy / non-live callers (see §8): `process_i16` (S:1859 CLI scan-once, `analog_offline.c:89`), `process_i8`
+ `find_vsync_end_iq8` + `begin_disjoint_field` (S:1668-1684, CLI `mode_analog_test` raw-IQ route),
`process_phase_i8` (`analog_offline.c:94`, tests), `decode_slice_tbc_i8` (tests 7-9 only),
`blit_640x360` (no caller), `blit_band_640x360_aspect` (only via `blit_640x360_aspect` + tests).
`mods/mods/sdr-view/sdr_view.c` calls no `fm_cvbs_*` function; it consumes SHM3 slots (§4.6).

Input formats seen by the live decoder: one signed byte per sample, FM-discriminated baseband
(127 codes == pi rad/sample), at 15.36 MSPS (CP offload, `g_cp_ready`), 10.24 MSPS (AP 3:2 polyphase fallback)
or 7.68 MSPS (FAST_BW, vmode 1). Rate selection S:2951-2953: `want_fs = vmode==1 ? 7.68M : (cp_on ? 15.36M : 10.24M)`.
Gap-fill marker bytes (0x7f/0x80 alternating, "0x807f") **never reach the decoder**: the daemon's ring writer
(`bb_hole_scan/bb_ring_push` S:2469-2560) replaces runs >= 256 B with `g_fill_byte` (current blank level,
clamped to [-127,126] so it can never be a marker, S:3363-3370) and records the hole range; the worker passes
it as `d->hole_s/hole_e` (window-relative) for each strip (S:3226-3240) and zeroes it after the call (S:3247).

---------------------------------------------------------------------------------------------------

## 1. Public API actually used + calling sequence

### 1.1 Functions (live)

| Function | D: lines | Inputs | Writes / effects | Returns |
|---|---|---|---|---|
| `fm_cvbs_init(d, fs, enable_color)` | 238-274 | fs (0→15.36M), color | zero whole struct; `deint_reset_history`; if d==s_prev_owner: `s_prev_valid_h=0`; std=AUTO, vmode=color?QUALITY:FAST_BW, deint=BOB, detected_std=NTSC, out_h=240, legacy LPF alphas | - |
| `fm_cvbs_set_video_mode` | 309-317 | mode | `enable_color = mode!=FAST_BW`, `pal_prev_valid=0`, TNR invalid, deint history reset | - |
| `fm_cvbs_set_standard` | 276-307 | AUTO/NTSC/PAL | `force_std`; TNR invalid; deint reset; parity+valid+interlaced_score=0; forced: detected_std, out_h 288/240 | - |
| `fm_cvbs_set_deinterlace` | 319-330 | 0..3 (clamped) | history reset only when switching to/from a mode < WEAVE | - |
| `fm_cvbs_set_parfor` | 332-336 | parfor fn or NULL | `d->parfor` | - |
| `fm_cvbs_decode_field_tbc_i8(d,bb,count)` | 3733-4343 | >= 32768 samples, any alignment | full re-acquire, renders fb, exports lock geometry (§2.10) | 1 locked field rendered, 0 fail (`tbc_last_err` 21..27) |
| `fm_cvbs_decode_strip_tbc_i8(d,bb,count,strip,n,&v_rel)` | 4698-5285 | window (>= 12288 samples), strip 0..n-1, n ∈ {2,4,6}, `*v_rel` = predicted V origin (window-relative, fractional) | renders strip rows, row_ok, updates lock state, `*v_rel` | 0 fail (err 1-9), 1 ok, 2 pause tracked (0 px touched), 3 rendered + tail pause tracked |
| `fm_cvbs_rows_ok` | 5289-5295 | | | count of `row_ok[0..out_h)` |
| `fm_cvbs_rows_ok_prefix` | 5297-5304 | | | first row with row_ok==0 (or out_h) |
| `fm_cvbs_field_finish` | 5306-5310 | | if `!strip0_seen && parity_valid && interlaced_score>=2`: `field_parity ^= 1` (parity advances exactly once per field) | - |
| `fm_cvbs_conceal_field` | 5350-5490 | | fills row_ok==0 rows of fb (§4.2), cc_* counters | rows concealed (0 if none) |
| `fm_cvbs_field_end(d, presented)` | 5327-5336 | | presented: `conceal_note_shown` (s_cc_prev := fb) + `deint_snapshot_field_end`; always `strip0_seen=0`, `row_ok[]=0` | - |
| `fm_cvbs_notify_skipped_strip0` | 208-212 | | `deint_snapshot_before_write` only (no parity change) | - |
| `fm_cvbs_notify_discontinuity` | 177-182 | | deint history + conceal history invalid, `field_parity_valid=0` | - |
| `fm_cvbs_last_post_lo()` | 172-175 | | reads global `s_last_post_lo` (window-relative t_base of the last post-pause H grid, set by `tbc_track_pause_exact` D:4565) | double |
| `fm_cvbs_native_geometry` | 6150-6167 | | | rows (2*out_h full-frame or out_h field), frame_h = 2*out_h, fmt bits FIELD(1)/PARITY(2)/NEAREST(4) |
| `fm_cvbs_native_rows_ready(d, field_rows_done)` | 6169-6178 | | | native rows renderable: field mode = done; full-frame = 2*done-1; >= out_h → all |
| `fm_cvbs_render_native_rows(d,dst,stride,r0,r1)` | 6228-6246 | | deinterlaced rows [r0,r1) at native res (parfor if span >= 48) | - |
| `fm_cvbs_blit_640x360_aspect` | 6276-6280 → 6248-6274 | 16:9 or 4:3 | 640x360 canvas with deinterlace + vertical scale | - |
| global `fmcvbs_ntsc_vflip` | D:149, H:180 | default 1 | NTSC V sign (§3.6); set by `analog.cmd set-ntsc-vflip` S:4497 | |

Struct fields the daemon reads directly (S grep): `hsync_count, detected_std, invert_fm`(also written), `color_lines_count,
tbc_L_exact, vsync_count, interlaced_score, click_rate, video_mode, field_parity_valid` (also **written** = 0 on
re-anchor S:3263), `deinterlace_mode, color_locked, tbc_last_seg_lo, tbc_last_err, sample_rate_hz, hole_s, hole_e`
(**written**), `field_parity, tbc_vsync_off, tbc_last_nsegs, tbc_last_err_val, tbc_has_vsync, tbc_frame_blank,
hsync_locked`(legacy), `frames_completed, cc_black`. The rewrite must keep equivalents (or an explicit accessor).

### 1.2 Configuration (S:2949-2992, called every loop iteration)
Re-init (`fm_cvbs_init` + `set_video_mode` + `set_parfor(g_par_ok ? parfor_dispatch : NULL)` + copy `invert_fm`)
when reset requested, first use, or fs changed. Otherwise only `invert_fm` / video mode updated. `set_standard`
only when `g_std_override` changes. `set_deinterlace` when `g_deinterlace` (default 0 = BOB, S:755) changes.
Epoch change / vmode change / reset / aspect change → `strip_field_close(0)` and drop to TBC mode (S:3122-3142).

### 1.3 Full-field TBC path (S:3528-3715)
1. `field_b` = PAL 212992 / NTSC 180224 (325 / 277 lines @10.24M) ×3/4 at 7.68M, ×3/2 at 15.36M (S:3530-3533).
2. Window: if a recent clean V estimate `est_v` exists (and `est_v - pre_l*L >= epoch start`), decode the
   field-aligned window `[v - pre_l*L, +field_b)` of the newest complete field, `pre_l` = NTSC 10 / PAL 12 lines
   (S:3541-3561; fix: latest-bytes window tore field N+1 top over field N bottom). Else latest `field_b` bytes.
   Waits for data (`bb_wait_for_wr`), copies out of ring (`bb_ring_copy_out` handles wrap; decoder sees linear buffer).
3. `tbc_ok = fm_cvbs_decode_field_tbc_i8(...)`. `cvbs_ok = tbc_ok && h_gain >= (frames_completed>=4 ? 28 : 40)
   && vsync_ok` (vsync_ok fails for < 4 consecutive no-V-sync fields once locked) (S:3594-3605).
4. On `cvbs_ok && tbc_has_vsync && L>200 && tbc_last_seg_lo>=0` → enter SYNC4 (S:3619-3652):
   `v_abs = win_start + tbc_vsync_off`; `seg_floor = max(win_start + tbc_last_seg_lo, epoch_start)`;
   `field_odd = (il && parity_valid) ? (parity==0) : 0`; advance `v_abs` by field steps (312|262 + (il ? field_odd : 0))·L
   (toggling field_odd, max 16) while `v_abs-10L < seg_floor` or `v_abs+(first_act+strip_h+4.5)L < wr-15L`
   (always start at strip 0 of a complete post-pause field; never reach back across a pause).
5. Present unless "hold_good" (<120 ms since last good field and this one failed): render full frame
   (`render_live_video_band`), then `strip_field_close(presented)` → `fm_cvbs_field_end`. Snow (`!cvbs_ok`) paced 16 ms.
   If `adv >= 2 && !g_conceal` → `notify_discontinuity`.

### 1.4 SYNC4 path (S:3144-3525), per strip k = 0..3 (strip_h = 72 PAL / 60 NTSC, first_act = 23 PAL / 20 NTSC)
Window around absolute V origin `stream_vsync_abs` (S:3162-3171):
- k=0: `[V-10L, V+(first_act+y1+4.5)L]`; middle: `[V+(first_act+y0-3)L, V+(first_act+y1+3.5)L]`;
  last: `[V+(first_act+y0-3)L, V+(first_act+active_h+2.5)L]`. Window > FM_FIELD_PAL_B or negative → TBC.
- Ring lapped (wr > win_start + ring-64K) → close field, TBC. Stale by > 95 L (≈6 ms) → **skip** strip: strip 0
  → `notify_skipped_strip0` (conceal on) / `notify_discontinuity` (off); last strip → present/close field, step V.
- Hole range computed and stored in `hole_s/hole_e` (S:3226-3240), `v_rel = V - win_start`.
- `sl_ok = decode_strip(...)`; hole zeroed after.
Result handling:
- `2` and not yet retried and |new V − predicted| < 12 L → **re-anchor**: retry same strip on new V
  (strip 0: `field_parity_valid = 0`, S:3263). Fix comment S:3251-3257: skipping ahead dropped every 2nd field (~20 fps).
- `2` (real pause): present+close the field (concealment fills missing rows), new V = `win_start+v_rel`, advance
  by field steps until `new_v-10L >= max(win_start + fm_cvbs_last_post_lo(), epoch_start)` and not stale
  (`new_v+(first_act+strip_h+4.5)L >= wr-24L`), next strip 0. `!g_conceal` → `notify_discontinuity`.
- `0`: err 6 with miss streak < 2, or err 9 with miss streak < num_strips → **coast** (treat like skip;
  V prediction intact). Other errors → (conceal && k>0) present partial field, then close, back to TBC.
- `1`/`3`: update `g_fill_byte` from `tbc_frame_blank` (S:3363-3370); `est_v = win_start+v_rel`; for k<3
  `video_stage_rows(y1-2)` (staged presentation, S:3375). At strip 0 with valid parity:
  `field_odd = il ? (parity==0) : 0` (S:3421-3424). `3`: present the field now, advance V like pause (S:3425-3447).
  `1`: `V = win_start + v_rel` (anchor refresh **every** strip — zero cumulative drift); last strip: present,
  `V += (312|262 + il*field_odd)·L`, toggle field_odd.
- Present decision `strip_field_present` (S:3026-3045): conceal on (default `g_conceal=1`, S:776):
  `present = rows_ok >= 24`; `field_finish`; if present `conceal_field`. Conceal off: legacy coherent-strip gate
  (all 4 strips, or 3/4 after >=2 dropped fields, 2/4 after >=4). Then `strip_field_close(p)` → `field_end(p)`.

### 1.5 Output staging (S:1087-1125, 1330-1350)
`video_stage_rows(n)`: clip n to `rows_ok_prefix`; `native_geometry` → open SHM3 build slot
(`shm3_begin(640, rows, frame_h, fmt)`); `native_rows_ready(n)` → `render_native_rows(stage_rows, ready)`.
At presentation the remaining rows `[g_stage_rows, rows)` are rendered and the slot committed (tear-free: a slot
is only shown complete). Invariant: rows staged early are never modified later in the field (prefix of row_ok,
2-row margin; strip k+1 never rewrites fb rows < its strip_y0 in QUALITY, §2.8).

---------------------------------------------------------------------------------------------------

## 2. Sync and TBC

### 2.1 Constants
PAL: 312-line field modulo, first_active 23, active_h 288, fsc 4433618.75, L_nom = fs/15625.
NTSC: 262, 20, 240, fsc 3579545.4545, L_nom = fs/15734.265734. Row 0 = PAL line 23/336 (BT.601), NTSC line 20.
`TBC_MAX_EDGES 512`, `TBC_MAX_LINES 384`, `TBC_MAX_SEGS 4` (D:1490-1492). Output 640 x out_h (240/288) ARGB.
Rate-dependent: edge search `e_win` 8 (<9M) / 11 (<12M) / 15; boxcar `e_box` 2 (<12M) / 4, `e_inv` 0.25/0.125
(D:2855-2858, 4386-4389). Duty/VBI scan stride `dstep` 8 (<12M) / 16.

### 2.2 Levels — full field (D:3746-3785)
- Histogram of every 4th sample (`*sign`), p2 / p98 percentiles; `span = p98-p2`; span < 18 → err 21.
- Click rate: |v - avg(v[-1],v[+1])| > 58 on every 8th sample; `click_rate = 0.65·old + 0.35·new`.
- `sync_thr = p2 + 0.18·span`; `span_gate = max(span, 3.5·tbc_frame_sync_h)` (if sync_h known) — used for line
  lock gating so dark scenes don't shrink the gate.

### 2.3 Levels — strip (D:4722-4769)
- Histogram every 16th sample, **skipping hole ±4 samples**; click rate rate-limited (rise <= +0.06 per strip),
  `click_rate = 0.78·old + 0.22·new` (fix: one RF blip must not kill colour of a whole strip).
- sl_span < 10 → err 9 if a hole is present else err 1 (dead RF).
- `span = 0.85·tbc_span + 0.15·max(sl_span, 0.75·3.5·sync_h)` (anchored so all-black/all-white strips keep lock).
- `sync_thr = meas_ok ? p2+0.18·span : 0.85·tbc_sync_thr + 0.15·(frame_blank − 0.37·sync_h)`,
  `meas_ok = sync_h>6 && click_rate<0.015`. (blank−0.37·sync_h == sync_tip+0.18·span when span=3.5·sync_h.)

### 2.4 H-sync edges
Full field (D:3787-3850): running boxcar (16 samples at >=12M as 4 blocks of 4; 8 at <12M) stepping 4 samples;
a low run of width in [2.2, 7.8] µs emits edge = `low_start − 6` (16-box) / `− 2` (8-box). Need >= 25 edges
(18 once `frames_completed>=4`) else err 22.
Per-line sub-sample edge (`tbc_analyze_slice` D:2703-2796, same code in pause tracker D:4511-4556):
for line m, `t_pred = t0 + m·L`; only if `duty[m] < 0.28`; sliding boxcar of 2·e_box samples over ±e_win around
t_pred; falling crossing of sync_thr: `cand = (p−1) + frac − 0.5`, `frac = (prev−thr)/(prev−cur)`; nearest to
t_pred within `e_win−1.5`. Line levels: sync tip mean over [0.9, 3.8] µs after the edge, blank (back porch)
mean over [5.2, 8.6] µs; `sh = blank − tip`. **Locked** iff edge found and `0.12·span < sh < 0.52·span`.
Unlocked lines keep `t_edge = t_pred`.

### 2.5 Line length / grid (full field)
- Segmentation `tbc_segment_edges` (D:1536-1584): walk edges keeping an anchor; an edge within ±0.0265·L_nom of the
  L grid continues the segment; 0.43-0.57 L steps and multiples of 0.5 L (equalising/broad pulses) are
  tolerated without moving the anchor; a new segment starts only if the next 4 edge steps are on a consistent
  0.5 L grid AND >= 3 of them are off the old grid (±0.0285 L). Splits at the exact first post-pause edge
  (never swallows a post-pause V-sync into the pre-pause segment). Max 4 segments.
- Circular-phase R (`tbc_eval_circ_R_strided` D:1519-1532): mean resultant length of edge phases at period L_cand.
  Per segment (>= 18 edges; stride 2 if > 120) try L_nom + {−0.16,−0.08,0,0.08,0.16}·L_nom/983; best R, L, phase.
  Overall R = edge-weighted mean (needs >= 20 edges).
- Standard choice (D:3852-3904): forced std evaluates only that std. AUTO and `frames_completed>=4`: evaluate the
  current std first, the other only if R < 0.72. Otherwise both. Tie bias 0.015 toward current std.
  best_R < 0.36 (0.28 when locked) → err 23.
- Per segment (D:3916-3957): segment R >= 0.40 (0.30 locked); 2-pass OLS of edge time vs integer line index
  (pass 0 inliers |res| < 0.06·L, pass 1 |res| < 18 samples), >= 16 inliers, `L` within ±1.5 % of nominal.
- Segment sample bounds (D:3959-3990) — never straddle a pause: `blo` = 24 for the first segment, else
  `edges[s0]−16`, or up to 8.5 L before `edges[s0]` (not crossing `prev_end = edges[s0−1]+1.2L`) when a > 3-line gap
  precedes it (to catch a post-pause V-sync). `bhi` = count−24 for the last segment, else
  `min(edges[s1]−L−16, edges[s1−1]−16)` (stop before the last pre-pause line's active video); t0 moved to the first
  line >= blo; n_lines = (bhi−t0)/L (16..384).
- Strip path uses the OLS refinement inside `tbc_render_segment_band` (D:2946-2962) over locked lines (>= 24):
  accept L_fit within ±450 ppm of nominal, else keep L and only refine t0. Then (D:5242-5259, clean strips only)
  `L = 0.94·L + 0.06·L_fit`; new V origin from the OLS fit evaluated at the strip midpoint
  (`t_mid − (first_act+seg_start_y+mid)·L_new`); sync_h / blank EMA 0.88/0.12; `tbc_span`, `tbc_sync_thr` stored.
  On weak-flywheel strips L and V are **held** (snow must not pull phase).

### 2.6 V-sync (broad pulses) and parity
- Duty per line (D:4007-4023): fraction of 4-sample sums (stride dstep) below `vs_thr`; full field
  `vs_thr = p2 + 0.14·span` (strict: 0-IRE black never fools it).
- Run detection (identical in 3 places D:4025-4052, 4588-4614, 4824-4849): start at duty > 0.30, extend while
  > 0.30, bridge a single sub-threshold line if the next is > 0.30 and run < 5; accept runs of 2..6 lines with
  peak >= 0.55 (pause tracker 0.58); keep the largest duty sum (after sum >= 1.80 a new run must beat it by 0.30).
  Valid if sum >= 1.25 (tracker 1.35). Centroid `vcent` = duty-weighted line index.
- Parity `tbc_measure_vsync_parity` (D:1643-1699): half-line duties h0 (first half of line) / h1 (second half) of the
  first run line (if h0 >= 0.48, look one line earlier for a 0.5H start: pf0<0.28 && pf1>=0.45).
  `h1−h0 > 0.30 && h1 >= 0.45` → 1 (odd/bottom, broad starts at 0.5H); both >= 0.45 → 0 (even/top).
  PAL only, if undecided: same on the last run line (end at 0.5H → 0, full → 1). Else −1.
- Origin: `vs_orig = round(vcent − vs_nom_cent)`, vs_nom_cent parity 0: PAL 1.80 / NTSC 5.00; parity 1:
  PAL 1.20 / NTSC 4.50; unknown: PAL 1.50 / NTSC 4.50 (fix D:4059: old 3.80/3.20/3.50 put rows 0-1 on blanking
  lines 21-22 and cropped 309-310). Rows: `fl = (m − vs_orig) mod field_lines`, `y = fl − first_active`.
- Parity state `tbc_update_field_parity` (D:1701-1720): measured parity differing from the previous measured one →
  `interlaced_score += 2` (cap 8); same → `−1` (floor 0). Unmeasured: toggle if valid && score >= 2, else
  parity=0 and invalid. Interlaced ⇔ `interlaced_score >= 2`. 240p/288p cameras measure the same parity every
  field → score decays to 0, parity stays 0, field step constant 262/312, deinterlacers fall back to single-field.
- Field stepping (daemon): `(312|262) + (il ? field_odd : 0)` lines, `field_odd = (parity == 0)` measured at strip 0;
  i.e. after an even field comes a 263/313-line step, after odd 262/312.
- Dark-VBI fallback (D:4073-4096): when no broad V-sync in a segment, the 22 (PAL) / 19 (NTSC)-line window of lowest
  mean active level is the VBI. **Only used before the first lock** (`frames_completed == 0`); once locked a missing
  V-sync returns err 25 (fix D:4115-4117: dark-VBI guesses caused bottom-OSD vertical roll).

### 2.7 Pause / gap handling
Known stream discontinuities (Sparrow2): 6.000 ms DMA seize (`fs·0.006`), 3.000 ms (dup2=1), SHARERAM ring wrap
`fs·163840/15.36M` (`fs·162816/15.36M` at fs < 12M) (D:4136-4140, 4400-4402).
- Full field: origin propagated from the primary (V-sync) segment to neighbouring segments if the inter-segment gap
  plus one of the 3 pause lengths is an integer number of lines within ±0.025/0.020/0.020 L (D:4131-4180). Coverage
  guard (locked): if > 1 segment and verified segments cover < half the active rows → err 26 before touching fb
  (fix: half-stale checkerboard tears, D:4182-4204).
- `tbc_track_pause_exact` (D:4379-4680), scan from `scan_start` (>=16, multiple of 8):
  1. edges by boxcar width gate, width [3.1, 7.6] µs (rejects 2.35 µs equalising pulses), max 128;
  2. last contiguous segment with >= 5 edges, circular R at L >= 0.78, phase → `t_base` (first post-pause line);
  3. verify up to 72 lines (edge + sh gate): need (>=5 locked and run >= 4) or >= 7 locked; `t_post0 = t_base +
     mean residual`; **sets global `s_last_post_lo = t_base`**;
  4. Anchor A: broad V-sync in the post-pause grid (thr `sync_thr − 0.04·span`, peak 0.58, sum 1.35) → origin
     with parity-centred vs_nom_cent → return 4;
  5. reject "no pause" (H phase within 1.2 µs of prediction → 0; fix D:4634-4636: the old fixed 24 samples left
     17-24 sample camera frame-restart steps in a dead zone, 12 fps instead of 50);
  6. Anchor B: (t_post0 − v_in + pause)/L integer within 0.025 (6 ms), 0.020 (ring), 0.020 (3 ms) → return 1 with
     `v = t_post0 − n·L`;
  7. no model: keep predicted vertical, adopt new H phase `v_in + rem_sym(t_post0−v_in, L)` → return 5
     (fix D:4672-4676: returning 0/err 7 forced a whole-field re-acquire that lost 2-3 fields and published a torn frame).
  Any failure before step 4: `*diag = 999` if `tbc_has_broad_vsync` (>= 3 consecutive half-lines > 50 % below
  `sync_thr−0.04·span`, D:4347-4370) — "pause landed in VBI" → strip coasts with err 6.
- Strip decoder calls the tracker (only when **no hole**) on: missing V-sync in strip 0, V-sync outside ±4 lines,
  VBI intrusion in strip >= 1, < 68 % lines locked (scan from tail break, retry from 16), and after a clean render
  with a tail break (→ 3). Tracker non-zero → strip returns 2 (or 3), `*v_rel` = post-pause origin.
- Tail break (D:2917-2940): first run of 4 unlocked non-hole lines after which <= 3 lines lock again; render stops
  1 line before it (never draw a line cut mid-way by a pause); post-process and row_ok clipped there.
- Holes (gap fill, djAI port): `tbc_line_in_hole` (D:2802-2806) = line start `ls` with
  `ls + 2.05L > hole_s && ls − 1.10L < hole_e` (2 lines before: 2D comb reads the next line; 1 after: discriminator
  click at resume). Hole lines: not locked, no burst, never rendered, not counted as pause cliff. Strip 0 with the
  hole over `[v−6L, v+20L]` (`vs_hidden`) skips the V scan and renders on the predicted origin (D:4801-4857).
  `need_active −= hole rows`; < 6 → err 9 (strip 0 checks this **before** touching parity/history, D:4927-4931).
  min lock requirement floor 6 (not 16) with a hole. Failures with a hole report err 9, never 6/7.
- Ring wrap of the daemon ring is handled by the daemon (`bb_ring_copy_out`); the decoder always gets a linear window.
  Epoch start (`g_bb_epoch_start_wr`) is a hard floor for any window/origin (S:3279, 3628).

### 2.8 Strip geometry (D:4785-5034)
- Strip 0: V scan of 23 lines from `v_rel − 9L` (fewer pre-lines near window start; needs 23 lines in window
  else err 2). Two threshold passes when sync_h known: `frame_blank − 0.48·sync_h`, then `p2 + sync_h − 0.48·sync_h`;
  otherwise `sync_thr − 0.04·span`. No V-sync: pause track → 2; diag≠0 → err 7; weak signal
  (`frames_completed >= 4 && (click_rate >= 0.015 || tbc_best_R < 0.72)`) → V flywheel on prediction; else err 3.
  V-sync more than ±4 lines from prediction → pause track → 2, else err 7/4.
  Renders rows `[0, strip_y1+2]` (QUALITY; `[0,strip_y1]` otherwise), needs >= strip_y1−2 lines (err 5).
  Then `deint_snapshot_before_write`, `tbc_update_field_parity(meas_par)`, `strip0_seen = 1`.
- Strip k>0: lines from `start_y = strip_y0 − 2` to `strip_y1+2` (QUALITY) / `strip_y1` (others) / `active_h−1` (last);
  needs >= strip_h−2 lines (err 5). VBI intrusion guard (D:4970-5014): 4 consecutive half-lines > 50 % below
  `min(frame_blank, p2+sync_h) − 0.50·sync_h` inside the strip's lines → pause track, else err 8 (never paint a
  21-line black VBI bar mid-picture). Render range `ren_y0 = QUALITY ? start_y : strip_y0` (QUALITY renders the 2
  overlap rows into the YUV planes only, for comb/post-process context).
- Lock requirement `min_req = 68 % of need_active` (floor 16 / 6 with hole). Below it: pause tracking; then weak
  flywheel re-render (needs no diag error, no pause cliff (`tail_break>=4`, >= 6 lines after it, >= 60 % locked
  before), `frames_completed >= 4`, >= 25 % (floor 8) locked); else err 9 (hole) / 7 (diag 1..998) / 6.
  **On failure zero pixels of fb are touched** (render band returns before rendering when n_locked < req).
- Gap fill inside strip (D:5119-5184): 1-3-row gaps → causal median of (top, left, bottom) per channel (YUV planes in
  QUALITY, ARGB otherwise); >= 4-row gaps keep previous-field pixels (QUALITY: unpack fb row to YUV so post-process
  has data).
- Counters: strip 0 → `vsync_count++`; last strip → `frames_completed++`; `hsync_count += locked`,
  `color_lines_count`, `color_locked`, `last_burst_amp`.

### 2.9 Line → row mapping inside `tbc_render_segment_band` (D:3139-3191)
For each line m < break_m: skip hole lines; unlocked lines only with `allow_flywheel` and only if `line_sh >=
−0.5·sync_h` and not a VBI line (16 probes over 12..58 µs, >= 6 below `sync_thr−0.04·span` → skip). Locked lines
skipped if `|blank_avg − frame_blank| > 0.75·sync_h`. Lines before the segment's V-sync are skipped if the same row
recurs after it (they belong to the previous field and sit 0.5 line off). Per row keep the line with least cost
(locked: |sh − frame_sync_h|; unlocked: 1000 + that).
Frame levels: `frame_sync_h` = median sh of locked lines (>= 5, else 0.2857·span), `frame_blank` = mean blank;
weak strips (< 24 locked, flywheel) blend 70 % toward the stored EMA. `video_span = max(12, 2.5·sync_h)`
(see known issue K1). Return without rendering if locked < max(6, min_req).

### 2.10 Full-field result export (D:4206-4342)
Before render: `deint_snapshot_before_write`, parity update with the primary segment's measured parity; set
`detected_std`, `out_h`. Render primary segment (flywheel if `click_rate > 0.02 || best_R < 0.70`), then other
segments with an origin (no flywheel); rows already written by an earlier segment are not overwritten.
total locked < 20 → err 27 (**note: fb already partly overwritten at that point**). QUALITY: 1-3-row gaps median
in YUV, larger gaps from previous fb, then full post-process; other modes: ARGB median for 1-3-row gaps.
Export from the LAST segment with an origin and >= 8 lines (closest to the live edge): `tbc_L_exact`,
`tbc_vsync_off = t0 + vs_orig·L` (window-relative), `tbc_last_seg_lo = bound_lo` only if that segment is the last
one and ends within 14 L of the buffer end (else −1 → daemon must not enter SYNC4 on a stale pre-pause phase),
`tbc_sync_thr`, `tbc_span = span_gate`, `tbc_frame_sync_h/blank` (primary), `tbc_best_R`, `tbc_last_nsegs`,
`tbc_has_vsync = vs_found && origin && best_R >= 0.55`. `est_snr_db = 10·vs_found + 20·best_R`.
Error codes full field: 21 span, 22 edges, 23 R, 24 no valid segment, 25 no V-sync once locked, 26 coverage, 27 locked<20.
Error codes strip: 1 dead RF, 2 strip-0 window too short, 3 no V-sync (clean signal), 4 V-sync off > ±4 lines,
5 window too short, 6 < 68 % locked / VBI-cut (coastable), 7 post-pause phase mismatch, 8 VBI in active strip,
9 strip (almost) entirely inside a gap-fill hole (coastable). Early-argument rejects (D:4701-4704) return 0
without resetting `tbc_last_err` (stale value).

---------------------------------------------------------------------------------------------------

## 3. Line rendering

### 3.1 Parallel analysis (`tbc_analyze_slice`, D:2703-2796; parfor if n_lines >= 36)
Per line: edge snap, lock, sync/blank levels (2.4), burst (if `do_burst = enable_color && vmode != FAST_BW &&
fs >= 10M` and line locked and duty < 0.25): window [5.3, 7.8] µs after edge, mixed with a continuous oscillator
whose phase is `w_sc·(absolute sample index)` (`w_sc = 2π·fsc/fs`), blank removed; `b = (2/n)·(Σv·cos, −Σv·sin)`.

### 3.2 Per-line sample conditioning (`tbc_render_slice` D:1887-2038)
Window `[f_act0 − pad, f_act0 + act_dur + pad]`, pad 10 at 9-12M else 8; `f_act0 = edge + act_start_off`;
`act_start_off` PAL 10.6 µs / NTSC 9.75 µs; `act_dur` PAL 52.0 / NTSC 52.4 µs → 640 px (`px_step = act_dur/640`).
- QUALITY: despike 1-sample (|c − avg(l,r)| > 52, 80 at fs<12M → avg) and 2-sample (|c − avg(l2,r2)| > 102 (130)
  and |l2−r2| < 36 → avg2; catches 2π FM clicks without touching vivid chroma) then symmetric 5-tap LPF:
  - fs >= 12M: `[c2,c1,c0,c1,c2]` = `[−0.02047, 0.15798, 0.72499]` (5.5 MHz Blackman-sinc) blended toward
    `[0.0625, 0.25, 0.375]` (3 MHz Gaussian) by `sb = clamp((click_rate − 0.028)/0.032)`;
  - fs < 12M: identity (the M7 3:2 polyphase already band-limits; keeps PAL 4.43 MHz) blended toward
    `[0, 0.125, 0.75]` (D:3235-3251).
- FAST_BW (7.68M): 1-sample despike (> 52) then `[0.125, 0.75, 0.125]`.
- RAW_CLR: `tbc_sample_despiked` (> 58 → median3) + 1-pole IIR, `alpha` from fc = min(0.42·fs, 6.4 MHz) (D:257-263).

### 3.3 Resampling to 640 px (colour path, D:2099-2200)
- 9M <= fs < 12M (10.24 MSPS) and window fits: 64-phase Lanczos, Q16 position + 512 rounding:
  NTSC 8-tap Lanczos-4 (`s_sinc8`), PAL 12-tap Lanczos-6 (`s_sinc12`), DC-normalised, built lazily
  (`tbc_init_sinc12` D:1751-1792).
- Otherwise (15.36M, or edge cases): linear interpolation in Q16 (or clamped float). Computes 644 px (x=-2..641).
- Mono path: linear; luma = `0.5·raw + 0.25·(raw(x−h)+raw(x+h)) − blank` with h = half subcarrier period
  (`0.5·fs/fsc`) (fsc notch) except `fs < 10M` (direct luma). FAST_BW at < 10M: Q16 linear with
  `y = (luma·y_scale − 4)·255/247` directly to ARGB grey.

### 3.4 Luma/chroma separation (D:2202-2369)
`h_px = sc_half_f / px_step` (fractional px of half a subcarrier cycle, interpolated):
`avg_pn = ½(raw[x−h] + raw[x+h])`, `y_1d = ½(raw + avg_pn) − blank`, `c = raw − avg_pn` (1D half-cycle comb).
QUALITY only: 2D comb with the previous rendered line of the same comb slot (NTSC: previous row, `comb_d=1`;
PAL: 2 rows back, slot `y&1`, `comb_d=2`), allowed only if that line's edge time matches `comb_d·L` within 0.55
samples. Weight `w2d = 0.88` if vertical luma change (normalised) <= 0.035, linear to 0 at 0.15:
`y = y_1d + w2d·(½(raw_nb + prev_raw) − y_1d)`, `c = c_1d + w2d·((raw_nb − prev_raw) − c_1d)`.
Per-slice comb buffers live in `s_tbc_ws[slice]`; non-first slices start 2 lines early (warm-up, no output) so
strips/slices are seamless.

### 3.5 Burst lock per strip/segment (D:2985-3137) — one reference per segment, not per line
1. Gate bursts: scale by `1/video_span`, keep 0.016 < |b| < 0.65.
2. Line-to-line drift `dphi_line = arg Σ b[m]·conj(b[m−step])/step` (step 2 PAL, 1 NTSC; >= 8 pairs), clamp ±0.25 rad.
3. De-rotate by `−m·dphi`, accumulate even and odd lines separately; outlier rejection (HaloG3N): drop lines whose
   phase is > 60° off their parity group's mean (keep result if >= 6 lines and >= 25 % survive).
4. PAL V-switch: `pal_even_vsign = cross(even, odd) >= 0 ? −1 : +1`; rotate even/odd sums by ±45° to the −U axis
   and add; NTSC: add even+odd. `u_amp = |sum|/n`, coherence `coh = u_amp / mean|b|`.
5. Colour killer (stateful, HaloG3N): `burst_sat = clamp((u_amp−0.014)/0.022)·clamp((coh−0.36)/0.22)` if
   u_amp > 0.018 && coh > 0.36; `cr_sat = clamp((0.068 − click)/0.038)` (on: `(0.095−click)/0.050`);
   `tbc_sat_ema`: peak-hold up, 0.25 release; on when ema >= 0.14 && burst_sat >= 0.08, off when ema < 0.06.
   Needs n_valid >= 12 (6 when on), `ref_ok` (u_amp > 0.014/0.010, coh > 0.30/0.22) and `ema·cr_sat >= 0.08/0.05`.
6. ACC: `acc_t = clamp(0.15/u_amp (if u_amp>0.025 else 1), 0.85, 1.15 + 0.90·coh_sat)`, EMA 0.25 in `tbc_acc_ema`,
   applied to PAL only. `c_gain = (QUALITY 2.15 : 2.35)·chroma_sat·(PAL ? acc : 1)`, `c_scale = ½·c_gain/video_span`.
   `tbc_seg_color_ok` exported per strip.
Per line (D:2042-2084): reference = segment unit vector rotated by `m·dphi`, blended 25 % toward this line's own
burst if within ~41° (dot > 0.75) (PAL line burst first rotated ±45° by its V-switch sign). `ref = −unit` (burst
on −U). Oscillator phase at first pixel `w_sc·f_act0 + (w_sc_eff − w_sc)·(act_start_off − 6.55 µs)` with
`w_sc_eff = w_sc + dphi/L` (subcarrier is continuous on the sample timeline; drift referenced to burst centre);
per-pixel rotation table `s_lo_cos/sin` (step `w_sc_eff·px_step`), built once per segment before the parfor.

### 3.6 Demodulation, V sign, chroma filter (D:2072-2077, 2371-2601)
`U = c·(lo_re·cos + lo_im·sin)`, `V = c·v_sign·(lo_im·cos − lo_re·sin)`.
`v_sign`: PAL `−pal_vs` where `pal_vs = (m even) ? pal_even_vsign : −pal_even_vsign`;
NTSC `fmcvbs_ntsc_vflip ? +1 : −1`, **default +1** (SMPTE 170M: burst on −U, V leads U by 90°). History: djAI and a
real Mobula8 clip showed −1 turns warm whites green and blue purple; TEST15's encoder had V on +sin (wrong) and was
fixed (V terms negated, T:1186-1189). Keep the knob.
Chroma LPF: QUALITY 5-tap Gaussian `[1,3,4,3,1]/12`; RAW_CLR 7-tap box. PAL delay line: U/V averaged with the previous
rendered line of the slice (`pal_pv` resets on skipped/unrendered lines).

### 3.7 YUV → output
- QUALITY: write 8-bit planes `s_pp_y/u/v` (16 px padding): `Y = 255·y`, `U = 128 + 290.70·u·sat`,
  `V = 128 + 206.00·v·sat`, `sat = min(clamp((1.04−y)/0.12), clamp(y/0.04))` (high-luma white desaturation + shadow
  desat; pure yellow Y=0.886 keeps full chroma). Then post-processor (3.8) packs ARGB.
- RAW_CLR: direct `R = Y + 290.70·V`, `G = Y − 100.725·U − 148.155·V`, `B = Y + 518.16·U` (Y in 0..255) to fb.
- Mono rows (colour off): QUALITY writes Y plane with U=V=128; others grey ARGB.
- fb: `uint32_t fb[640·288]`, ARGB8888 (0xffRRGGBB), row stride 640, `out_h` rows used (240/288). One field.

### 3.8 QUALITY post-processor (`tbc_quality_postprocess_band` D:3685-3726; two parfor passes)
Pass 1 (`tbc_pp_chaos_slice`): clamp ±1 px borders; per row count "confetti" pixels (every 2 px from x=6):
`|ΔU|+|ΔV|` vs x−6 > 26 and vs row ±2 > 18. Pass 2 (`tbc_pp_yuv_slice`), per pixel:
- row chaos (count >= 56): chroma = median of nearest clean rows (< 44) within ±4, else previous-field TNR chroma at
  half saturation (`(prev+128)/2`, fix: avoids a pure grey stripe), else 128;
- Y: impulse median if outside [min−thr, max+thr] of (up, left, down, up-left) (thr 26; 14 in chaos rows), 5-tap
  cross smooth (centre 4/8, neighbours used only if |Δ| < 20), edge unsharp `(yf − mean4)/4` (non-chaos), `−3`, `·(1+1/32)`;
- U/V (non-chaos): vertical spike median if both |Δup| and |Δdown| > 20, then joint-bilateral 5-tap (luma Δ < 20
  and chroma Δ < 26);
- TNR (`use_tnr` = same owner, `frames_completed > 0`, `s_prev_valid_h == active_h`): Y 3:1 with previous if |Δ| < 9;
  U/V 1:1 if |ΔY| < 11 and |ΔU/V| < 12 (non-chaos); state saved in `s_prev_y/u/v` (valid after a pass reaching the
  last row);
- final white desat `s = clamp((253−Y)·4, 0, 64)/64` on U/V, Q7 YUV→RGB: `R = Y + 181·V/128`,
  `G = Y − (44·U + 92·V)/128`, `B = Y + 228·U/128`.
Strip bands: process `[pp_y0, pp_y1)` = own rows (strip 0 stops at strip_y1; TNR one pass per row), using
`[pp_lo, pp_hi)` rows (incl. 2 overlap rows each side) as vertical context.

### 3.9 Video modes
| Mode | fs | colour | luma filter | resample | comb | chroma LPF | post | blit |
|---|---|---|---|---|---|---|---|---|
| QUALITY (0) | 15.36 / 10.24 | yes | despike2 + adaptive 5-tap | linear (15.36) / Lanczos (10.24) | 1D + 2D | Gauss5 | yes (TNR) | bilinear |
| FAST_BW (1) | 7.68 | no (`enable_color=0`, no burst) | despike + [1,6,1]/8 | Q16 linear | - | - | no | bilinear |
| RAW_CLR (2) | 15.36 / 10.24 | yes | despike + 1-pole IIR | same as QUALITY | 1D only | box7 | no | nearest (`FM_NATIVE_NEAREST`) |

---------------------------------------------------------------------------------------------------

## 4. Field assembly

### 4.1 row_ok (D:5186-5240)
Strip 0 clears `row_ok[]`; for the strip's rows `[m0, m1)` (m1 clipped at a tail break): rendered rows → 1;
gaps <= 3 rows not spanning the whole range → 1 (median-filled); larger gaps → 0.
Black-row guard (HaloG3N): if conceal history valid and same height, a row is "misplaced blanking" when the current
row mean G < 10, max < 40 (156 samples) and the last shown row mean > 48, and `s_cc_age[r] < 3`; runs >= 3 such rows
are set to 0 and counted in `cc_black`, but only if <= half of the strip's ok rows are black (a mostly black strip is
a real scene change). `field_end` clears row_ok (so a field whose strip 0 never ran starts clean).
The full-field path does not maintain row_ok (it is closed with `field_end(presented)` directly).

### 4.2 Concealment (`fm_cvbs_conceal_field` D:5350-5490)
- No bad rows → `s_cc_age = 0`, return 0. No valid history (`s_cc_owner==d && s_cc_valid && s_cc_h==h`) → count only.
- Source: last shown field `s_cc_prev`; on interlaced WEAVE/ADAPTIVE the same-parity history field 2 back
  (`s_deint_fb[(head+2)%3]`) if valid (no half-line-shifted rows into the deinterlacer).
- Motion search only if >= 24 ok rows: per-row G sums (every 4th px, x 8..631); vertical shift `dy2` in half rows
  −32..32 (prev row interpolated for odd k2), mean SAD over ok rows (>= 16); accept best only if <= 85 % of the median
  SAD. Horizontal `dx` −32..32 from column sums over every 2nd ok row (>= 8 rows), x 40..599; accept if <= 85 % of
  median and <= 97 % of dx=0.
- Fill each bad row from `prev` at `k2 = 2y − dy2` (avg of two rows if odd), shifted by dx (edge clamped), then blend
  toward the nearest ok neighbour row: `dst = avg(dst, avg(dst, nb))` (3/4 own + 1/4 neighbour).
- `s_cc_age[y]++` per concealed row; `cc_dx`, `cc_dy2`, `cc_fields++`, `cc_rows += n`. Static scratch arrays (not reentrant).

### 4.3 Deinterlace history (D:139-236)
3-slot ring `s_deint_fb[3]` (+h, parity, valid, head, owner, `s_deint_saved_fnum`). Only for WEAVE/ADAPTIVE.
- `deint_snapshot_before_write` (strip 0 / full field, before fb is overwritten): skip if `frames_completed == 0`,
  or this `frames_completed` already saved; push fb.
- `deint_snapshot_field_end` (`field_end(presented=1)`): always push the field as shown; sets saved_fnum so the next
  strip 0 does not push the same field again. `notify_skipped_strip0` = the strip-0 snapshot for a lost strip 0.
- Reset: init, set_standard, set_video_mode, set_deinterlace across the WEAVE boundary, notify_discontinuity.
Selection (`blit_ctx_history` D:6097-6119): prev = head (must be opposite parity), prev2 = head+2 (same parity,
only if prev valid), prev3 = head+1 (opposite, only if prev2 valid); heights must match.

### 4.4 Deinterlacers (native rows D:6180-6226; 640x360 D:5975-6094)
`interlaced = interlaced_score >= 2`; `cur_p = interlaced ? field_parity : 0`. Full-frame iff ELA or ADAPTIVE, or
interlaced WEAVE with prev available; otherwise single-field output.
Frame row fy: `(fy & 1) == cur_p` → current field row fy/2; else WEAVE → prev row; else missing row between
`up`/`dn` (cur_p 0: up = fy/2, dn = up+1; cur_p 1: dn = fy/2, up = dn−1; edges clamped):
- ELA (`deint_ela_row` D:5669-5787): luma `(G + (R+B)/2)/2`; diffs for directions 0, L (up x−1/down x+1), R;
  smoothed [1,2,1]/4; choose diagonal if `cost + 10 < c0`, `< 48` and best of the two; output avg of the pair;
  x=0 and 639 plain average; identical rows → copy.
- ADAPTIVE (`deint_adaptive_row` D:5796-5973): motion = max over R,G,B (R/B halved) of |cur−prev2| for up/dn and
  |prev−prev3| at the missing row (with prev3), or YADIF-style "prev outside [up,dn]" + prev2 diffs (startup);
  `t_lo` 14 (prev3) / 16; whole row static (max <= t_lo) → copy prev; else ELA row blended with prev by
  `a = clamp(m_dilated − t_lo, 0, 16)/16` (3-px max dilation). Causal (past fields only, 0 latency).
- BOB (640x360 path only): bilinear vertical scale of the field (`sy = y·(h−1)/359` Q8; nearest in RAW_CLR) —
  **no parity offset** (known issue K4).
640x360: full-frame rows mapped `fy = y·(2h−1)/359` Q8 with bilinear blend between two frame rows (missing rows
cached). 4:3: 480 px centred, 80 px black bars, 4→3 horizontal taps at q8 weights 43/128/213 (fix D:5569-5570:
dropping every 4th column gave uneven steps/aliasing). 16:9: full 640.

### 4.5 Native rows (SHM3, HaloG3N)
`native_geometry`: full-frame → rows = 2h (640x480 / 640x576), fmt 0; single field → rows = h, fmt FIELD |
(PARITY if interlaced && parity 1); `NEAREST` in RAW_CLR. `frame_h = 2h` always.
`native_rows_ready(done)`: full-frame `2·done − 1` (a missing row needs the field row below), field `done`.
`render_native_rows(r0, r1)` renders any sub-range; staged + one-shot must be byte-identical (TEST22).

### 4.6 sdr-view consumption
`mods/mods/sdr-view/sdr_view.c:1220-1320, 1365-1380, 1480-1500`: reads the active SHM3 slot; FIELD flag → treat as a
field of a 2h frame, PARITY → odd lines, NEAREST → nearest scaling; 4:3 scaled to 1440 px centred or NATIVE 2X
(NTSC 1280x960) when `g_scale_native`; 640x16 overlay band from the daemon. No decoder struct is shared.

---------------------------------------------------------------------------------------------------

## 5. Threading and global state

`parfor(total_rows, fn, ctx)` contract (H:48-49, daemon S:2835-2913): `fn(y0, y1, slice_id, ctx)` over a partition of
`[0,total)`; daemon: < 24 rows inline on caller; >= 45 rows → 3 parts (caller id 0 takes first third, helpers
id 1/2), else 2 parts. Helpers are RT FIFO threads spinning ~100 µs while `g_par_hot` (set around decode calls).
`slice_id & 3` indexes per-slice workspaces → max 4 slices.
Parallelised: line analysis (n_lines >= 36), line render (span >= 24), post-process chaos pass then YUV pass
(two parfors; pass 2 reads chaos of rows ±4 from other slices), native rows (span >= 48), 640x360 blit (span >= 24).
Everything else (histograms, edge detection, segmenting, OLS, V-sync, burst lock, concealment, history snapshots)
runs on the caller thread.
Per-slice/shared data: `s_tbc_ws[4]` (line buffers, comb rows, PAL delay U/V); `s_pp_y/u/v`, `s_pp_chaos`,
`s_prev_y/u/v` written per row (disjoint across slices); `s_lo_cos/sin` read-only during parfor; `slice_clr[4]`.
File-scope singletons (all assume ONE decoder instance per process, guarded only by owner pointers):
`s_prev_owner/s_prev_valid_h` (TNR), `s_deint_*` (history ring), `s_cc_*` incl. `s_cc_age` (conceal),
`s_last_post_lo` (read by the daemon right after the strip call), `s_sinc8/12 + ready` (lazy init, not thread-safe
but first call is on the decode thread), concealment static scratch, `fmcvbs_ntsc_vflip`.
`fm_cvbs_demod_t` is ~765 KB (fb alone 737,280 B) — daemon uses a static `g_demod`. Decode, conceal, field_end and native
render are all called from the single demod worker thread; DVR blit reads fb from the same thread.

---------------------------------------------------------------------------------------------------

## 6. Invariants from past bugs (keep these)

| # | Where | Invariant / reason |
|---|---|---|
| 1 | D:1561-1579 | Segment split at the exact first post-pause edge, judged mod 0.5 L: never swallow a post-pause V-sync into the pre-pause segment. |
| 2 | D:1544-1559 | Equalising (0.5 H) and broad-pulse half-line edges must not split segments. |
| 3 | D:1899-1906 | 10.24M raises despike gates (80/130) so saturated PAL chroma (156°/sample) is not "despiked". |
| 4 | D:1924-1925 | 2-sample click guard requires |l2−r2| < 36 so vivid chroma is untouched. |
| 5 | D:1946-1950 | 10.24M luma LPF is identity on clean video (keeps 4.43 MHz); only snow blends to [1,6,1]/8. |
| 6 | D:2093-2098 | 2D comb only if the comb partner line's edge is exactly comb_d·L away (±0.55 samples). |
| 7 | D:1869-1874 | Slices start 2 lines early (warm-up) so comb/PAL delay are seamless across slices and strips. |
| 8 | D:2801-2806, 2889-2896 | Hole lines + 2 before + 1 after never lock/render; rows go to concealment. |
| 9 | D:2922 | A known hole is not a pause cliff (tail break ignores hole lines). |
| 10 | D:2929-2933 | Trim 1 line before a tail break: never draw a scanline cut mid-line by a pause. |
| 11 | D:2964-2970 | Weak strips anchor sync_h/blank to the EMA (no brightness pumping in snow). |
| 12 | D:3037-3067 | Burst outlier rejection (> 60° off parity mean): one RF blip must not grey a whole strip (TEST23). |
| 13 | D:3096-3135 | Colour killer has peak-hold EMA + on/off hysteresis across strips/fields (no strip-by-strip colour flicker). |
| 14 | D:3155-3170 | Flywheel lines that look like VBI/broad pulses are never rendered as active rows. |
| 15 | D:3177-3179 | Lines before a segment's own V-sync are dropped when the row recurs after it (0.5-line offset). |
| 16 | D:3423-3439 + 3505 | Confetti rows borrow chroma only within ±4 rows; else prev chroma at half saturation, not grey. |
| 17 | D:3736-3739 | Full-field errors are 21..27 so the TBC perf line never shows a stale strip error. |
| 18 | D:3959-3982 | Segment bounds never straddle a pause; stop before the last pre-pause line's active video (no rainbow seam). |
| 19 | D:3963-3972 | After a > 3-line gap, a segment may look back 8.5 L for a post-pause V-sync. |
| 20 | D:4007-4012 | V-sync duty threshold p2+0.14·span (0-IRE black never fools V-sync). |
| 21 | D:4059, 4618, 4888 | vs_nom_cent PAL 1.80/1.20/1.50, NTSC 5.00/4.50/4.50: row 0 = line 23/336 (old values cropped/showed blanking). |
| 22 | D:4115-4122 | Once locked, never use dark-VBI for the vertical origin (bottom-OSD roll). Return 0 instead. |
| 23 | D:4182-4204 | Multi-segment field covering < 50 % of rows: fail before touching fb (half-stale tears). |
| 24 | D:4319-4334 | Export lock from the segment nearest the live edge; `tbc_last_seg_lo = −1` if an unlocked pause follows it. |
| 25 | D:4397-4399 | Pause tracker edge width >= 3.1 µs: rejects 2.35 µs equalising pulses. |
| 26 | D:4629-4640 | "No pause" rejection window is 1.2 µs, not 24 samples (17-24 sample camera restart steps fell in a dead zone: 12 fps). |
| 27 | D:4672-4677 | Unmatched post-step H grid → keep vertical, adopt H phase (return 5→2) instead of err 7 (lost 2-3 fields + torn frame). |
| 28 | D:4722-4729 | Strip histogram skips hole ±4 samples; levels anchored to frame_blank/sync_h (all-black strips keep lock). |
| 29 | D:4743-4746 | Strip click-rate rise limited to +0.06 (one blip ≠ colour kill). |
| 30 | D:4801-4807, 4856-4857 | Hole over V-sync → decode strip 0 on the predicted origin (djAI); parity advances by itself. |
| 31 | D:4862, 4899, 5004, 5063, 5069, 5277 | No pause tracking when a hole is present (timeline is intact; tracking would jump time). |
| 32 | D:4872-4884 | Missing V-sync: blind V flywheel only on noisy signal; clean signal → err 3 (no shifted VBI bars). |
| 33 | D:4894-4907 | V-sync must be within ±4 lines of prediction. |
| 34 | D:4927-4931 | Strip 0 in a hole fails (err 9) BEFORE parity/history are touched. |
| 35 | D:4970-5013 | Broad pulses inside strips 1..3 → pause track or err 8 (never a black VBI bar mid-picture). |
| 36 | D:5055-5110 | < 68 % locked → zero px modified; pause cliff / diag error never falls into weak flywheel (no black bars in strip 2). |
| 37 | D:5096-5107 | diag 999 (VBI cut at strip end) → err 6 (coast); hole → err 9; phase mismatch → 7. |
| 38 | D:5112-5117 | Tail break limits post-process and row_ok to clean rows. |
| 39 | D:5186-5239 | Black-row guard (HaloG3N): >= 3 black rows where last field was bright → conceal, unless > half the strip is black; age < 3 so it cannot persist. |
| 40 | D:5242-5259 | Weak-flywheel strips never update L / V origin / levels. |
| 41 | D:206-236, 5306-5310 | Parity advances exactly once per field (strip 0 or field_finish); skipped strip 0 only snapshots (TEST25 F02). |
| 42 | D:214-216 | Field-end snapshot = field as shown; saved_fnum prevents a duplicate strip-0 snapshot. |
| 43 | D:5368-5377 | Concealment on interlaced WEAVE/ADAPTIVE uses same-parity history (no half-line rows into deinterlace). |
| 44 | D:2074-2077 | NTSC V sign default +1 (real cameras); knob kept. |
| 45 | D:5569-5585 | 4:3 640→480 uses 3-tap fractional weights, not column dropping. |
| 46 | D:5808-5813 | ADAPTIVE motion weights R/B at 0.5 (static chroma noise must not toggle weave/ELA). |
| 47 | D:2422-2423 + 3571-3573 | High-luma desaturation keeps pure yellow (Y 226) full colour; whites lose green/cyan halo (TEST15). |
| 48 | S:3250-3268 | Pause result within 12 L of prediction = re-anchor and retry the same strip (else every 2nd field lost). |
| 49 | S:3538-3561 | TBC window aligned to the newest complete field (latest-bytes window tore frames on every resync). |
| 50 | S:3619-3652 | Enter SYNC4 at strip 0 of the next complete post-pause field; seg_floor >= last segment start (never reach back across a pause). |
| 51 | S:3311-3346 | Coast on err 6 (<2 strips) or err 9 (< num_strips); all other strip errors → full-field re-lock. |
| 52 | S:3363-3370 | Gap fill byte = current blank level, clamped to [-127,126] (never a marker byte). |
| 53 | S:3021-3045 | Present any field with >= 24 decoded rows, conceal the rest (never reset deint history on gaps when conceal is on). |

---------------------------------------------------------------------------------------------------

## 7. Host tests (T, built and run by `sdr/build.sh:71-74`: `gcc -O3 fm_cvbs_demod.c test_fm_cvbs.c -lm`)

Requires `fm_s8_ap.h` (`odji_fm_s8_phase`, AP FM-S8 phase LUT) and `atan2_6x6_itcm.h`. All tests run from `main`
(T:360); failure count → exit 1. Optional argv[1] writes a 4-panel PPM; env `ODJI_DUMP_IQ16` dumps TEST1 IQ.

Signal generators:
- `make_ref_image` (T:94-142): 640x240 SMPTE bars (y<148), grey ramp, HUD band with checkerboard, crosshair, OSD text
  (`draw_osd_text`/`glyph_row` 5x7 font).
- `synthesize_ntsc_fm_iq(ref, fs, n_fields, snr_db, lo_off_hz, dev_hz, fading, &n)` (T:144-238): NTSC only,
  262-line non-interlaced fields, broad pulses lines 0-2, equalising 3-5, H-sync 4.7 µs, SMPTE burst `−cos`,
  active 9.6..62 µs from ref image (Y + U·cos − V·sin, the SMPTE-correct sign that TEST15 was later fixed to), FM to int16 IQ with
  LO offset, ±35 % 190 Hz fading, AWGN. `iq_to_fm_s8` (AP phase bytes), `iq16_to_i8`.
- 3:2 10.24 MSPS route emulation (TEST20/23/25, T:2081, 2677-2687, 2824-2834): from 15.36 IQ take z0 and
  avg(z1,z2) → `odji_fm_s8_phase` → two bytes per 3 input samples.
- Inline int8 baseband synthesizers (direct CVBS, `int8 = (IRE−20)·1.15`): interlaced NTSC with continuous H and
  262/263 alternating fields + 2.35 µs equalising pulses (TEST11, T:680-712); 525i/625i/240p with true half-line
  timing (TEST18, T:1612-1660); NTSC colour scenes with overbright white + green cross-colour and vivid red (TEST15,
  V fixed to −sin); degraded field with 50 % H-syncs removed, ±120 clicks (6.25 %), dead white noise (TEST16);
  PAL bars with ±135° swinging burst at 10.24 M (TEST20b T:2210-2250); dual-antenna MRC M7 emulation with DC
  offsets, 137° phase, −20 dB multipath nulls, 0 dB fringe, hot VTX ±4.5 MHz (TEST17, TEST21 CP vs AP).
- Discontinuity tools: cut 92160 samples (6.000 ms @15.36) out of the buffer (TEST9, 12, 13 with ±16/−18 sample
  jitter), 10 ms on / 6 ms off (TEST14), ring wrap 10.667 ms cut (TEST19), blank-filled holes with `hole_s/hole_e`
  (TEST26), lost strips / copied VBI lines into active rows (TEST25), synthetic moving texture `t24_field` (TEST24).

| Test | T: lines | API | Checks / pass criteria |
|---|---|---|---|
| 1 | 372-404 | init, process_i16 (15.36, legacy) | 25 dB, LO+180 kHz, fading: fields>=2, hsync>=600, vsync>=2, color, PSNR>=22 |
| 2 | 406-424 | process_i16 | 10 dB snow: hsync>=550, PSNR>=14 |
| 3 | 426-447 | process_i16 @7.68 mono | PSNR>=20 |
| 4 | 449-476 | process_phase_i8 (AP FM-S8) | PSNR>=18, vsync>=1 |
| 5 | 478-500 | process_i8 @7.68 int8 IQ | PSNR>=18 |
| 6 | 502-527 | process_phase_i8 whole vs 4 KiB chunks | identical fb / field count |
| 7 | 529-552 | decode_field_tbc_i8 QUALITY 15.36 | ok, has_vsync, color, PSNR>=22 |
| 8 | 553-600 | decode_slice_tbc_i8 (2 strips), blit/band blits | color, same dy as full, PSNR>=22, vs full >=32 dB, band blits == full blit (4:3 & 16:9) |
| 9 | 600-623 | slice with 6 ms cut; full TBC recovery | strip returns 2, |V err|<=5 samples, full TBC recovers PSNR>=20 |
| 10 | 624-669 | decode_strip_tbc_i8 ×4 + band blits | frames_completed +1, color, PSNR, == full TBC, blit equality |
| 11 | 670-745 | interlaced NTSC, 16 strips | 16/16 strips ok with 262/263 stepping (continuous H) |
| 12 | 746-807 | 6-strip with 6 ms pause | init, >=1 pause tracked, >=12 ok, 0 fail |
| 13 | 809-878 | 4-strip, two jittered pauses (+16/−18 samples) | >=2 tracked, >=8 ok, 0 fail |
| 26 | 880-948 | strip loop with blank-filled holes + hole_s/e | 0 bad (no pause tracking), >=1 err-9 coast, ok+coast>=16, strip 0 decoded on prediction with hole over V-sync, 0 row_ok rows inside the hole |
| 14 | 951-1155 | TBC + STRIP4 on 10 ms/6 ms pauses, sentinel fb | >=10 TBC ok, >=10 strip ok, zero vertically rolled rows (±22 luma vs ramp) |
| 15 | 1157-1227 | full TBC QUALITY | color, white green-excess <= 8, red excess >= 80 (high-luma desat; also validates NTSC V sign) |
| 16 | 1229-1320 | strips on degraded field / dead noise | 4/4 snow strips ok, colour killed, 0/4 on pure noise |
| 17 | 1324-1600 | full TBC on M7 MRC outputs (15.36 + 7.68 FAST_BW) | MRC beats single-ant, hsync/colour/click thresholds |
| 18 | 1605-1855 | ADAPTIVE deint, blits 16:9/4:3 band vs full | parity alternation NTSC/PAL with isc>=4, 240p stays progressive, WEAVE/ADAPTIVE detail >=40, BOB <=2, ELA diag MSE < 0.9×BOB, ADAPTIVE/ELA comb <=2, band == full |
| 19 | 1857-2062 | strip 2 pause into VBI, ring wrap, Anchor A, notify_discontinuity | no black bar (minY>=150), strip 3 tracks (=2, err<=5), ring wrap NTSC/PAL tracked err<=5, Anchor-A F0/F1 err<=0.15 L, discontinuity resets parity, guards |
| 20 | 2067-2328 | 10.24 M NTSC + PAL colour | NTSC ok/colour/PSNR>=21/white gex<=6/16 strips/ring wrap; PAL std, colour, bar hues |
| 21 | 2330-2590 | CP 15.36 vs AP 10.24 DSP chains | CP lower noise SD (clean, hot VTX <0.65×, multipath <0.75×), fringe lines >=200 |
| 22 | 2601-2662 | native_geometry/rows_ready/render_native_rows | 32 cases (std×mode×parity×il): staged rendering == one-shot |
| 23 | 2668-2762 | strips @10.24 with 10/20/40-line RF blips | grey rows of the blip strip <=5/25/75 % |
| 24 | 2764-2813 | field_end + conceal_field on synthetic fields | 120 rows concealed, dx=3, dy2=1/3 by parity, PSNR>=30, gain>=6 dB, no black rows |
| 25 | 2816-2930 | full strip loop (rows_ok/field_finish/conceal/field_end/notify_skipped_strip0) | 10/10 presented, no black rows, black-row guard caught >=6, >=4 concealed, no parity flip on progressive; F02: skipped strip 0 flips parity once |

Coverage gaps: no PAL interlaced strip-loop test with holes; no scene-cut concealment test; BOB 640x360 parity offset
untested; nothing tests `tbc_last_err` 2/5 or full-field err 27 fb side effect.

---------------------------------------------------------------------------------------------------

## 8. Dead / legacy code (not reached by the live G3 streaming path)

| Code | D: lines | Reached from |
|---|---|---|
| `decode_scanline` (per-line PLL renderer, legacy colour killer, 7-tap box chroma, MF H-sync) | 374-918 | process_* only |
| `find_mf_hsync_in_window`, `process_baseband_sample` (sample-by-sample sync separator, flywheel PLL, V-sync integrator) | 919-1198 | process_* only |
| `fm_cvbs_process_i16` (IQ discriminator, DC removal, envelope click blanker) | 1199-1245 | S:1859 `process_iq_frame` (CLI `mode_scan_once` one-shot snapshot), `analog_offline.c:89`, T1-3 |
| `fm_cvbs_begin_disjoint_field`, `fm_cvbs_find_vsync_end_iq8`, `fm_cvbs_process_i8` | 1247-1302, 1431-1488 | S:1668-1684 `process_raw_iq_field_i8` (CLI `mode_analog_test`, CMD_IQ_STREAM_I8), `analog_offline.c:92`, T5 |
| `fm_cvbs_process_bb_i8`, `fm_cvbs_process_phase_i8` (alias) | 1303-1430, 6288-6291 | `analog_offline.c:94`, T4, T6 |
| `fm_cvbs_decode_slice_tbc_i8` (2-strip wrapper) | 5492-5496 | T7-9 only |
| `fm_cvbs_blit_640x360` | 6282-6285 | no caller |
| `num_strips` 2 and 6 in `decode_strip` | 4702 | tests only (daemon uses 4) |
| `tbc_sample_despiked` IIR path | 1495-1508, 2030-2038 | live only in RAW_CLR mode |
| `CVBS_PROF` profiler | 15-30 | host bench builds |
| Struct fields used only by legacy: `prev_i/q, dc_i/q, avg_mag2, bb_s0/s1, bb_win_init, lpf_y, lpf_alpha` (also RAW_CLR), `sync_lpf*, sync_int, sync_level, white_level, level_init, sync_thr_locked, smoothed_*, meas_line_votes, line_pos, in_sync, sync_run, hsync_locked, hsync_consec, missed_hsync, vsync_armed, vsync_cooldown, cur_line, lines_last_field, sample_idx, line_start_idx, chroma_pll_*, chroma_inst_amp, chroma_fsc_dphi, chroma_active, burst_*_acc, std_burst_votes, pal_v_sign, pal_prev_*` (`pal_prev_valid` still zeroed by TBC), `line_buf, sync_buf, line_len, hsync_mf_recovered` | H:56-140 | legacy; `nom/meas_line_samples` only mirrored by TBC |
Daemon-side: the non-streaming `CMD_IQ_FIELD_FM` one-shot path (S:4879-4900, after a stream USB error) still uses
`decode_field_tbc_i8` (min h_gain 45) — keep supporting a standalone full-field decode.
The DVR and no-SHM fallback still use `fm_cvbs_blit_640x360_aspect`.

---------------------------------------------------------------------------------------------------

## 9. Known open issues (from `research_notes/Analog FPV RF and code review/`; do NOT carry over blindly)

- K1 `video_span = 2.5·sync_h` for both standards (D:2971); PAL is 700/300 = 2.333 → PAL white ≈ 238, chroma scaled the same.
- K2 PAL burst window 5.3-7.8 µs (PAL burst 5.6 µs + 2.25 µs) (D:2863-2864).
- K3 15.36 M colour path resamples with 2-tap linear before comb/demod (D:2183-2199) — ripple/softness.
- K4 BOB 640x360 path has no parity offset (D:6077-6093): half-line bounce in DVR/canvas (sdr-view native path is fine).
- K5 Concealment has no scene-cut test; black-row guard can delay a real bright→black cut by >= 1 field (D:5207-5238).
- K6 Full-field err 27 returns 0 after fb was partially overwritten (D:4242).
- K7 Strip decoder early rejects (D:4701-4704) leave `tbc_last_err` stale.
- K8 NTSC parity from one line's half-line duty, no fallback (D:1670-1699).
- K9 First row after a gap decoded 1D-only (no "prime_only" comb priming like djAI).
- K10 A field closed unpresented after its last strip still gets pushed to deint history by the next strip 0
  (`deint_snapshot_before_write` keyed on frames_completed).
