/* cvbs_sync.c - stream access, H edges + levels, line grid, V-sync/parity, acquisition. */
#include "cvbs_int.h"
#include "cvbs_math.h"

/* ---------------------------------------------------------------- stream view */

/* the discriminator restarts after a hole: its first samples are garbage (one phase step against a stale sample,
 * seen as 2 outliers of up to +-60 codes on real captures), so a hole reaches a few samples past each edge */
#define HOLE_PAD 8.0

int cvbs_in_hole(const cvbs_view_t *v, double s, double e)
{
    for (int i = 0; i < v->n_holes; i++)
        if ((double)v->holes[i].s - HOLE_PAD < e && (double)v->holes[i].e + HOLE_PAD > s) return 1;
    return 0;
}

static int avail(const cvbs_view_t *v, double s, double e)
{
    return s >= (double)v->floor && e <= (double)v->wr && e - s <= (double)v->mask;
}

/* ---------------------------------------------------------------- statistics */

static float median_f(float *a, int n)     /* selection; reorders a[] */
{
    int k = n / 2, lo = 0, hi = n - 1;
    while (lo < hi) {
        float p = a[(lo + hi) / 2];
        int i = lo, j = hi;
        while (i <= j) {
            while (a[i] < p) i++;
            while (a[j] > p) j--;
            if (i <= j) { float t = a[i]; a[i] = a[j]; a[j] = t; i++; j--; }
        }
        if (k <= j) hi = j; else if (k >= i) lo = i; else break;
    }
    return a[k];
}

/* ---------------------------------------------------------------- line grid */

double cvbs_gt(const cvbs_t *d, int64_t lam) { return d->ga + d->gb * (double)(lam - d->gl); }

void cvbs_grid_add(cvbs_t *d, int64_t lam, double t)
{
    d->eh_lam[d->eh_w] = lam;
    d->eh_t[d->eh_w] = t;
    d->eh_w = (d->eh_w + 1) % EH_N;
    if (d->eh_n < EH_N) d->eh_n++;
}

/* Least-squares line through the recent H edges (last ~200 lines), two passes with outlier rejection.
 * Fewer than 24 points or < 60 lines of spread: offset only (slope kept). */
void cvbs_grid_fit(cvbs_t *d)
{
    if (d->eh_n < 3) return;
    int64_t ln = d->eh_lam[0];
    for (int i = 1; i < d->eh_n; i++) if (d->eh_lam[i] > ln) ln = d->eh_lam[i];
    double c0 = 0.0, c1 = 0.0, lim = 1e9;
    for (int pass = 0; pass < 2; pass++) {
        double sx = 0, sy = 0, sxx = 0, sxy = 0, ss = 0, xmin = 0;
        int n = 0;
        for (int i = 0; i < d->eh_n; i++) {
            double x = (double)(d->eh_lam[i] - ln);
            if (x < -200.0) continue;
            double y = d->eh_t[i] - cvbs_gt(d, d->eh_lam[i]);
            if (pass && m_fabs(y - (c0 + c1 * x)) > lim) continue;
            sx += x; sy += y; sxx += x * x; sxy += x * y; ss += y * y; n++;
            if (x < xmin) xmin = x;
        }
        if (n < 3) return;
        double den = n * sxx - sx * sx;
        if (n >= 24 && xmin < -60.0 && den > 0.0) {
            c1 = (n * sxy - sx * sy) / den;
            c0 = (sy - c1 * sx) / n;
        } else {
            c1 = 0.0;
            c0 = sy / n;
        }
        double var = ss / n - (sy / n) * (sy / n);
        lim = 3.0 * m_sqrtf((float)(var > 0.0 ? var : 0.0)) + 0.6;
        if (lim > 3.0) lim = 3.0;
    }
    double a = cvbs_gt(d, ln) + c0, b = d->gb + c1;
    if (b < d->L_nom * 0.99) b = d->L_nom * 0.99;
    if (b > d->L_nom * 1.01) b = d->L_nom * 1.01;
    d->gl = ln;
    d->ga = a;
    d->gb = b;
}

/* ---------------------------------------------------------------- one H edge */

