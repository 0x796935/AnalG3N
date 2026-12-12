/* test_cvbs.c - host tests with exact ground truth: a standard composite generator (525i / 625i half-line VBI)
 * at the levels measured on a real FPV link (sync 22 codes, burst + chroma at 0.6 x standard), optional FM noise
 * and 6 ms gap-fill holes, fed through a ring exactly as the daemon does.
 *   cc -O2 test_cvbs.c cvbs.c cvbs_sync.c cvbs_line.c cvbs_field.c cvbs_yuv.c -lm -o test_cvbs && ./test_cvbs */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cvbs.h"

#define RING (1u << 20)
static uint8_t ring[RING];
static int fails;
static int g_yuv, g_no_tnr;    /* run the decoder in the HYBRID preset / without temporal filtering */
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

typedef struct {
    const cvbs_std_t *S;
    double fs, cnr_db, chroma_att;
    double hole_every_ms;          /* 0 = no holes */
    int    picture;                /* 0 bars/gradient/step, 1 moving bar */
} gen_t;

static const float BARS[8][3] = { {.75f,.75f,.75f}, {.75f,.75f,0}, {0,.75f,.75f}, {0,.75f,0},
                                  {.75f,0,.75f}, {.75f,0,0}, {0,0,.75f}, {0,0,0} };
/* noise tests: bars clear of 0 and 1, so RGB clipping of the noise does not bias the measured colour */
static const float BARS_LOW[8][3] = { {.6f,.6f,.6f}, {.6f,.6f,.3f}, {.3f,.6f,.6f}, {.3f,.6f,.3f},
                                      {.6f,.3f,.6f}, {.6f,.3f,.3f}, {.3f,.3f,.6f}, {.3f,.3f,.3f} };
static const float (*bars)[3] = BARS;

/* reference picture at frame row fr (0 .. 2*rows-1), pixel x, field index f */
static void picture(const gen_t *g, int fr, int x, int f, float *y, float *u, float *v)
{
    int rows2 = 2 * g->S->active_rows;
    *u = *v = 0.0f;
    if (g->picture == 1) { *y = (x / 40 == f % 14 + 1) ? 0.9f : 0.1f; return; }   /* bar sweeping right, 40 px/field */
    if (fr < rows2 / 3) {
        const float *c = bars[x * 8 / 640];
        *y = 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
        *u = 0.492f * (c[2] - *y);
        *v = 0.877f * (c[0] - *y);
    } else if (x < 320) {
        *y = (fr & 1) ? 0.8f : 0.2f;                        /* odd frame rows bright: parity check */
    } else {
        *y = x < 480 ? 0.2f : 0.8f;                         /* step at x = 480: horizontal position */
    }
}

/* VBI pulse width (us) of half line h of the frame (0 = none); *vbi: no picture on this half line */
static double pulse(const gen_t *g, int h, int *vbi, int *field2)
{
    const int pal = g->S->id == CVBS_PAL;
    if (!pal) {
        *field2 = h >= 525 && h < 1049 - 0 ? (h >= 525) : 0;
        *field2 = h >= 525;
        if (h < 6 || (h >= 12 && h < 18) || (h >= 525 && h < 531) || (h >= 537 && h < 543)) { *vbi = 1; return 2.3; }
        if ((h >= 6 && h < 12) || (h >= 531 && h < 537)) { *vbi = 1; return 31.778 - 4.7; }
        *vbi = (h < 40) || (h >= 525 && h < 566);
    } else {
        *field2 = h >= 625 && h < 1245;
        if ((h >= 5 && h < 10) || (h >= 620 && h < 625) || (h >= 630 && h < 635) || h >= 1245) { *vbi = 1; return 2.35; }
        if (h < 5 || (h >= 625 && h < 630)) { *vbi = 1; return 32.0 - 4.7; }
        *vbi = (h < 44) || (h >= 620 && h < 670);
    }
    return (h & 1) ? 0.0 : 4.7;
}

