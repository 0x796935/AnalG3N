/* cvbs_replay.c - host tool: feed a daemon "bbdump" capture (.bbd) through the decoder as the daemon does
 * (1 MiB ring, ~1 ms chunks, marker runs -> holes blank-filled with cvbs_fill_byte()), write fields as PPM.
 *   cvbs_replay in.bbd outdir [-n fields_to_write] [-d deint] [-s first_field_to_write] [-m (mono)] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include "cvbs.h"
#ifdef CVBS_PROF
extern double cvbs_prof[8];
#endif
static int g_yuv;   /* -Y: HYBRID preset, rows are YUV (cvbs.h CVBS_YUV_ROW) */
#ifdef REPLAY_DISPLAY   /* -O: also write the 1920x1080 display picture (cc -DREPLAY_DISPLAY -I../../mods/mods/sdr-view) */
#include "sdr_scale.h"
#include "sdr_scale_nv12.h"
static int g_disp = -1;   /* aspect, -1 = off */
static uint32_t g_out[1920 * 1080];
static uint8_t g_ny[1920 * 1080], g_nuv[1920 * 540];
static void display_ppm(const char *path, const uint32_t *fb, int rows, int par)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6 1920 1080 255\n");
    if (g_yuv) {                          /* HYBRID: NV12 Catmull-Rom scaler, as the VIDEO plane gets it */
        static sn_scale_t s;
        static sn_cache_t c;
        sn_setup(&s, rows, 1, par, g_disp);
        sn_cache_reset(&c);
        sn_render_rows(&s, &c, (const uint8_t *)fb, CVBS_YUV_ROW, g_ny, 1920, g_nuv, 1920, 0, 1080);
        for (int y = 0; y < 1080; y++)
            for (int x = 0; x < 1920; x++) {
                double l = 1.164 * (g_ny[y * 1920 + x] - 16), u = g_nuv[(y / 2) * 1920 + (x & ~1)] - 128,
                       v = g_nuv[(y / 2) * 1920 + (x | 1)] - 128;
                double c3[3] = { l + 1.793 * v, l - 0.213 * u - 0.533 * v, l + 2.112 * u };
                uint8_t b[3];
                for (int i = 0; i < 3; i++) b[i] = (uint8_t)(c3[i] < 0 ? 0 : c3[i] > 255 ? 255 : c3[i] + 0.5);
                fwrite(b, 1, 3, f);
            }
    } else {                              /* QUALITY: the v10 ARGB field scaler (sdr-view), 4:3 / 16:9 */
        static sdr_scale_t s;
        static sdr_scale_cache_t c;
        int w = g_disp == 0 ? 1440 : 1920;
        sdr_scale_setup(&s, fb, 640, rows, 640, 1, par, 0, (1920 - w) / 2, w, 1080);
        sdr_scale_cache_reset(&c);
        sdr_scale_frame_band(g_out, 1920, 1920, 1080, &s, &c, 0, 1080);
        for (int i = 0; i < 1920 * 1080; i++) {
            uint8_t b[3] = { (uint8_t)(g_out[i] >> 16), (uint8_t)(g_out[i] >> 8), (uint8_t)g_out[i] };
            fwrite(b, 1, 3, f);
        }
    }
    fclose(f);
}
#endif

#define RING (1u << 20)
static uint8_t ring[RING];


static uint32_t yuv_px(const uint32_t *p, int y, int x)    /* BT.709 video range -> RGB */
{
    const uint8_t *r = (const uint8_t *)p + y * CVBS_YUV_ROW;
    double l = 1.164 * (r[x] - 16), u = r[640 + x / 2] - 128, v = r[960 + x / 2] - 128;
    double c[3] = { l + 1.793 * v, l - 0.213 * u - 0.533 * v, l + 2.112 * u };
    uint32_t o = 0;
    for (int i = 0; i < 3; i++) o = o << 8 | (uint32_t)(c[i] < 0 ? 0 : c[i] > 255 ? 255 : c[i] + 0.5);
    return o;
}

static void ppm(const char *path, const uint32_t *p, int w, int h, int stride)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6 %d %d 255\n", w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c = g_yuv ? yuv_px(p, y, x) : p[y * stride + x];
            uint8_t b[3] = { (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c };
            fwrite(b, 1, 3, f);
        }
    fclose(f);
}


