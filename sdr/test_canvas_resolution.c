/* Verify the 1080p presenter scaler (mods/mods/sdr-view/sdr_scale.h): layout, source
 * detail, bounds, independent band updates, field parity placement and staged rows. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "fm_cvbs_demod.h"
#include "sdr_scale.h"
#include "sdr_shm3.h"
#define W 1920
#define H 1080
static fm_cvbs_demod_t d;
static uint32_t full[W * H + 16];
static uint32_t bands[W * H + 16];
static sdr_scale_t sc;
static sdr_scale_cache_t cache;

/* Former daemon-side fm_cvbs_blit_band_1920x1080(): now the presenter's one-pass scaler. */
static void blit_band(const uint32_t *src, int src_h, int raw, uint32_t *dst, int wide, int y0, int y1)
{
    sdr_scale_setup(&sc, src, CVBS_OUT_W, src_h, CVBS_OUT_W, 0, 0, raw,
                    wide ? 0 : 240, wide ? W : 1440, H);
    sdr_scale_cache_reset(&cache);
    sdr_scale_frame_band(dst, W, W, H, &sc, &cache, y0, y1);
}

static void test_layout(void)
{
    assert(CVBS_OUT_W == 640);
    for (int standard = 0; standard < 2; standard++) {
        d.out_h = standard ? 288 : 240;
        for (int y = 0; y < d.out_h; y++)
            for (int x = 0; x < CVBS_OUT_W; x++)
                d.fb[y * CVBS_OUT_W + x] = 0xff000000u | (uint32_t)(y << 8) | (x & 1 ? 255u : 0u);
        for (int wide = 0; wide < 2; wide++) {
            int left = wide ? 0 : 240, width = wide ? W : 1440;
            for (int raw = 0; raw < 2; raw++) {
                d.video_mode = raw ? CVBS_VMODE_RAW_CLR : CVBS_VMODE_QUALITY;
                memset(full, 0x55, sizeof full);
                memset(bands, 0x55, sizeof bands);
                blit_band(d.fb, d.out_h, raw, full, wide, -5, H + 5);
                blit_band(d.fb, d.out_h, raw, bands, wide, 0, H / 2);
                assert(bands[(H / 2) * W] == 0x55555555u);
                blit_band(d.fb, d.out_h, raw, bands, wide, H / 2, H);
                assert(memcmp(full, bands, sizeof full) == 0);
                for (int y = 0; y < H; y++) {
                    for (int x = 0; x < left; x++) assert(full[y * W + x] == 0xff000000u);
                    for (int x = left + width; x < W; x++) assert(full[y * W + x] == 0xff000000u);
                }
                assert(full[left] == d.fb[0]);
                assert(full[left + width - 1] == d.fb[639]);
                assert(full[(H - 1) * W + left + width - 1] == d.fb[d.out_h * CVBS_OUT_W - 1]);
                int sample = (int)(full[left + 1] & 255u);
                int expected = raw ? 0 : (wide ? 85 : 113);
                assert(sample >= expected - 1 && sample <= expected + 1);
                for (int i = W * H; i < W * H + 16; i++) assert(full[i] == 0x55555555u);
            }
        }
    }
    puts("  640-column NTSC/PAL, aspect, bounds and half updates OK");
}

/* Native deinterlaced frames (480 / 576 rows): exact corners, monotonic vertical ramp. */
static void test_native_frames(void)
{
    static uint32_t src[640 * 576];
    for (int fh = 480; fh <= 576; fh += 96) {
        for (int y = 0; y < fh; y++)
            for (int x = 0; x < 640; x++)
                src[y * 640 + x] = 0xff000000u | ((uint32_t)(y * 255 / (fh - 1)) << 16) | (uint32_t)(x * 255 / 639);
        blit_band(src, fh, 0, full, 0, 0, H);
        assert(full[240] == src[0]);
        assert(full[(H - 1) * W + 1679] == src[(fh - 1) * 640 + 639]);
        int prev = -1;
        for (int y = 0; y < H; y++) {
            int r = (int)((full[y * W + 960] >> 16) & 255u);
            assert(r >= prev);
            prev = r;
        }
        assert(prev == 255);
    }
    puts("  native 640x480 / 640x576 frames OK");
}

/* FIELD sources: field of parity p sits on frame lines 2k+p. Rendering the same
 * field content tagged parity 0 vs 1 must shift the picture down by half a field
 * line (~1.125 output rows at 480->1080), never bounce it the other way. */
static void test_field_parity(void)
{
    static uint32_t fld[640 * 240];
    for (int y = 0; y < 240; y++)
        for (int x = 0; x < 640; x++)
            fld[y * 640 + x] = (y >= 120) ? 0xffffffffu : 0xff000000u; /* black top, white bottom */
    static uint32_t out0[W * H], out1[W * H];
    for (int par = 0; par < 2; par++) {
        sdr_scale_setup(&sc, fld, 640, 240, 640, 1, par, 0, 0, W, H);
        sdr_scale_cache_reset(&cache);
        sdr_scale_frame_band(par ? out1 : out0, W, W, H, &sc, &cache, 0, H);
    }
    /* first output row whose green channel crosses 128 (edge position) */
    int e0 = -1, e1 = -1;
    for (int y = 0; y < H; y++) {
        if (e0 < 0 && ((out0[y * W + 100] >> 8) & 255u) >= 128u) e0 = y;
        if (e1 < 0 && ((out1[y * W + 100] >> 8) & 255u) >= 128u) e1 = y;
    }
    assert(e0 > 0 && e1 > 0);
    assert(e1 - e0 >= 1 && e1 - e0 <= 2);
    /* parity 0 frame row 0 is stored row 0 exactly; parity 1 clamps to it as well */
    assert(out0[0] == fld[0] && out1[0] == fld[0]);
    printf("  FIELD parity half-line placement OK (edge %d -> %d)\n", e0, e1);
}