/* composite at time t (s): blank 0, white 1 */
static float level(const gen_t *g, double t)
{
    const cvbs_std_t *S = g->S;
    const int pal = S->id == CVBS_PAL, nl = pal ? 625 : 525;
    const double TH = 1.0 / S->fh, hus = TH * 0.5e6;
    double hp = t / TH * 2.0;
    long hall = (long)floor(hp), frame = hall / (2 * nl);
    int h = (int)(hall - frame * 2 * nl);
    double u = (hp - hall) * hus;
    int vbi, f2;
    double w = pulse(g, h, &vbi, &f2);
    const double tip = -1.0 / S->span_ratio, e = 0.15;
    double low = 0.0;
    if (w > 0.0) {
        low = fmin((u + e / 2) / e, (w + e / 2 - u) / e);
        low = low < 0.0 ? 0.0 : (low > 1.0 ? 1.0 : low);
    }
    int vbn, f2n;
    if (pulse(g, (h + 1) % (2 * nl), &vbn, &f2n) > 0.0 && u > hus - e / 2) low = fmax(low, (u - (hus - e / 2)) / e);
    if (vbi) return (float)(low * tip);
    int line = h / 2 + 1;                                   /* frame line, 1-based */
    double ul = u + ((h & 1) ? hus : 0.0);
    double ph = 2.0 * M_PI * S->fsc * t;
    double sw = pal ? ((line & 1) ? 1.0 : -1.0) : 1.0;
    double a = g->chroma_att, lvl = 0.0;
    if (ul >= (pal ? 5.6 : 5.3) && ul < (pal ? 7.85 : 7.81)) {                 /* standard burst position */
        if (pal) lvl += a * S->burst_amp * (-sin(ph) + sw * cos(ph)) * M_SQRT1_2;
        else     lvl += a * -S->burst_amp * sin(ph);
    }
    int row = f2 ? line - (pal ? 336 : 284) : line - (pal ? 23 : 21);
    int par = f2;
    if (row >= 0 && row < S->active_rows && ul >= S->act_us0 && ul < S->act_us0 + S->act_us) {
        int x = (int)((ul - S->act_us0) / S->act_us * 640.0);
        float yy, uu, vv;
        picture(g, 2 * row + par, x, (int)(frame * 2 + f2), &yy, &uu, &vv);
        lvl += yy + a * (uu * sin(ph) + sw * vv * cos(ph));
    }
    return (float)(lvl * (1.0 - low) + low * tip);
}

typedef struct { int fields, il, par_ok, par_seen; double conc; } run_t;

