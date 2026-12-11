#!/usr/bin/env python3
"""Glass-to-glass latency from a phone slow-mo clip of the PC test screen + goggle eyepiece.

PC reference: header border colour (green = state A / WHITE, magenta = state B / BLACK), read from the
top of the frame. Goggles: the eyepiece region, either its brightness (full-screen flash test) or its
first principal component (bars test, where the bars swap but the overall brightness doesn't).

  python3 tools/video_latency.py out.html full:~/Downloads/a.mp4 bars:~/Downloads/b.mp4

Region knobs are in 270x480 (portrait, downscaled) pixels and fit the 2026-12-11 recordings; re-aim
them if the phone is held differently (--lens x0,x1,y0,y1  --pc-rows N).
"""
import argparse, json, os, subprocess, sys
from fractions import Fraction
import numpy as np

W, H = 270, 480

def decode(path):
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-i', path, '-vf', f'scale={W}:{H}', '-pix_fmt', 'rgb24',
                          '-f', 'rawvideo', '-fps_mode', 'passthrough', '-'], capture_output=True, check=True).stdout
    v = np.frombuffer(raw, np.uint8).reshape(-1, H, W, 3)
    pts = subprocess.run(['ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_entries', 'frame=pts_time',
                          '-of', 'csv=p=0', path], capture_output=True, text=True, check=True).stdout
    t = np.array([float(l.strip(',')) for l in pts.split()])
    # slow-motion clips play back slower than they were shot (Samsung: com.android.capture.fps=240 in a 30 fps
    # stream): scale the timestamps back to real time
    tags = subprocess.run(['ffprobe', '-v', 'error', '-show_entries', 'format_tags=com.android.capture.fps:stream=r_frame_rate',
                           '-select_streams', 'v:0', '-of', 'default=nw=1:nk=1', path], capture_output=True, text=True).stdout.split()
    play = float(Fraction(next((x for x in tags if '/' in x), '0')))   # r_frame_rate, e.g. "30/1"
    cap = next((float(x) for x in tags if '/' not in x), 0.0)
    if cap > play > 0:
        print(f"slow motion: shot at {cap:.0f} fps, plays at {play:.0f} fps -> timestamps x{play / cap:.4f}", file=sys.stderr)
        t = t * (play / cap)
    return v, t[:len(v)]

def norm(s, w=40):
    # rolling 3/97 percentile over +-w frames (~0.33 s at 120 fps, several switches): camera auto-exposure drifts a lot
    from numpy.lib.stride_tricks import sliding_window_view as sw
    win = sw(np.pad(s, w, mode='edge'), 2 * w + 1)
    lo, hi = np.percentile(win, 3, axis=1), np.percentile(win, 97, axis=1)
    return (s - lo) / np.maximum(hi - lo, 1e-9)

def edges(s, t, lo=0.3, hi=0.7):
    """Hysteresis state changes -> [(time of 0.5 crossing, new state)]."""
    st, out = None, []
    for i, x in enumerate(s):
        new = 1 if x > hi else 0 if x < lo else st
        if st is not None and new != st:
            j = i
            while j > 0 and (s[j - 1] > 0.5) == (new == 1): j -= 1
            a, b = s[j - 1], s[j]
            out.append((t[j - 1] + ((0.5 - a) / (b - a) if b != a else 0) * (t[j] - t[j - 1]), new))
        st = new
    return out

def crossing(s, t, tc, new, f, reach=15):
    """Time the old->new swing passes fraction f, searched outward from tc; nan if not within reach frames."""
    y = s if new == 1 else 1 - s
    j = int(np.searchsorted(t, tc)); k = min(j, len(y) - 1)
    lo, hi = max(j - reach, 1), min(j + reach, len(y) - 1)
    if y[k] >= f:
        while k > lo and y[k - 1] >= f: k -= 1
    else:
        while k < hi and y[k] < f: k += 1
    if k in (lo, hi): return np.nan
    a, b = y[k - 1], y[k]
    return t[k - 1] + ((f - a) / (b - a) if b != a else 0) * (t[k] - t[k - 1])

