/* cvbs.c - decoder state machine: acquire -> per-strip tracking (V at strip 0, H grid, levels, render,
 * conceal) -> field close (strip 3 or deadline) -> flywheel to the next field. */
#include "cvbs_int.h"
#include "cvbs_math.h"

#ifdef CVBS_PROF
double cvbs_prof[8];
#endif

_Static_assert(sizeof(cvbs_t) <= CVBS_STATE_BYTES, "raise CVBS_STATE_BYTES");

uint32_t cvbs_sizeof(void) { return (uint32_t)sizeof(cvbs_t); }

static void apply_cfg(cvbs_t *d, const cvbs_cfg_t *c)
{
    d->cfg = *c;
    if (!d->cfg.fs) d->cfg.fs = 15360000u;
    if (!d->cfg.ntsc_vsign) d->cfg.ntsc_vsign = 1;
    d->spu = (double)d->cfg.fs / 1e6;
    d->yuv = d->cfg.preset == CVBS_PRESET_HYBRID;
}

static void drop_lines(cvbs_t *d)
{
    for (int i = 0; i < NAL; i++) { d->al[i].lam = INT64_MIN; d->al[i].ok = 0; }
}

void cvbs_reset(cvbs_t *d)
{
    d->have_grid = d->locked = 0;
    d->strip = d->weak = d->vs_done = d->adv_pending = d->pushed = 0;
    d->vs_prev_ok = 0;
    d->yh_ok[0] = d->yh_ok[1] = 0;
    d->eh_n = d->eh_w = 0;
    for (int y = 0; y < CVBS_H_MAX; y++) d->held[y] = 0;
    d->need = 0;
    drop_lines(d);
    for (int y = 0; y < CVBS_H_MAX; y++) d->row_ok[y] = 0;
}

void cvbs_init(cvbs_t *d, const cvbs_cfg_t *cfg)
{
    m_zero(d, sizeof *d);
    for (int i = 0; i < NHIST; i++) d->hist[i] = d->fbuf[i];
    d->fb = d->fbuf[NHIST];
    apply_cfg(d, cfg);
    cvbs_set_std(d, cfg->std == CVBS_PAL ? &CVBS_STD_PAL_BG : &CVBS_STD_NTSC_M);
    d->st.std = 0;
    cvbs_line_init(d);
    cvbs_reset(d);
}

void cvbs_config(cvbs_t *d, const cvbs_cfg_t *cfg)
{
    int restart = cfg->fs != d->cfg.fs || cfg->std != d->cfg.std || cfg->invert != d->cfg.invert;
    int fmt = (cfg->preset == CVBS_PRESET_HYBRID) != d->yuv;
    apply_cfg(d, cfg);
    if (fmt) {                       /* the field buffers change pixel format: no history, rebuild the field */
        d->hist_n = 0;
        cvbs_reset(d);
    }
    if (!restart) return;
    if (cfg->std) cvbs_set_std(d, cfg->std == CVBS_PAL ? &CVBS_STD_PAL_BG : &CVBS_STD_NTSC_M);
    cvbs_line_init(d);
    cvbs_reset(d);
}

const cvbs_stats_t *cvbs_stats(const cvbs_t *d) { return &d->st; }
int cvbs_is_yuv(const cvbs_t *d) { return d->yuv; }

int cvbs_fill_byte(const cvbs_t *d)
{
    if (!d->st.std) return 0;
    int b = (int)m_round(d->blank);
    if (d->cfg.invert) b = -b;
    return (int)(uint8_t)(int8_t)clampi(b, -127, 126);   /* never a marker byte (0x7f / 0x80) */
}

/* ---------------------------------------------------------------- geometry */

static void strip_rows(const cvbs_t *d, int k, int *r0, int *r1)
{
    *r0 = k * d->rows / CVBS_STRIPS;
    *r1 = (k + 1) * d->rows / CVBS_STRIPS;
}

static int64_t row_lam(const cvbs_t *d, int r) { return d->lam0 + d->std->first_active + r; }

/* stream position after the last sample strip k needs (its last row + comb look-ahead, whole line + taps) */
static uint64_t strip_need(const cvbs_t *d, int k)
{
    int r0, r1;
    strip_rows(d, k, &r0, &r1);
    double t = cvbs_gt(d, row_lam(d, r1 - 1) + d->std->comb_d) + 1.03 * d->gb + 16.0;
    return t < 0.0 ? 0 : (uint64_t)t;
}