/* generate n samples, feed through ring + decoder; cb gets each closed field */
static run_t run(const gen_t *g, long n, void (*cb)(const cvbs_t *, int, void *), void *ctx)
{
    static int8_t sig[16 << 20];
    const double blank = -29.0, sync = 22.0, gain = sync * g->S->span_ratio;
    double sig_n = g->cnr_db > 0 ? pow(10.0, -g->cnr_db / 20.0) / sqrt(2.0) : 0.0, phase = 0, pi_ = 1, pq_ = 0;
    unsigned seed = 12345;
    for (long k = 0; k < n; k++) {
        double code = blank + gain * level(g, 3e-3 + k / g->fs);
        if (sig_n > 0.0) {
            phase += M_PI * code / 127.0;
            double gn1, gn2;
            seed = seed * 1103515245u + 12345u; double r1 = ((seed >> 8) & 0xffffff) / 16777216.0 + 1e-9;
            seed = seed * 1103515245u + 12345u; double r2 = ((seed >> 8) & 0xffffff) / 16777216.0;
            gn1 = sqrt(-2 * log(r1)) * cos(2 * M_PI * r2); gn2 = sqrt(-2 * log(r1)) * sin(2 * M_PI * r2);
            double i = cos(phase) + sig_n * gn1, q = sin(phase) + sig_n * gn2;
            code = atan2(q * pi_ - i * pq_, i * pi_ + q * pq_) * 127.0 / M_PI;
            pi_ = i; pq_ = q;
        }
        long c = lround(code);
        sig[k] = (int8_t)(c < -127 ? -127 : (c > 127 ? 127 : c));
    }
    cvbs_t *d = calloc(1, cvbs_sizeof());
    cvbs_cfg_t cfg = { (uint32_t)g->fs, CVBS_AUTO, CVBS_MODE_COLOR, CVBS_DEINT_BOB, 0, 1, 0 };
    cfg.sat_pct = 100;                   /* measure against the standard level */
    cfg.preset = g_yuv ? CVBS_PRESET_HYBRID : CVBS_PRESET_QUALITY;
    cfg.no_tnr = g_no_tnr;
    cvbs_init(d, &cfg);
    cvbs_span_t holes[64];
    int nh = 0;
    if (g->hole_every_ms > 0) {
        for (double t = 7.3e-3; t * g->fs + 0.006 * g->fs < n && nh < 64; t += g->hole_every_ms * 1e-3 * (0.8 + 0.4 * (nh % 3) / 2.0)) {
            holes[nh].s = (uint64_t)(t * g->fs); holes[nh].e = holes[nh].s + (uint64_t)(0.006 * g->fs); nh++;
        }
    }
    cvbs_view_t v = { ring, RING - 1, 0, 0, holes, 0 };
    run_t r = {0};
    int last_par = -1;
    for (long off = 0; off < n; off += 16384) {
        long m = n - off < 16384 ? n - off : 16384;
        uint8_t fill = (uint8_t)cvbs_fill_byte(d);
        for (long i = 0; i < m; i++) {
            uint64_t p = (uint64_t)(off + i);
            uint8_t b = (uint8_t)sig[off + i];
            for (int k = 0; k < nh; k++) if (p >= holes[k].s && p < holes[k].e) { b = fill; break; }
            ring[p & (RING - 1)] = b;
        }
        v.wr = (uint64_t)(off + m);
        v.n_holes = 0;
        for (int k = 0; k < nh; k++) if (holes[k].s < v.wr) v.n_holes = k + 1;
        for (int it = 0; it < 64 && cvbs_need(d) <= v.wr; it++) {
            cvbs_out_t o;
            cvbs_step(d, &v, &o);
            if (o.field_done) {
                int rows, par;
                cvbs_field(d, &rows, &par);
                r.fields++;
                if (last_par >= 0) { r.par_seen++; r.par_ok += par != last_par; }
                last_par = par;
                if (cb) cb(d, r.fields, ctx);
            }
            if (o.rows_to == o.rows_from && !o.field_done) break;
        }
    }
    r.il = cvbs_stats(d)->interlaced;
    r.conc = r.fields ? (double)cvbs_stats(d)->rows_concealed / (r.fields * g->S->active_rows) : 0.0;
    free(d);
    return r;
}

/* ---------------------------------------------------------------- checks on each field */

typedef struct { const gen_t *g; int checked; double bar_err, grad_err, step_x; int nstep; double cgain, chue; int nc; double noise; int nn; } chk_t;

static void px(uint32_t p, float *r, float *gg, float *b) { *r = (p >> 16 & 255) / 255.0f; *gg = (p >> 8 & 255) / 255.0f; *b = (p & 255) / 255.0f; }

/* pixel i (= y * 640 + x) of a field as RGB 0..1: ARGB (QUALITY) or a YUV row (HYBRID, BT.709 video range) */
static void pix(const uint32_t *fb, int i, float *r, float *gg, float *b)
{
    if (!g_yuv) { px(fb[i], r, gg, b); return; }
    const uint8_t *row = (const uint8_t *)fb + (i / 640) * CVBS_YUV_ROW;
    const int x = i % 640;
    float y = (row[x] - 16) / 219.0f, cb = (row[640 + x / 2] - 128) / 224.0f, cr = (row[960 + x / 2] - 128) / 224.0f;
    *r = fminf(fmaxf(y + 1.5748f * cr, 0), 1);
    *gg = fminf(fmaxf(y - 0.1873f * cb - 0.4681f * cr, 0), 1);
    *b = fminf(fmaxf(y + 1.8556f * cb, 0), 1);
}