def measure(path, mode, lens_box, pc_rows, pc_box=None):
    v, t = decode(os.path.expanduser(path))
    if pc_box: px0, px1, py0, py1 = pc_box; top = v[:, py0:py1, px0:px1].astype(np.float32)
    else: top = v[:, :pc_rows].astype(np.float32)
    pc = (top[..., 1] - (top[..., 0] + top[..., 2]) / 2).mean((1, 2))          # green(+) vs magenta(-)
    x0, x1, y0, y1 = lens_box
    roi = v[:, y0:y1, x0:x1].astype(np.float32).mean(3).reshape(len(v), -1)
    if mode == 'full':   # lens moves around inside the box: mean of its brightest 6% follows the lens
        lens = np.sort(roi, 1)[:, -roi.shape[1] * 6 // 100:].mean(1)
    else:                # bars: brightness barely changes, the pattern does -> 1st principal component
        X = roi.astype(np.float64); X -= X.mean(0)
        with np.errstate(all="ignore"):  # macOS Accelerate matmul raises spurious FP warnings
            lens = X @ np.linalg.svd(X, full_matrices=False)[2][0]
    w = int(round(0.33 / np.median(np.diff(t))))                              # +-0.33 s at any frame rate
    pce, ls = edges(norm(pc, w), t), norm(lens, w)
    le = edges(ls, t)
    print(f"{mode:4} cross-correlation: lag {'%.0f ms, corr %+.2f' % xcorr_lag(pce, ls, t, mode)}"
          f" (PC toggles every {np.median(np.diff([e for e, _ in pce])) * 1e3:.0f} ms)", file=sys.stderr)
    if mode == 'full':
        return pair(pce, le, ls, t, False), len(pce), None
    # bars: which lens pattern is which PC state is unknown (PCA sign is arbitrary): try both, keep the
    # lower one (with a 125 ms toggle the other is ~125 ms later; check it against the full-screen test)
    a, b = pair(pce, le, ls, t, False), pair(pce, le, ls, t, True)
    ma, mb = (stats(r['mid'] for r in x)['med'] for x in (a, b))
    return (a, len(pce), mb) if ma < mb else (b, len(pce), ma)

def xcorr_lag(pce, ls, t, mode):
    """Lag (ms) at which the eyepiece best matches the PC state, and that correlation. Robust when the
    PC toggles faster than the latency (pairing each edge with the next lens edge then picks the wrong
    switch); the random toggle intervals make the peak unique. Bars: the lens sign is unknown, so the
    best |corr| below one toggle period wins (the other sign sits one period later)."""
    st = np.zeros_like(t)
    for te, s in pce: st[t >= te] = s
    ok = (t > pce[0][0] + 0.01) & (t < t[-1] - 0.3)
    a = st[ok] - st[ok].mean()
    lags = np.arange(0.0, 0.3, 0.001)
    r = np.array([np.dot(a, y - y.mean()) / np.sqrt(np.dot(a, a) * np.dot(y - y.mean(), y - y.mean()))
                  for y in (np.interp(t[ok] + L, t, ls) for L in lags)])
    period = np.median(np.diff([e for e, _ in pce]))
    i = int(r.argmax()) if mode == 'full' else int(np.abs(r[:int(period * 1e3)]).argmax())
    return lags[i] * 1e3, float(r[i])

def pair(pce, le, ls, t, flip):
    rows = []
    for tp, sp in pce:
        want = sp ^ 1 if flip else sp
        c = [tl for tl, sl in le if sl == want and 0 < tl - tp < 0.3]
        if c:
            on, mid, done = (crossing(ls, t, c[0], want, f) for f in (0.2, 0.5, 0.8))
            rows.append(dict(t=tp, to=int(sp), onset=(on - tp) * 1e3, mid=(mid - tp) * 1e3, settled=(done - tp) * 1e3))
    return rows

def stats(xs):
    xs = np.array([x for x in xs if x == x])
    return dict(n=len(xs), med=float(np.median(xs)), lo=float(xs.min()), hi=float(xs.max()))

def html(clips):
    A, B = '#2a78d6', '#e0762b'
    pw, ph, ml, mt = 820, 260, 56, 30
    out = []
    for c in clips:
        rows, tmax = c['rows'], max(r['t'] for r in c['rows']) + 0.2
        ymax = 120
        X = lambda s: ml + s / tmax * pw
        Y = lambda ms: mt + ph - ms / ymax * ph
        g = [f'<svg viewBox="0 0 {pw + ml + 20} {ph + mt + 44}" role="img" aria-label="{c["title"]}">']
        for ms in range(0, ymax + 1, 20):
            g.append(f'<line x1="{ml}" x2="{ml + pw}" y1="{Y(ms)}" y2="{Y(ms)}" class="grid"/>'
                     f'<text x="{ml - 8}" y="{Y(ms) + 4}" class="tick" text-anchor="end">{ms}</text>')
        for s in range(0, int(tmax) + 1):
            g.append(f'<text x="{X(s)}" y="{mt + ph + 18}" class="tick" text-anchor="middle">{s}s</text>')
        g.append(f'<text x="{ml + pw / 2}" y="{mt + ph + 38}" class="tick" text-anchor="middle">time in recording</text>'
                 f'<text x="14" y="{mt + ph / 2}" class="tick" transform="rotate(-90 14 {mt + ph / 2})" text-anchor="middle">latency (ms)</text>')
        for to, col in ((1, A), (0, B)):
            m = stats(r['mid'] for r in rows if r['to'] == to)['med']
            g.append(f'<line x1="{ml}" x2="{ml + pw}" y1="{Y(m)}" y2="{Y(m)}" stroke="{col}" stroke-dasharray="4 4" stroke-width="1.5"/>'
                     f'<text x="{ml + pw + 4}" y="{Y(m) + 4}" fill="{col}" class="tick">{m:.0f}</text>')
        for r in rows:
            col = A if r['to'] else B
            lo = r['onset'] if r['onset'] == r['onset'] else r['mid']
            hi = r['settled'] if r['settled'] == r['settled'] else r['mid']
            tip = f"t={r['t']:.2f}s  to {c['names'][r['to']]}: onset {lo:.0f} / 50% {r['mid']:.0f} / settled {hi:.0f} ms"
            g.append(f'<g><title>{tip}</title><line x1="{X(r["t"])}" x2="{X(r["t"])}" y1="{Y(lo)}" y2="{Y(hi)}" stroke="{col}" stroke-width="3" stroke-linecap="round" opacity=".45"/>'
                     f'<circle cx="{X(r["t"])}" cy="{Y(r["mid"])}" r="4" fill="{col}" stroke="var(--bg)" stroke-width="1.5"/></g>')
        g.append('</svg>')
        trs = ''.join(
            f'<tr><td><span class="sw" style="background:{col}"></span>{lab}</td>' +
            ''.join(f'<td>{s["med"]:.0f} <small>({s["lo"]:.0f}–{s["hi"]:.0f})</small></td>' for s in
                    (stats(r[q] for r in sel) for q in ('onset', 'mid', 'settled'))) + f'<td>{len(sel)}</td></tr>'
            for lab, col, sel in ((f'to {c["names"][1]}', A, [r for r in rows if r['to'] == 1]),
                                  (f'to {c["names"][0]}', B, [r for r in rows if r['to'] == 0]),
                                  ('all', 'transparent', rows)))
        out.append(f'<section><h2>{c["title"]}</h2><p class="sub">{c["file"]} · {len(rows)}/{c["npc"]} PC switches matched'
                   + (f' · the bars clip alone can\'t say which lens pattern is which PC state; the other pairing gives a {c["alt"]:.0f} ms median, which the full-screen test rules out' if c['alt'] else '') + '</p>'
                   + ''.join(g) + f'<table><tr><th></th><th>onset (20%)</th><th>50%</th><th>settled (80%)</th><th>n</th></tr>{trs}</table></section>')
    return f'''<!DOCTYPE html><html><head><meta charset="utf-8"><title>Goggle latency: PC switch to goggle display</title><style>
:root{{--bg:#fff;--fg:#1d1d1f;--mut:#6e6e73;--grid:#e5e5ea}}
@media(prefers-color-scheme:dark){{:root{{--bg:#1c1c1e;--fg:#f2f2f7;--mut:#98989f;--grid:#3a3a3c}}}}
body{{background:var(--bg);color:var(--fg);font:14px/1.45 -apple-system,system-ui,sans-serif;max-width:920px;margin:24px auto;padding:0 16px}}
h1{{font-size:20px;margin:0 0 4px}} h2{{font-size:16px;margin:28px 0 2px}} .sub,small,.note{{color:var(--mut)}}
svg{{width:100%;height:auto}} .grid{{stroke:var(--grid)}} .tick{{fill:var(--mut);font-size:11px}}
table{{border-collapse:collapse;margin-top:6px;font-variant-numeric:tabular-nums}} td,th{{padding:3px 12px 3px 0;text-align:left}}
th{{color:var(--mut);font-weight:500}} .sw{{display:inline-block;width:10px;height:10px;border-radius:2px;margin-right:6px}}
</style></head><body><h1>PC screen switch → goggle display latency</h1>
<p class="note">Each mark is one switch on the PC: the dot is when the eyepiece is 50% of the way to the new image, the bar runs from
the first visible change (20%) to settled (80%). Dashed lines are the 50% medians. Timing comes from the phone's frame
timestamps (slow-motion clips scaled back to real time; interpolated between frames). The PC reference is the coloured header border at the top of the screen;
the rest of the PC screen can lag it by up to one PC refresh, and the phone's rolling shutter adds a few ms of skew between the
screen and the eyepiece. The phone clips the white eyepiece (it reads 253/255), so a fade to white crosses the thresholds early and a fade to black late: the true 50% figure lies between the two colours. Lower the phone's exposure to remove that bias.</p>{"".join(out)}</body></html>'''

if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('clips', nargs='+', help='mode:path, mode = full or bars')
    ap.add_argument('--lens', default=None, help='x0,x1,y0,y1 in 270x480 px')
    ap.add_argument('--pc-rows', type=int, default=110)
    ap.add_argument('--pc-box', default=None, help='x0,x1,y0,y1 in 270x480 px: the header border, instead of --pc-rows')
    a = ap.parse_args()
    clips = []
    for spec in a.clips:
        mode, path = spec.split(':', 1)
        box = tuple(map(int, a.lens.split(','))) if a.lens else ((0, 130, 220, 370) if mode == 'full' else (72, 120, 261, 309))
        rows, npc, alt = measure(path, mode, box, a.pc_rows, tuple(map(int, a.pc_box.split(','))) if a.pc_box else None)
        names = ('BLACK', 'WHITE') if mode == 'full' else ('bars B', 'bars A')
        clips.append(dict(rows=rows, npc=npc, alt=alt, names=names, file=os.path.basename(path),
                          title='Full-screen white/black switch' if mode == 'full' else 'Black/white bars swap'))
        for to in (1, 0):
            s = {q: stats(r[q] for r in rows if r['to'] == to) for q in ('onset', 'mid', 'settled')}
            print(f"{mode:4} to {names[to]:6} n={s['mid']['n']:2}  onset {s['onset']['med']:.0f}  50% {s['mid']['med']:.0f}"
                  f"  settled {s['settled']['med']:.0f} ms", file=sys.stderr)
    open(a.out, 'w').write(html(clips))
    json.dump(clips, open(os.path.splitext(a.out)[0] + '.json', 'w'), indent=1)
