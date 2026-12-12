/* Host test for sdr_scale_nv12.h (HYBRID NV12 Catmull-Rom scaler). cc -O2 -I../.. test_scale_nv12.c */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "sdr_scale_nv12.h"

#define PITCH 1280
static uint8_t src[576 * PITCH], ya[SN_OUT_W * SN_OUT_H], uva[SN_OUT_W * SN_OUT_H / 2],
               yb[SN_OUT_W * SN_OUT_H], uvb[SN_OUT_W * SN_OUT_H / 2];
static sn_scale_t S;
static sn_cache_t C;
static unsigned seed = 1;
static int rnd(void) { seed = seed * 1103515245u + 12345u; return (int)(seed >> 16) & 0x7fff; }

static void render_all(uint8_t *y, uint8_t *uv, const uint8_t *sp)
{
    sn_cache_reset(&C);
    sn_render_rows(&S, &C, sp, PITCH, y, SN_OUT_W, uv, SN_OUT_W, 0, SN_OUT_H);
}

static uint32_t fnv(const uint8_t *p, size_t n) { uint32_t h = 2166136261u; while (n--) h = (h ^ *p++) * 16777619u; return h; }

int main(void)
{
    static const char *names[4] = { "4:3", "16:9", "ZOOM", "NATIVE 2X" };
    /* 1. NEON horizontal / vertical passes == the plain C reference */
    for (int a = 0; a < 4; a++) {
        sn_setup(&S, 240, 1, a & 1, a);
        for (int t = 0; t < 50; t++) {
            uint8_t row[PITCH], o1[SN_OUT_W], o2[SN_OUT_W];
            for (int i = 0; i < PITCH; i++) row[i] = (uint8_t)rnd();
            sn_hpass(&S.hy, row, o1); sn_hpass_ref(&S.hy, row, o2);
            assert(!memcmp(o1, o2, (size_t)S.w));
            sn_hpass(&S.hc, row + 640, o1); sn_hpass_ref(&S.hc, row + 640, o2);
            assert(!memcmp(o1, o2, (size_t)S.w / 2));
        }
        assert(S.hy.tbl_ok && S.hc.tbl_ok);
    }
    {
        uint8_t r[4][SN_OUT_W], o[SN_OUT_W], w[4];
        for (int t = 0; t < 200; t++) {
            for (int k = 0; k < 4; k++) for (int x = 0; x < SN_OUT_W; x++) r[k][x] = (uint8_t)rnd();
            sn_cr_weights((t % 64) / 64.0, w);
            sn_vpass(r[0], r[1], r[2], r[3], w, o, SN_OUT_W);
            for (int x = 0; x < SN_OUT_W; x++) assert(o[x] == sn_px(r[1][x] * w[1], r[2][x] * w[2], r[0][x] * w[0], r[3][x] * w[3]));
        }
    }
    printf("  NEON == C (horizontal 16-px vqtbl chunks, vertical)\n");

    /* 2. geometry: a flat picture is flat inside its rect (weights sum to 128), bars outside; streaming == full */
    for (int a = 0; a < 4; a++)
        for (int fld = 0; fld < 2; fld++) {
            int rows = fld ? 240 : 480;
            for (int r = 0; r < rows; r++) { memset(src + r * PITCH, 100, 640); memset(src + r * PITCH + 640, 90, 320); memset(src + r * PITCH + 960, 170, 320); }
            sn_setup(&S, rows, fld, 1, a);
            render_all(ya, uva, src);
            int bad = 0;
            for (int y = 0; y < SN_OUT_H; y++)
                for (int x = 0; x < SN_OUT_W; x++) {
                    int in = x >= S.x0 && x < S.x0 + S.w && y >= S.y0 && y < S.y0 + S.h;
                    bad += ya[y * SN_OUT_W + x] != (in ? 100 : 16);
                    if (!(y & 1)) bad += uva[(y / 2) * SN_OUT_W + x] != (in ? ((x & 1) ? 170 : 90) : 128);
                }
            assert(bad == 0);
            /* streaming: rows as the decoder releases them, 7 rows at a time */
            for (int r = 0; r < rows; r++) for (int i = 0; i < PITCH; i++) src[r * PITCH + i] = (uint8_t)rnd();
            render_all(ya, uva, src);
            memset(yb, 0xee, sizeof yb); memset(uvb, 0xee, sizeof uvb);
            sn_cache_reset(&C);
            int done = 0;
            for (int ready = 7; done < SN_OUT_H; ready += 7) {
                int n = sn_out_rows_ready(&S, ready);
                if (n > done) { sn_render_rows(&S, &C, src, PITCH, yb, SN_OUT_W, uvb, SN_OUT_W, done, n); done = n; }
                assert(ready < rows + 8);
            }
            assert(!memcmp(ya, yb, sizeof ya) && !memcmp(uva, uvb, sizeof uva));
            if (fld) printf("  %-9s picture %4dx%-4d at (%3d,%3d) crop rows %3d+%3d  field checksum %08x\n",
                            names[a], S.w, S.h, S.x0, S.y0, S.crop_y0, S.crop_h, fnv(ya, sizeof ya) ^ fnv(uva, sizeof uva));
        }
    printf("  geometry (4 aspect modes, field + frame), bars Y16/C128, streaming == full: OK\n");

    /* 3. NATIVE 2X on a 480-row frame: exact 2x2 replication */
    sn_setup(&S, 480, 0, 0, SN_AR_NATIVE2X);
    for (int r = 0; r < 480; r++) for (int i = 0; i < PITCH; i++) src[r * PITCH + i] = (uint8_t)rnd();
    render_all(ya, uva, src);
    for (int y = 0; y < 960; y++)
        for (int x = 0; x < 1280; x++) assert(ya[(S.y0 + y) * SN_OUT_W + S.x0 + x] == src[(y / 2) * PITCH + x / 2]);
    printf("  NATIVE 2X exact 2x2: OK\n");

    /* 4. OSD guard: a white stroke with black outline on grey keeps exact levels (no halo, no blur) */
    sn_setup(&S, 240, 1, 0, SN_AR_43);
    uint8_t row[PITCH], o[SN_OUT_W], plain[SN_OUT_W];
    memset(row, 128, 640); memset(row + 640, 128, 640);
    row[300] = row[303] = 20; row[301] = row[302] = 235;              /* 2 px stroke, 1 px outline */
    sn_hpass(&S.hy, row, plain);
    memcpy(o, plain, sizeof o);
    sn_osd_guard(&S.hy, row, 640, o);
    int lo = 255, hi = 0, plo = 255, phi = 0;
    for (int x = 660; x < 700; x++) { lo = o[x] < lo ? o[x] : lo; hi = o[x] > hi ? o[x] : hi; plo = plain[x] < plo ? plain[x] : plo; phi = plain[x] > phi ? plain[x] : phi; }
    assert(lo == 20 && hi == 235);                                     /* exact font levels */
    printf("  OSD guard: stroke %d..%d (bicubic alone %d..%d)\n", lo, hi, plo, phi);

    /* 5. speed: a full 1920x1080 NV12 picture from a 240-row field, 4:3 and 16:9 */
    for (int a = 0; a < 2; a++) {
        sn_setup(&S, 240, 1, 0, a);
        for (int r = 0; r < 240; r++) for (int i = 0; i < PITCH; i++) src[r * PITCH + i] = (uint8_t)(r + i);
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int it = 0; it < 50; it++) { src[0] = (uint8_t)it; render_all(ya, uva, src); }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        printf("  %s full field: %.2f ms (host)\n", names[a], ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / 50);
    }
    printf("sdr_scale_nv12 host test: PASS\n");
    return 0;
}