static int g_verbose;
static void check_field(const cvbs_t *d, int idx, void *ctx)
{
    chk_t *c = (chk_t *)ctx;
    if (idx < (c->g->hole_every_ms > 0 ? 8 : 4)) return;     /* settle (ACC, levels; 4-field concealment history) */
    int rows, par;
    const uint32_t *fb = cvbs_field(d, &rows, &par);
    c->checked++;
    if (g_verbose && idx == 6) {
        for (int b = 0; b < 8; b++) {
            float r, gg, bb; pix(fb, 20 * 640 + b * 80 + 40, &r, &gg, &bb);
            printf("    bar %d got %.2f %.2f %.2f want %.2f %.2f %.2f\n", b, r, gg, bb, bars[b][0], bars[b][1], bars[b][2]);
        }
        for (int y = rows / 3 + 6; y < rows; y += 30) {
            float r, gg, bb; pix(fb, y * 640 + 160, &r, &gg, &bb);
            printf("    row %3d par %d Y %.3f want %.3f\n", y, par, 0.299f * r + 0.587f * gg + 0.114f * bb, 0.1f + 0.8f * (float)(2 * y + par) / (float)(2 * rows));
        }
        const cvbs_stats_t *st = cvbs_stats(d);
        printf("    sync %.2f blank %.2f burst %.2f L %.3f\n", st->sync_h, st->blank, st->burst, st->line_len);
    }
    for (int b = 0; b < 8; b++) {                           /* bar centres, rows 10..30 */
        float er = 0;
        for (int y = 10; y < 30; y++) {
            float r, gg, bb;
            pix(fb, y * 640 + b * 80 + 40, &r, &gg, &bb);
            er += fabsf(r - bars[b][0]) + fabsf(gg - bars[b][1]) + fabsf(bb - bars[b][2]);
        }
        er /= 20 * 3;
        if (er > c->bar_err) c->bar_err = er;
    }
    for (int y = rows / 3 + 6; y < rows - 4; y += 7) {      /* frame row 2y + par: dark if even, bright if odd */
        float acc = 0;
        for (int x = 120; x < 200; x++) { float r, gg, bb; pix(fb, y * 640 + x, &r, &gg, &bb); acc += 0.299f * r + 0.587f * gg + 0.114f * bb; }
        float want = par ? 0.8f : 0.2f, e = fabsf(acc / 80 - want);
        if (e > c->grad_err) c->grad_err = e;
        if (g_verbose > 1 && e > 0.3f) printf("    field %d par %d row %d pattern %.2f (want %.2f) cuts %u\n", idx, par, y, acc / 80, want, cvbs_stats(d)->cuts);
    }
    {   /* chroma: decoded U/V of the 6 coloured bars vs truth -> gain and hue error (least squares, complex) */
        double nr = 0, ni = 0, dd = 0;
        for (int b = 1; b < 7; b++) {
            float y0 = 0.299f * bars[b][0] + 0.587f * bars[b][1] + 0.114f * bars[b][2];
            double tu = 0.492 * (bars[b][2] - y0), tv = 0.877 * (bars[b][0] - y0), du = 0, dv = 0;
            for (int x = b * 80 + 30; x < b * 80 + 50; x++) {
                float r, gg, bb; pix(fb, 20 * 640 + x, &r, &gg, &bb);
                float yy = 0.299f * r + 0.587f * gg + 0.114f * bb;
                du += 0.492 * (bb - yy) / 20; dv += 0.877 * (r - yy) / 20;
            }
            nr += du * tu + dv * tv; ni += dv * tu - du * tv; dd += tu * tu + tv * tv;
        }
        c->cgain += sqrt(nr * nr + ni * ni) / dd; c->chue += atan2(ni, nr) * 180 / M_PI; c->nc++;
    }
    {   /* grain: luma standard deviation over the flat 0.2 area (x 330..470 below the bars) */
        double s1 = 0, s2 = 0;
        int n = 0;
        for (int y = rows / 3 + 6; y < rows - 4; y++)
            for (int x = 330; x < 470; x++) {
                float r, gg, bb; pix(fb, y * 640 + x, &r, &gg, &bb);
                double l = 0.299 * r + 0.587 * gg + 0.114 * bb;
                s1 += l; s2 += l * l; n++;
            }
        c->noise += sqrt(fmax(s2 / n - (s1 / n) * (s1 / n), 0)); c->nn++;
    }
    int y = rows - 10;                                      /* 50 % crossing of the step */
    for (int x = 440; x < 520; x++) {
        float r0, g0, b0, r1, g1, b1;
        pix(fb, y * 640 + x, &r0, &g0, &b0);
        pix(fb, y * 640 + x + 1, &r1, &g1, &b1);
        if (g0 < 0.5f && g1 >= 0.5f) { c->step_x += x + (0.5f - g0) / (g1 - g0) + 0.5f; c->nstep++; break; }
    }
}