/* 50 % falling sync edge nearest to `pred` within +-win, with the line's tip and back-porch medians.
 * Returns 1 if found and the levels look like a sync pulse of the tracked height. */
int cvbs_measure(const cvbs_t *d, const cvbs_view_t *v, double pred, double win, double *edge, float *tip, float *blank,
                 float *x)
{
    const double spu = d->spu;
    int64_t s0 = (int64_t)m_floor(pred - win) - 2;
    int n = (int)(2.0 * win + 9.0 * spu) + 6;
    if (n > LRAW) return 0;
    if (s0 < 0 || !avail(v, (double)s0, (double)(s0 + n)) || cvbs_in_hole(v, (double)s0, (double)(s0 + n))) return 0;
    for (int i = 0; i < n; i++) x[i] = cvbs_vget(d, v, (uint64_t)(s0 + i));

    const float thr = d->tip + 0.5f * d->sync_h;
    const double c = pred - (double)s0;
    const int r0 = (int)(1.2 * spu), r1 = (int)(3.4 * spu);
    int lo = (int)(c - win), hi = (int)(c + win) + 1;
    if (lo < 2) lo = 2;
    if (hi > n - (int)(9.0 * spu)) hi = n - (int)(9.0 * spu);
    double best = -1.0, bestd = 1e9;
    float prev = (x[lo - 2] + 2.0f * x[lo - 1] + x[lo]) * 0.25f;
    for (int i = lo; i <= hi; i++) {
        float cur = (x[i - 1] + 2.0f * x[i] + x[i + 1]) * 0.25f;
        if (prev >= thr && cur < thr) {
            double t = (double)(i - 1) + (double)((prev - thr) / (prev - cur));
            double dd = m_fabs(t - c);
            if (dd < bestd) {
                float m = 0.0f;                            /* stays low: a sync pulse, not a dip */
                for (int k = i + r0; k < i + r1; k++) m += x[k];
                if (m / (float)(r1 - r0) < thr) { bestd = dd; best = t; }
            }
        }
        prev = cur;
    }
    if (best < 0.0) return 0;

    float tmp[160];
    int a = (int)(best + 1.0 * spu), b = (int)(best + 3.8 * spu), k = 0;
    for (int i = a; i < b && k < 160; i++) tmp[k++] = x[i];
    *tip = median_f(tmp, k);
    a = (int)(best + 5.0 * spu); b = (int)(best + 8.8 * spu); k = 0;
    for (int i = a; i < b && i < n && k < 160; i++) tmp[k++] = x[i];
    if (k < 8) return 0;
    *blank = median_f(tmp, k);
    *edge = (double)s0 + best;
    float sh = *blank - *tip;
    return sh > 0.55f * d->sync_h && sh < 1.6f * d->sync_h && m_fabsf(*blank - d->blank) < 0.6f * d->sync_h;
}

/* ---------------------------------------------------------------- V-sync */

/* Broad V pulses among half lines j in [jlo, jhi) of the field whose line 0 is lam0 (half line j starts at
 * t(lam0 + floor(j/2)) + (j odd) * L/2). Picks the run of broad_n broad half lines closest to jexp.
 * Returns 1 with the field origin it implies and its parity (see cvbs_std.h). */