uint64_t cvbs_need(const cvbs_t *d)
{
    if (d->adv_pending) return 0;
    return d->have_grid ? strip_need(d, d->strip) : d->need;
}

static void field_advance(cvbs_t *d)
{
    if (d->pushed) d->fb = d->spare;
    d->pushed = 0;
    d->lam0 += d->step[d->par];
    if (d->il_score >= 2) d->par ^= 1;
    d->strip = 0;
    d->vs_done = 0;
    for (int y = 0; y < d->rows; y++) d->row_ok[y] = 0;
}

static void close_field(cvbs_t *d, cvbs_out_t *o)
{
    int r0 = d->strip * d->rows / CVBS_STRIPS;
    if (r0 < d->rows) {
        cvbs_conceal(d, r0, d->rows);
        o->rows_from = r0;
        o->rows_to = d->rows;
    }
    cvbs_field_push(d);
    d->st.fields++;
    d->st.interlaced = d->il_score >= 2;
    d->st.parity = d->par;
    d->st.line_len = d->gb;
    d->st.sync_h = d->sync_h;
    d->st.blank = d->blank;
    if (d->clk_s) d->st.click_rate = 0.7f * d->st.click_rate + 0.3f * (float)d->clk_n / (float)d->clk_s;
    d->clk_n = d->clk_s = 0;
    o->field_done = 1;
    d->strip = CVBS_STRIPS;
    d->adv_pending = 1;              /* advance on the next call: the caller may still render this field */
}

void cvbs_close_field(cvbs_t *d, cvbs_out_t *o)
{
    m_zero(o, sizeof *o);
    o->locked = d->locked;
    if (!d->have_grid || d->adv_pending) return;
    close_field(d, o);
}

/* ---------------------------------------------------------------- one strip */

typedef struct { cvbs_t *d; const cvbs_view_t *v; int64_t lam_first; int r0; } strip_job_t;

static void load_slice(int i0, int i1, int sl, void *ctx)
{
    strip_job_t *j = (strip_job_t *)ctx;
    for (int i = i0; i < i1; i++) cvbs_line_load(j->d, j->v, j->lam_first + i, &j->d->scr[sl & (NSL - 1)]);
}

#define MEAS_MAX 128                 /* lines measured per strip (a strip + comb look-ahead + 10) */
typedef struct {
    cvbs_t *d; const cvbs_view_t *v; int64_t lo;
    double e[MEAS_MAX]; float tp[MEAS_MAX], bl[MEAS_MAX]; signed char st[MEAS_MAX];   /* -1 in a hole, 0, 1 found */
} meas_job_t;

static void meas_slice(int i0, int i1, int sl, void *ctx)
{
    meas_job_t *j = (meas_job_t *)ctx;
    cvbs_t *d = j->d;
    for (int i = i0; i < i1; i++) {
        double pred = cvbs_gt(d, j->lo + i);
        if (cvbs_in_hole(j->v, pred - 2.0 * d->spu, pred + 10.0 * d->spu)) { j->st[i] = -1; continue; }
        j->st[i] = (signed char)cvbs_measure(d, j->v, pred, 1.2 * d->spu, &j->e[i], &j->tp[i], &j->bl[i],
                                             d->scr[sl & (NSL - 1)].raw);
    }
}

static void render_slice(int i0, int i1, int sl, void *ctx)
{
    strip_job_t *j = (strip_job_t *)ctx;
    cvbs_t *d = j->d;
    for (int i = i0; i < i1; i++) {
        int r = j->r0 + i;
        int64_t lam = row_lam(d, r);
        const cvbs_aline_t *a = &d->al[lam & (NAL - 1)];
        if (a->lam == lam && a->ok && d->yuv) {
            uint8_t *row = (uint8_t *)d->fb + r * CVBS_YUV_ROW;
            cvbs_line_render_yuv(d, lam, &d->rowc[r], row);
            if (d->grain_prev) cvbs_grain_row(row, d->grain_prev + r * CVBS_YUV_ROW);
            d->row_ok[r] = 1;
            d->held[r] = 0;
        } else if (a->lam == lam && a->ok) {
            const int p = d->par & 1;
            cvbs_line_render(d, lam, &d->rowc[r], &d->scr[sl & (NSL - 1)], d->fb + r * CVBS_W,
                             d->cfg.no_tnr ? 0 : d->yh[p] + r * CVBS_W, d->yh_ok[p]);
            d->row_ok[r] = 1;
        } else {
            d->row_ok[r] = 0;
        }
    }
}