static void test_standard(const char *name, const cvbs_std_t *S, double cnr, double holes)
{
    bars = cnr > 0 ? BARS_LOW : BARS;
    gen_t g = { S, 15.36e6, cnr, 0.6, holes, 0 };
    chk_t c = { &g, 0, 0, 0, 0, 0, 0, 0, 0 };
    run_t r = run(&g, (long)(0.25 * 15.36e6), check_field, &c);
    double sx = c.nstep ? c.step_x / c.nstep : -1;
    printf("%-22s fields %2d il %d par %d/%d conc %4.1f%%  bars %.3f  chroma gain %.3f hue %+5.1f deg  parity-rows %.3f  step x %.2f\n",
           name, r.fields, r.il, r.par_ok, r.par_seen, 100 * r.conc, c.bar_err, c.nc ? c.cgain / c.nc : 0, c.nc ? c.chue / c.nc : 0, c.grad_err, sx);
    double want_fields = 0.25 * (S->id == CVBS_PAL ? 50.0 : 59.94);
    CHECK(r.fields >= want_fields - 4, "%s: %d fields (want ~%.0f)", name, r.fields, want_fields);
    CHECK(r.il == 1 && r.par_ok == r.par_seen, "%s: interlace/parity", name);
    CHECK(c.bar_err < (cnr > 0 ? 0.15 : 0.04), "%s: colour bars off by %.3f", name, c.bar_err);   /* noise: RGB clipping bias */
    CHECK(c.grad_err < 0.12, "%s: frame-row parity pattern off by %.3f", name, c.grad_err);
    CHECK(c.nc && fabs(c.cgain / c.nc - 1.0) < (cnr > 0 ? 0.12 : 0.04) && fabs(c.chue / c.nc) < 3.0, "%s: chroma gain %.3f hue %.1f", name, c.cgain / c.nc, c.chue / c.nc);
    CHECK(fabs(sx - 480.0) < 1.0, "%s: horizontal step at %.2f (want 480)", name, sx);
}

/* moving bar + holes: concealed rows must follow the motion (newest field), never a black band */
typedef struct { int checked; double worst; } mv_t;
static void check_motion(const cvbs_t *d, int idx, void *ctx)
{
    mv_t *m = (mv_t *)ctx;
    if (idx < 6) return;
    int rows, par;
    const uint32_t *fb = cvbs_field(d, &rows, &par);
    int f = idx - 1;                                         /* not exact: compare row profiles instead */
    (void)f;
    double worst = 0;
    for (int y = 0; y < rows; y += 3) {                      /* every row has the bar somewhere: one bright run */
        int bright = 0;
        for (int x = 0; x < 640; x++) { float r, gg, bb; pix(fb, y * 640 + x, &r, &gg, &bb); bright += gg > 0.5f; }
        double e = fabs(bright - 40.0) / 40.0;
        if (e > worst) worst = e;
    }
    if (worst > m->worst) {
        m->worst = worst;
        FILE *f = fopen("/private/tmp/claude-501/s/009525546031/scratchpad/motion_worst.ppm", "wb");
        if (f && !g_yuv) {
            fprintf(f, "P6 640 %d 255\n", rows);
            for (int i = 0; i < 640 * rows; i++) { uint8_t c3[3] = { fb[i] >> 16, fb[i] >> 8, fb[i] }; fwrite(c3, 1, 3, f); }
            fclose(f);
        }
        if (g_verbose) printf("    motion worst %.2f at field %d\n", worst, idx);
    }
    m->checked++;
}