/* 3-thread parallel-for like the daemon's (main + 2 spinning helpers) */
static volatile int g_gen, g_pending;
static cvbs_slice_fn g_fn;
static void *g_ctx;
static int g_n;
static void *helper(void *arg)
{
    int id = (int)(long)arg, seen = 0;
    for (;;) {
        while (__atomic_load_n(&g_gen, __ATOMIC_ACQUIRE) == seen) sched_yield();
        seen = g_gen;
        int a = g_n * id / 3, b = g_n * (id + 1) / 3;
        g_fn(a, b, id, g_ctx);
        __atomic_sub_fetch(&g_pending, 1, __ATOMIC_ACQ_REL);
    }
    return 0;
}
static void parfor3(int n, cvbs_slice_fn fn, void *ctx)
{
    g_fn = fn; g_ctx = ctx; g_n = n;
    __atomic_store_n(&g_pending, 2, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_gen, 1, __ATOMIC_ACQ_REL);
    fn(0, n / 3, 0, ctx);
    while (__atomic_load_n(&g_pending, __ATOMIC_ACQUIRE)) ;
}

static int g_wall;
static double now_s(void) { struct timespec t; clock_gettime(g_wall ? CLOCK_MONOTONIC : CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: %s in.bbd outdir [-n N] [-s first] [-d deint] [-m] [-t] [-D] [-H] [-Y]\n", argv[0]); return 1; }
    int nwrite = 8, first = 0, deint = 0, mono = 0, deadline = 0, no_tnr = 0, sat = 0, fp16 = 0;   /* -D: close a field early while the head is in a hole, as the daemon's deadline does */
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) nwrite = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) first = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) deint = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-m")) mono = 1;
        else if (!strcmp(argv[i], "-N")) no_tnr = 1;
        else if (!strcmp(argv[i], "-H")) fp16 = 1;   /* half-precision render (CPU must have FEAT_FP16) */
        else if (!strcmp(argv[i], "-S") && i + 1 < argc) sat = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-t")) g_wall = 1;
        else if (!strcmp(argv[i], "-Y")) g_yuv = 1;   /* HYBRID preset */
        else if (!strcmp(argv[i], "-D")) deadline = 1;
#ifdef REPLAY_DISPLAY
        else if (!strcmp(argv[i], "-O") && i + 1 < argc) g_disp = atoi(argv[++i]);   /* 0 4:3, 1 16:9, 2 ZOOM, 3 NATIVE 2X */