static void run_slices(cvbs_t *d, int n, cvbs_slice_fn fn, void *ctx)
{
    if (d->cfg.parfor && n >= 8) d->cfg.parfor(n, fn, ctx);
    else fn(0, n, 0, ctx);
}

static int acquire(cvbs_t *d, const cvbs_view_t *v)
{
    if (!cvbs_acquire(d, v)) return 0;
    drop_lines(d);
    for (int y = 0; y < CVBS_H_MAX; y++) d->row_ok[y] = 0;
    d->vs_done = 1;                  /* acquisition just measured this field's V-sync */
    d->adv_pending = d->pushed = 0;
    d->st.reacq++;
    return 1;
}

/* V-sync of the field being built (its VBI precedes strip 0); corrects origin / parity, learns field steps */
static void vsync_check(cvbs_t *d, const cvbs_view_t *v)
{
    const int jexp = 2 * d->std->vs_line - d->par, bn = d->std->broad_n;
    int64_t nl;
    int np;
    if (!cvbs_vsync(d, v, d->lam0, jexp - 8, jexp + bn + 8, jexp, &nl, &np)) { d->vs_prev_ok = 0; return; }
    if (nl != d->lam0 || np != d->par) d->st.vsync_fix++;
    if (d->vs_prev_ok) {
        int stp = (int)(nl - d->vs_prev_lam0), fl = d->std->field_lines;
        if (stp >= fl - 1 && stp <= fl + 2) {
            d->step[d->vs_prev_par] = stp;
            d->il_score = np != d->vs_prev_par ? (d->il_score + 2 > 8 ? 8 : d->il_score + 2)
                                               : (d->il_score > 0 ? d->il_score - 1 : 0);
            if (d->il_score < 2) d->step[np] = stp;
        }
    }
    d->lam0 = nl;
    d->par = np;
    d->vs_prev_ok = 1;
    d->vs_prev_lam0 = nl;
    d->vs_prev_par = np;
}