int cvbs_vsync(cvbs_t *d, const cvbs_view_t *v, int64_t lam0, int jlo, int jhi, int jexp, int64_t *lam0_new, int *par)
{
    enum { HMAX = 1024 };
    float duty[HMAX];
    const double hl = d->gb * 0.5;
    const float thr = d->tip + 0.5f * d->sync_h;
    int n = jhi - jlo;
    if (n > HMAX) { jlo = jhi - HMAX; n = HMAX; }
    for (int i = 0; i < n; i++) {
        int j = jlo + i;
        int fl = j >= 0 ? j / 2 : -((1 - j) / 2);
        double t0 = cvbs_gt(d, lam0 + fl) + (double)(j - 2 * fl) * hl;
        double a = t0 + 0.1 * hl, b = t0 + 0.9 * hl;
        if (a < 0.0 || !avail(v, a, b) || cvbs_in_hole(v, a, b)) { duty[i] = -1.0f; continue; }
        int low = 0, cnt = 0;
        for (uint64_t s = (uint64_t)a; s < (uint64_t)b; s += 2, cnt++) low += cvbs_vget(d, v, s) < thr;
        duty[i] = (float)low / (float)cnt;
    }
    const int bn = d->std->broad_n;
    int best = -1, bestd = 1 << 30;
    for (int i = 1; i + bn <= n; i++) {
        if (duty[i - 1] < 0.0f || duty[i - 1] >= 0.5f || duty[i] < 0.5f) continue;
        int nb = 0, unk = 0;
        for (int k = 0; k < bn; k++) { unk += duty[i + k] < 0.0f; nb += duty[i + k] >= 0.5f; }
        if (unk || nb < bn - 1) continue;
        int dd = jlo + i - jexp;
        if (dd < 0) dd = -dd;
        if (dd < bestd) { bestd = dd; best = jlo + i; }
    }
    if (bestd == 1 << 30) return 0;
    int p = best & 1;
    *par = p;
    *lam0_new = lam0 + (best + p) / 2 - d->std->vs_line;
    return 1;
}

/* ---------------------------------------------------------------- acquisition */

void cvbs_set_std(cvbs_t *d, const cvbs_std_t *s)
{
    int changed = d->std != s;
    d->std = s;
    d->L_nom = (double)d->cfg.fs / s->fh;
    d->rows = s->active_rows;
    d->st.std = s->id;
    if (changed) cvbs_line_init(d);
}

/* H-sync pulses (falling crossing of thr, low for 3.4..6.4 us) in a[0..n) -> edge positions, ascending */
static int h_edges(const int8_t *a, int n, float thr, double spu, double *e, int emax)
{
    /* smoothed [1 2 1] (x4, integer) below thr for 3.4 .. 6.4 us; edge = the falling crossing, interpolated */
    const int wmin = (int)(3.4 * spu), wmax = (int)(6.4 * spu);
    const float t4 = 4.0f * thr;
    const int T = -(int)m_floor(-(double)t4);        /* ceil: c < 4 thr  <=>  c < T  (c integer) */
    int ne = 0, from = -1;
    int prev = a[0] + 2 * a[1] + a[2];
    for (int i = 2; i < n - 1; i++) {
        int cur = a[i - 1] + 2 * a[i] + a[i + 1];
        if (from < 0) {
            if (cur < T && prev >= T) {
                from = i;
                if (ne < emax) e[ne] = (double)(i - 1) + (double)(((float)prev - t4) / (float)(prev - cur));
            }
        } else if (cur >= T) {
            int w = i - from;
            if (w >= wmin && w <= wmax && ne < emax) ne++;
            from = -1;
        }
        prev = cur;
    }
    return ne;
}

static void line_levels(const int8_t *a, int n, double e, double spu, float *tip, float *blank)
{
    float t[160];
    int i0 = (int)(e + 1.0 * spu), i1 = (int)(e + 3.8 * spu), k = 0;
    for (int i = i0; i < i1 && i < n && k < 160; i++) t[k++] = a[i];
    *tip = k ? median_f(t, k) : 0.0f;
    i0 = (int)(e + 5.0 * spu); i1 = (int)(e + 8.8 * spu); k = 0;
    for (int i = i0; i < i1 && i < n && k < 160; i++) t[k++] = a[i];
    *blank = k ? median_f(t, k) : 0.0f;
}

/* Lock onto the newest ~1.3 fields: levels, standard, line grid of the newest contiguous stretch, newest V-sync.
 * On success the field after that V-sync is the next to build and 1 is returned. */