/* HYBRID grain filter: the NEON row filter is bit-identical to the plain C one */
void cvbs_grain_row(uint8_t *cur, const uint8_t *prev);
void cvbs_grain_row_ref(uint8_t *cur, const uint8_t *prev);
static void test_grain_simd(void)
{
    uint8_t a[CVBS_YUV_ROW], b[CVBS_YUV_ROW], p[CVBS_YUV_ROW];
    unsigned seed = 7;
    int bad = 0;
    for (int t = 0; t < 200; t++) {
        for (int i = 0; i < CVBS_YUV_ROW; i++) {
            seed = seed * 1103515245u + 12345u;
            int base = (i * 7 + t * 13) & 255, noise = (int)(seed >> 16) % (t < 100 ? 9 : 255) - (t < 100 ? 4 : 127);
            a[i] = b[i] = (uint8_t)(base + noise < 0 ? 0 : base + noise > 255 ? 255 : base + noise);
            seed = seed * 1103515245u + 12345u;
            p[i] = (uint8_t)(base + (t & 1 ? (int)(seed >> 16) % 5 - 2 : 0) & 255);
        }
        cvbs_grain_row(a, p);
        cvbs_grain_row_ref(b, p);
        bad += memcmp(a, b, sizeof a) != 0;
    }
    printf("%-26s %d/200 rows differ\n", "grain filter SIMD vs C", bad);
    CHECK(bad == 0, "grain filter: SIMD and C differ on %d rows", bad);
}

/* static grain at CNR 20 dB: QUALITY (luma TNR), HYBRID filter off, HYBRID filter on */
static double grain_of(int yuv, int no_tnr)
{
    g_yuv = yuv; g_no_tnr = no_tnr;
    bars = BARS_LOW;
    gen_t g = { &CVBS_STD_NTSC_M, 15.36e6, 20, 0.6, 0, 0 };
    chk_t c = { &g, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    run(&g, (long)(0.4 * 15.36e6), check_field, &c);
    g_yuv = g_no_tnr = 0;
    return c.nn ? c.noise / c.nn : 1.0;
}

int main(int argc, char **argv)
{
    g_verbose = argc > 1 ? atoi(argv[1]) : 0;
    if (g_verbose) setvbuf(stdout, 0, _IONBF, 0);
  for (g_yuv = 0; g_yuv < 2; g_yuv++) {
    printf("-- preset %s\n", g_yuv ? "HYBRID" : "QUALITY");
    test_standard("NTSC clean", &CVBS_STD_NTSC_M, 0, 0);
    test_standard("NTSC holes 6ms/35ms", &CVBS_STD_NTSC_M, 0, 35);
    test_standard("NTSC CNR 20 dB", &CVBS_STD_NTSC_M, 20, 0);
    test_standard("PAL clean", &CVBS_STD_PAL_BG, 0, 0);
    test_standard("PAL holes 6ms/35ms", &CVBS_STD_PAL_BG, 0, 35);
    test_standard("PAL CNR 20 dB", &CVBS_STD_PAL_BG, 20, 0);
    {
        gen_t g = { &CVBS_STD_NTSC_M, 15.36e6, 0, 0.6, 30, 1 };
        mv_t m = {0, 0};
        run_t r = run(&g, (long)(0.3 * 15.36e6), check_motion, &m);
        printf("%-26s fields %2d conc %4.1f%%  worst bar-width error %.2f\n", "NTSC motion + holes", r.fields, 100 * r.conc, m.worst);
        CHECK(m.worst < 0.6, "motion concealment (held one field): bar width off by %.2f", m.worst);
    }
  }
    g_yuv = 0;
    test_grain_simd();
    {
        double q = grain_of(0, 0), off = grain_of(1, 1), on = grain_of(1, 0);
        printf("%-26s QUALITY %.4f  HYBRID off %.4f  on %.4f (%.0f%% lower)\n", "static grain, CNR 20 dB", q, off, on, 100 * (1 - on / off));
        CHECK(on < 0.7 * off, "grain filter: static grain %.4f, unfiltered %.4f", on, off);
    }
    printf(fails ? "cvbs: %d FAILED\n" : "cvbs: ALL PASS\n", fails);
    return fails != 0;
}