#endif
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    uint32_t h[10];
    if (fread(h, 4, 10, f) != 10 || h[0] != 0x31444242u) { fprintf(stderr, "not a BBD1 file\n"); return 1; }
    uint64_t len = h[2] | (uint64_t)h[3] << 32, wr0 = h[4] | (uint64_t)h[5] << 32;
    fseek(f, 40 + 24L * h[6], SEEK_SET);
    uint8_t *data = malloc(len);
    if (fread(data, 1, len, f) != len) { fprintf(stderr, "short file\n"); return 1; }
    fclose(f);

    /* marker runs (0x7f/0x80, >= 256 bytes) = gap-fill holes, absolute positions */
    static cvbs_span_t all[4096];
    int nall = 0;
    for (uint64_t i = 0; i < len;) {
        if (data[i] != 0x7f && data[i] != 0x80) { i++; continue; }
        uint64_t j = i;
        while (j < len && (data[j] == 0x7f || data[j] == 0x80)) j++;
        if (j - i >= 256 && nall < 4096) { all[nall].s = wr0 + i; all[nall].e = wr0 + j; nall++; }
        i = j;
    }

    cvbs_t *d = calloc(1, cvbs_sizeof());
    cvbs_cfg_t cfg = { 15360000u, CVBS_AUTO, mono ? CVBS_MODE_MONO : CVBS_MODE_COLOR, deint, 0, 1, 0 };
    if (g_wall) {                       /* -t: 3 threads, wall-clock timing */
        pthread_t th;
        pthread_create(&th, 0, helper, (void *)1L);
        pthread_create(&th, 0, helper, (void *)2L);
        cfg.parfor = parfor3;
    }
    cfg.no_tnr = no_tnr;
    cfg.fp16 = fp16;
    cfg.sat_pct = sat;
    cfg.preset = g_yuv ? CVBS_PRESET_HYBRID : CVBS_PRESET_QUALITY;
    cvbs_init(d, &cfg);
    static uint32_t frame[640 * 576];
    cvbs_span_t vh[32];
    cvbs_view_t v = { ring, RING - 1, wr0, wr0, vh, 0 };
    const uint32_t chunk = 16384;
    int fields = 0, written = 0, conc_prev = 0, field_rows = 0, n_dl = 0;
    double tdec = 0.0, tfield = 0.0;
    uint32_t err_hist[8] = {0};
    for (uint64_t off = 0; off < len; off += chunk) {
        uint32_t n = (uint32_t)(len - off < chunk ? len - off : chunk);
        uint8_t fill = (uint8_t)cvbs_fill_byte(d);
        for (uint32_t i = 0; i < n; i++) {
            uint64_t pos = wr0 + off + i;
            uint8_t b = data[off + i];
            if (b == 0x7f || b == 0x80)
                for (int k = 0; k < nall; k++) if (pos >= all[k].s && pos < all[k].e) { b = fill; break; }
            ring[pos & (RING - 1)] = b;
        }
        v.wr = wr0 + off + n;
        v.n_holes = 0;
        for (int k = 0; k < nall && v.n_holes < 32; k++)
            if (all[k].s < v.wr && all[k].e + RING > v.wr) {
                vh[v.n_holes].s = all[k].s;
                vh[v.n_holes].e = all[k].e < v.wr ? all[k].e : v.wr;
                v.n_holes++;
            }
        int head_in_hole = 0;
        for (int k = 0; k < nall; k++) if (all[k].s < v.wr && all[k].e >= v.wr) head_in_hole = 1;
        for (int it = 0; it < 64; it++) {
            cvbs_out_t o;
            if (cvbs_need(d) > v.wr) {
                if (!(deadline && head_in_hole && field_rows > 0)) break;
                cvbs_close_field(d, &o);
                n_dl++;
            } else {
                double t0 = now_s();
                cvbs_step(d, &v, &o);
                tdec += now_s() - t0;
            }
            field_rows = o.field_done ? 0 : (o.rows_to > o.rows_from ? o.rows_to : field_rows);
            err_hist[o.err & 7]++;
            if (o.field_done) {
                const cvbs_stats_t *st = cvbs_stats(d);
                int rows, par;
                const uint32_t *fb = cvbs_field(d, &rows, &par);
                printf("field %3d par %d il %d conc %3d cuts %u L %.3f sync %.1f blank %.1f burst %.2f color %d vfix %u slips %u late %u ms %.3f\n",
                       fields, par, st->interlaced, (int)st->rows_concealed - conc_prev, st->cuts, st->line_len,
                       st->sync_h, st->blank, st->burst, st->color, st->vsync_fix, st->slips, st->late, (tdec - tfield) * 1e3);
                tfield = tdec;
                conc_prev = (int)st->rows_concealed;
                if (fields >= first && written < nwrite) {
                    char p[512];
                    snprintf(p, sizeof p, "%s/field_%03d_p%d.ppm", argv[2], fields, par);
                    ppm(p, fb, 640, rows, 640);
                    int nr, fh, ff;
                    cvbs_native_geometry(d, &nr, &fh, &ff);
                    cvbs_render_native_rows(d, frame, 640, 0, nr);
                    snprintf(p, sizeof p, "%s/native_%03d.ppm", argv[2], fields);
                    ppm(p, frame, 640, nr, 640);
#ifdef REPLAY_DISPLAY
                    if (g_disp >= 0) {
                        snprintf(p, sizeof p, "%s/display_%03d.ppm", argv[2], fields);
                        display_ppm(p, fb, rows, par);
                    }
#endif
                    written++;
                }
                fields++;
            }
            if (o.rows_to == o.rows_from && !o.field_done && cvbs_need(d) > v.wr) break;
        }
    }
    const cvbs_stats_t *st = cvbs_stats(d);
    if (deadline) printf("== deadline closes: %d\n", n_dl);
    printf("== %d fields in %.2f s of signal; decode %.1f ms total, %.2f ms/field; strips %u concealed rows %u (%.1f%%) cuts %u reacq %u slips %u weak %u late %u vfix %u\n",
           fields, len / 15.36e6, tdec * 1e3, fields ? tdec * 1e3 / fields : 0.0, st->strips, st->rows_concealed,
           fields ? 100.0 * st->rows_concealed / (fields * 240.0) : 0.0, st->cuts, st->reacq, st->slips, st->weak, st->late, st->vsync_fix);
#ifdef CVBS_PROF
    printf("== prof ms/field: vsync %.3f measure %.3f fit %.3f load %.3f render %.3f conceal %.3f\n",
           cvbs_prof[0] * 1e3 / fields, cvbs_prof[1] * 1e3 / fields, cvbs_prof[2] * 1e3 / fields,
           cvbs_prof[3] * 1e3 / fields, cvbs_prof[4] * 1e3 / fields, cvbs_prof[5] * 1e3 / fields);
#endif
    printf("== step errs:");
    for (int i = 0; i < 8; i++) printf(" %d:%u", i, err_hist[i]);
    printf("\n");
    return 0;
}