int cvbs_acquire(cvbs_t *d, const cvbs_view_t *v)
{
    static double e[4096], ea[4096];
    static int64_t el[4096];
    const double spu = d->spu, fpal = 0.02 * (double)d->cfg.fs;
    if ((double)(v->wr - v->floor) < 1.12 * fpal) { DBG("acq: fail at line %d\n", __LINE__); return 0; }
    uint64_t n = (uint64_t)(1.35 * fpal);
    if (n > v->wr - v->floor) n = v->wr - v->floor;
    if (n > ACQ_MAX) n = ACQ_MAX;
    const uint64_t s = v->wr - n;
    /* the newest 10 ms first: with no video there (noise, a dead channel: acquisition runs every 8 ms then),
     * stop before the full-window passes */
    const uint64_t nq = (uint64_t)(0.010 * (double)d->cfg.fs) < n ? (uint64_t)(0.010 * (double)d->cfg.fs) : n;
    for (uint64_t i = n - nq; i < n; i++) {
        int x = (int8_t)v->buf[(s + i) & v->mask];
        d->acq[i] = (int8_t)(d->cfg.invert ? (x == -128 ? 127 : -x) : x);
    }

    /* levels: 1st / 50th percentile (of the newest 10 ms), then refine from the sync pulses found with it */
    uint32_t h[256], cnt = 0;
    m_zero(h, sizeof h);
    for (uint64_t i = n - nq; i < n; i += 3) { h[(uint8_t)(d->acq[i] + 128)]++; cnt++; }
    int p1 = -1000, p50 = -1000;
    for (uint32_t i = 0, acc = 0; i < 256; i++) {
        acc += h[i];
        if (p1 == -1000 && acc > cnt / 100) p1 = (int)i - 128;
        if (acc > cnt / 2) { p50 = (int)i - 128; break; }
    }
    if (p50 - p1 < 6) { DBG("acq: p1 %d p50 %d n %llu\n", p1, p50, (unsigned long long)n); return 0; }
    float thr = (float)p1 + 0.35f * (float)(p50 - p1);
    {   /* line rhythm in the newest 10 ms: >= 15 edge pairs one line apart (either standard) */
        int nqe = h_edges(d->acq + (n - nq), (int)nq, thr, spu, e, 4096), per = 0;
        for (int i = 1; i < nqe; i++) {
            double dd = e[i] - e[i - 1];
            for (int c = 0; c < 2; c++) {
                double Ln = (double)d->cfg.fs / (c ? CVBS_STD_PAL_BG.fh : CVBS_STD_NTSC_M.fh);
                per += m_fabs(dd - Ln) < 0.0025 * Ln;
            }
        }
        if (per < 15) { DBG("acq: no line rhythm (%d)\n", per); return 0; }
    }
    for (uint64_t i = 0; i < n - nq; i++) {
        int x = (int8_t)v->buf[(s + i) & v->mask];
        d->acq[i] = (int8_t)(d->cfg.invert ? (x == -128 ? 127 : -x) : x);
    }
    int ne = h_edges(d->acq, (int)n, thr, spu, e, 4096);
    if (ne < 100) { DBG("acq: fail at line %d\n", __LINE__); return 0; }
    float tips[96], blanks[96];
    int nm = 0;
    for (int i = ne - 1; i >= 0 && nm < 96; i -= 3) { line_levels(d->acq, (int)n, e[i], spu, &tips[nm], &blanks[nm]); nm++; }
    float tip = median_f(tips, nm), blank = median_f(blanks, nm);
    if (blank - tip < 4.0f) { DBG("acq: fail at line %d\n", __LINE__); return 0; }
    thr = 0.5f * (tip + blank);
    ne = h_edges(d->acq, (int)n, thr, spu, e, 4096);
    if (ne < 100) { DBG("acq: fail at line %d\n", __LINE__); return 0; }

    /* standard from the line period */
    const cvbs_std_t *cand[2] = { &CVBS_STD_NTSC_M, &CVBS_STD_PAL_BG };
    const cvbs_std_t *stdp = 0;
    double L0 = 0.0;
    int bestc = 0;
    for (int c = 0; c < 2; c++) {
        if (d->cfg.std && d->cfg.std != cand[c]->id) continue;
        double Ln = (double)d->cfg.fs / cand[c]->fh;
        float dl[512];
        int k = 0;
        for (int i = ne - 1; i > 0 && k < 512; i--) {
            double dd = e[i] - e[i - 1];
            if (m_fabs(dd - Ln) < 0.0025 * Ln) dl[k++] = (float)dd;
        }
        if (k > bestc) { bestc = k; stdp = cand[c]; L0 = k ? median_f(dl, k) : Ln; }
    }
    if (!stdp || bestc < 50) { DBG("acq: fail at line %d\n", __LINE__); return 0; }
    cvbs_set_std(d, stdp);

    /* newest contiguous stretch on one grid: walk back from the newest edge, stop at 8 off-grid in a row */
    int m = 0, off = 0;
    double a = e[ne - 1], b = L0;
    for (int i = ne - 1; i >= 0; i--) {
        double x = m_round((e[i] - e[ne - 1]) / b);
        double r = e[i] - (a + b * x);
        if (m_fabs(r) < 3.0) {
            el[m] = (int64_t)x; ea[m] = e[i]; m++; off = 0;
            if (m == 48 || (m > 48 && (m & 63) == 0)) {         /* refit */
                double sx = 0, sy = 0, sxx = 0, sxy = 0;
                for (int k = 0; k < m; k++) { sx += el[k]; sy += ea[k]; sxx += (double)el[k] * el[k]; sxy += el[k] * ea[k]; }
                double den = m * sxx - sx * sx;
                if (den > 0.0) { b = (m * sxy - sx * sy) / den; a = (sy - b * sx) / m; }
            }
        } else if (++off >= 8) break;
    }
    if (m < 60) { DBG("acq: fail at line %d\n", __LINE__); return 0; }
    {   /* final fit, outliers out */
        double lim = 3.0;
        for (int pass = 0; pass < 2; pass++) {
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            int k2 = 0;
            for (int k = 0; k < m; k++) {
                if (m_fabs(ea[k] - (a + b * el[k])) > lim) continue;
                sx += el[k]; sy += ea[k]; sxx += (double)el[k] * el[k]; sxy += el[k] * ea[k]; k2++;
            }
            double den = k2 * sxx - sx * sx;
            if (k2 < 40 || den <= 0.0) { DBG("acq: fail at line %d\n", __LINE__); return 0; }
            b = (k2 * sxy - sx * sy) / den;
            a = (sy - b * sx) / k2;
            lim = 1.5;
        }
    }
    if (m_fabs(b / d->L_nom - 1.0) > 0.01) { DBG("acq: fail at line %d\n", __LINE__); return 0; }

    d->gl = 0;
    d->ga = (double)s + a;
    d->gb = b;
    d->eh_n = d->eh_w = 0;
    for (int k = (m < EH_N ? m : EH_N) - 1; k >= 0; k--) cvbs_grid_add(d, el[k], (double)s + ea[k]);
    d->lam_meas = 1;
    d->tip = tip;
    d->blank = blank;
    d->sync_h = blank - tip;

    /* newest V-sync in the stretch, then the one a field before it (interlace / field step) */
    int64_t lam_old = el[m - 1], l0;
    int par;
    if (!cvbs_vsync(d, v, 0, (int)(2 * lam_old) + 2, -2 * 3, -2 * 3, &l0, &par)) { DBG("acq: fail at line %d\n", __LINE__); return 0; }
    d->lam0 = l0;
    d->par = par;
    d->il_score = 2;
    d->step[0] = stdp->field_lines + 1;
    d->step[1] = stdp->field_lines;
    int64_t l1;
    int p1b;
    const int fl = stdp->field_lines, jx = 2 * stdp->vs_line;
    if (l0 - fl - 4 > lam_old &&
        cvbs_vsync(d, v, l0 - fl, jx - 2 * 3 - 2, jx + 2 * 3 + stdp->broad_n, jx - (par ^ 1), &l1, &p1b)) {
        int stp = (int)(l0 - l1);
        if (stp >= fl - 1 && stp <= fl + 2) {
            d->il_score = p1b != par ? 4 : 0;
            d->step[p1b] = stp;
            if (p1b == par) d->step[p1b ^ 1] = stp;
        }
    }
    d->vs_prev_ok = 1;
    d->vs_prev_lam0 = l0;
    d->vs_prev_par = par;
    d->have_grid = 1;
    d->locked = 1;
    d->weak = 0;
    d->strip = 0;
    return 1;
}