void cvbs_step(cvbs_t *d, const cvbs_view_t *v, cvbs_out_t *o)
{
    m_zero(o, sizeof *o);
    if (d->adv_pending) { field_advance(d); d->adv_pending = 0; }
    if (!d->have_grid) {
        if (v->wr < d->need) return;
        if (!acquire(d, v)) {
            o->err = d->st.std ? CVBS_E_NOVSYNC : CVBS_E_NOSIG;
            d->need = v->wr + (uint64_t)(0.016 * d->cfg.fs);   /* no signal: a try costs ~4 ms on the A55 */
            return;
        }
    }
    const cvbs_std_t *S = d->std;
    const int cd = S->comb_d;

    /* more than one whole field behind (start-up, stall): skip to the newest field that is not yet complete */
    if (d->strip == 0) {
        for (int g = 0; g < 8; g++) {
            int64_t nl = d->lam0 + d->step[d->par];
            if (cvbs_gt(d, nl + S->first_active + d->rows - 1 + cd) + 1.03 * d->gb > (double)v->wr) break;
            field_advance(d);
            d->st.late++;
        }
        if (!d->vs_done) {
            PROF_T(tv);
            vsync_check(d, v);
            PROF_ADD(0, tv);
            d->vs_done = 1;
        }
    }
    const int k = d->strip;
    int r0, r1;
    strip_rows(d, k, &r0, &r1);
    if (v->wr < strip_need(d, k)) return;
    double first = cvbs_gt(d, row_lam(d, r0) - cd - 1);
    if (first < (double)v->floor || (double)v->wr - first > 0.9 * (double)v->mask) {
        cvbs_reset(d);
        o->err = CVBS_E_LATE;
        d->st.late++;
        d->need = v->wr;
        return;
    }

    /* H edges of the strip's lines -> grid; levels */
    int64_t lo = row_lam(d, r0) - (k == 0 ? 10 : 1), hi = row_lam(d, r1 - 1) + cd;
    if (lo < d->lam_meas) lo = d->lam_meas;
    float tips[64], blanks[64];
    int tried = 0, found = 0;
    PROF_T(tm);
    if (hi - lo + 1 > MEAS_MAX) lo = hi + 1 - MEAS_MAX;
    meas_job_t mj;                                       /* no initializer: the daemon has no memset */
    mj.d = d; mj.v = v; mj.lo = lo;
    run_slices(d, (int)(hi - lo + 1), meas_slice, &mj);    /* measure in parallel, feed the grid in order */
    for (int64_t lam = lo; lam <= hi; lam++) {
        const int i = (int)(lam - lo);
        if (mj.st[i] < 0) continue;
        tried++;
        if (!mj.st[i]) continue;
        cvbs_grid_add(d, lam, mj.e[i]);
        if (found < 64) { tips[found] = mj.tp[i]; blanks[found] = mj.bl[i]; }
        found++;
    }
    if (hi + 1 > d->lam_meas) d->lam_meas = hi + 1;
    PROF_ADD(1, tm);
    PROF_T(tf);
    if (found >= 3) cvbs_grid_fit(d);
    PROF_ADD(2, tf);
    if (found >= 8) {
        int n = found < 64 ? found : 64;
        float mt = 0, mb = 0;                        /* means of the middle half (robust, cheap) */
        for (int pass = 0; pass < 2; pass++) {
            float *a = pass ? blanks : tips, lo2 = 1e9f, hi2 = -1e9f, s = 0;
            for (int i = 0; i < n; i++) { if (a[i] < lo2) lo2 = a[i]; if (a[i] > hi2) hi2 = a[i]; }
            int c = 0;
            float q0 = lo2 + 0.25f * (hi2 - lo2), q1 = lo2 + 0.75f * (hi2 - lo2);
            for (int i = 0; i < n; i++) if (a[i] >= q0 && a[i] <= q1) { s += a[i]; c++; }
            if (pass) mb = c ? s / c : d->blank; else mt = c ? s / c : d->tip;
        }
        d->tip = 0.8f * d->tip + 0.2f * mt;
        d->blank = 0.8f * d->blank + 0.2f * mb;
        d->sync_h = d->blank - d->tip;
    }
    o->err = CVBS_OK;
    if (tried >= 8) {
        if (found * 10 < tried * 4) { d->weak++; o->err = CVBS_E_WEAK; d->st.weak++; }
        else d->weak = 0;
        d->locked = d->weak == 0;
    } else if (tried < (r1 - r0) / 3) {
        o->err = CVBS_E_HOLE;
    }
    if (d->weak >= 2 && (k == 0 || d->weak == 2)) {  /* slip or new signal: re-lock (at most once a field) */
        if (acquire(d, v)) { d->st.slips++; o->err = CVBS_E_SLIP; o->locked = 1; return; }
    }

    /* render: load the strip's lines (parallel), burst PLL per row (sequential), rows (parallel) */
    strip_job_t job = { d, v, row_lam(d, r0) - cd, r0 };
    PROF_T(tl);
    cvbs_line_grid(d);
    run_slices(d, (r1 - r0) + 2 * cd, load_slice, &job);
    PROF_ADD(3, tl);
    PROF_T(tr);
    for (int r = r0; r < r1; r++) {
        int64_t lam = row_lam(d, r);
        const cvbs_aline_t *a = &d->al[lam & (NAL - 1)];
        if (a->lam == lam && a->ok) { d->clk_n += (uint32_t)a->nclk; d->clk_s += (uint32_t)a->nin; }
        cvbs_line_chroma_ref(d, lam, &d->rowc[r]);
    }
    d->grain_prev = 0;                               /* HYBRID grain filter: the last field of this parity */
    for (int k = 1; k <= 2 && d->yuv && !d->cfg.no_tnr && d->yh_ok[d->par & 1]; k++) {
        int p;
        const uint32_t *f = cvbs_hist_k(d, k, &p);
        if (f && (d->il_score < 2 || p == d->par)) { d->grain_prev = (const uint8_t *)f; break; }
    }
    run_slices(d, r1 - r0, render_slice, &job);
    PROF_ADD(4, tr);
    PROF_T(tc);
    cvbs_conceal(d, r0, r1);
    PROF_ADD(5, tc);
    o->rows_from = r0;
    o->rows_to = r1;
    o->locked = d->locked;
    d->st.strips++;
    d->strip = k + 1;
    if (d->strip == CVBS_STRIPS) close_field(d, o), o->rows_from = r0;
}