/* Staged rendering: rows rendered as soon as their stored rows are final are identical
 * to a one-shot render, and the renderable-row helpers agree with the scaler. */
static void test_staged_rows(void)
{
    static uint32_t src[640 * 576];
    for (int i = 0; i < 640 * 576; i++) src[i] = 0xff000000u | (uint32_t)(i * 2654435761u >> 8);
    for (int field = 0; field < 2; field++) {
        int sh = field ? 288 : 576;
        sdr_scale_setup(&sc, src, 640, sh, 640, field, 1, 0, 240, 1440, H);
        sdr_scale_cache_reset(&cache);
        sdr_scale_frame_band(full, W, W, H, &sc, &cache, 0, H);
        memset(bands, 0x55, sizeof bands);
        int done = 0;
        const int strips = 4;
        for (int k = 1; k <= strips; k++) {
            int rows_ready = (k == strips) ? sh : (sh * k) / strips;
            int upto = sdr_scale_out_rows_ready(&sc, rows_ready);
            assert(upto >= done);
            if (k < strips) assert(upto < H);
            /* every row below `upto` must only need final stored rows */
            if (upto > 0) assert(sdr_scale_rows_needed(&sc, upto - 1) <= rows_ready);
            if (upto < H) assert(sdr_scale_rows_needed(&sc, upto) > rows_ready);
            sdr_scale_cache_reset(&cache);
            sdr_scale_frame_band(bands, W, W, H, &sc, &cache, done, upto);
            done = upto;
        }
        assert(done == H);
        assert(memcmp(full, bands, (size_t)W * H * 4u) == 0);
        /* frame-row helper used by the SHM3 reader */
        unsigned fmt = field ? (SHM3_FMT_FIELD | SHM3_FMT_PARITY) : 0u;
        assert(sdr_shm3_frame_rows_ready(fmt, (unsigned)sh, (unsigned)sh) == 576u);
    }
    assert(sdr_shm3_frame_rows_ready(SHM3_FMT_FIELD, 240u, 1u) == 0u);
    assert(sdr_shm3_frame_rows_ready(SHM3_FMT_FIELD, 240u, 10u) == 18u);
    assert(sdr_shm3_frame_rows_ready(SHM3_FMT_FIELD | SHM3_FMT_PARITY, 240u, 10u) == 19u);
    assert(sdr_shm3_next_slot(0u) == 1u && sdr_shm3_next_slot(2u) == 0u);
    puts("  staged rows == one-shot render OK");
}

/* NEAREST on an exact 3x ratio replicates every source pixel 3x3 (RAW CLR at 640x360). */
static void test_nearest_3x(void)
{
    static uint32_t src[640 * 360];
    for (int i = 0; i < 640 * 360; i++) src[i] = 0xff000000u | (uint32_t)i;
    sdr_scale_setup(&sc, src, 640, 360, 640, 0, 0, 1, 0, W, H);
    sdr_scale_cache_reset(&cache);
    sdr_scale_frame_band(full, W, W, H, &sc, &cache, 0, H);
    for (int y = 0; y < H; y += 7)
        for (int x = 0; x < W; x += 5)
            assert(full[y * W + x] == src[(y / 3) * 640 + x / 3]);
    puts("  NEAREST 3x replication OK");
}

/* NATIVE 2X (9.1.07): 640x480 -> exact 2x2 blocks at 1280x960, centred (x=320, y=60) in 1920x1080,
 * 60-row black bars above/below; staged row readiness stays consistent with the letterbox. */
static void test_native_2x(void)
{
    static uint32_t src[640 * 480];
    for (int y = 0; y < 480; y++)
        for (int x = 0; x < 640; x++)
            src[y * 640 + x] = 0xff000000u | (uint32_t)((y * 7 + 1) & 255) << 16 | (uint32_t)((x * 3 + 5) & 255) << 8 | (uint32_t)((x ^ y) & 255);
    sdr_scale_setup(&sc, src, 640, 480, 640, 0, 0, 1, 320, 1280, H);
    sdr_scale_set_window(&sc, 60, 960);
    sdr_scale_cache_reset(&cache);
    memset(full, 0x55, sizeof full);
    sdr_scale_frame_band(full, W, W, H, &sc, &cache, 0, H);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint32_t got = full[y * W + x];
            if (y < 60 || y >= 1020 || x < 320 || x >= 1600) { assert(got == 0xff000000u); continue; }
            assert(got == src[((y - 60) >> 1) * 640 + ((x - 320) >> 1)]);
        }
    }
    /* staged rendering must reproduce the one-shot frame */
    memset(bands, 0x55, sizeof bands);
    int done = 0;
    for (int rr = 1; rr <= 480; rr += 7) {
        int upto = sdr_scale_out_rows_ready(&sc, rr);
        if (upto > 0) assert(sdr_scale_rows_needed(&sc, upto - 1) <= rr);
        if (upto < H) assert(sdr_scale_rows_needed(&sc, upto) > rr);
        if (upto > done) { sdr_scale_frame_band(bands, W, W, H, &sc, &cache, done, upto); done = upto; }
    }
    sdr_scale_frame_band(bands, W, W, H, &sc, &cache, done, H);
    assert(memcmp(full, bands, (size_t)W * H * 4u) == 0);
    puts("  NATIVE 2X: exact 2x2 pixels, 60-row bars, staged rows OK");
}

int main(void)
{
    test_native_2x();
    test_layout();
    test_native_frames();
    test_field_parity();
    test_staged_rows();
    test_nearest_3x();
    puts("1920x1080 canvas: 640-column NTSC/PAL, aspect, bounds, parity and staged updates PASS");
    return 0;
}
