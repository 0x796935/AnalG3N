/* Host unit test for mod_sdr_view (header validation, 2x/3x blits, popup parser & renderer). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#define ODJI_SDR_VIEW_TEST
#include "sdr_view.c"

static void dump_ppm(const char *path, const uint32_t *fb, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3u);
    if (!row) { fclose(f); return; }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t p = fb[(size_t)y * (size_t)w + x];
            row[x * 3 + 0] = (uint8_t)((p >> 16) & 0xffu);
            row[x * 3 + 1] = (uint8_t)((p >> 8)  & 0xffu);
            row[x * 3 + 2] = (uint8_t)(p & 0xffu);
        }
        fwrite(row, 1, (size_t)w * 3u, f);
    }
    free(row);
    fclose(f);
}

int main(int argc, char **argv)
{
    sv_canvas_hdr_t h;
    memset(&h, 0, sizeof h);
    h.magic = SV_CANVAS_MAGIC;
    h.w = SV_CANVAS_W;
    h.h = SV_CANVAS_H;
    h.mode = 1;
    size_t full_sz = sizeof(h) + (size_t)SV_CANVAS_W * SV_CANVAS_H * 4u;
    assert(sv_validate_canvas(&h, full_sz) == 1);
    assert(sv_validate_canvas(&h, full_sz - 4) == 0);
    h.magic = 0x12345678u;
    assert(sv_validate_canvas(&h, full_sz) == 0);

    uint32_t *fb = (uint32_t *)calloc((size_t)SV_FRAME_W * SV_FRAME_H, 4u);
    uint32_t *src = (uint32_t *)calloc((size_t)SV_CANVAS_W * SV_CANVAS_H, 4u);
    assert(fb && src);
    src[0] = 0xff112233u;
    src[SV_CANVAS_W * SV_CANVAS_H - 1] = 0xffaabbccu;

    /* 2x centered blit */
    sv_blit_2x_centered(fb, SV_FRAME_W, SV_FRAME_H, src, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
    assert(fb[178 * SV_FRAME_W + 320] == 0xff2fd3c8u);
    assert(fb[180 * SV_FRAME_W + 320] == 0xff112233u);
    assert(fb[181 * SV_FRAME_W + 321] == 0xff112233u);
    assert(fb[899 * SV_FRAME_W + 1599] == 0xffaabbccu);
    assert(fb[0] == 0u);

    /* 3x full-screen blit (640x360 -> 1920x1080) */
    memset(fb, 0, (size_t)SV_FRAME_W * SV_FRAME_H * 4u);
    sv_blit_3x_fullscreen(fb, SV_FRAME_W, SV_FRAME_H, src, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
    assert(fb[0 * SV_FRAME_W + 0] == 0xff112233u);
    assert(fb[2 * SV_FRAME_W + 2] == 0xff112233u);
    assert(fb[3 * SV_FRAME_W + 3] == 0u);
    assert(fb[1079 * SV_FRAME_W + 1919] == 0xffaabbccu);
    assert(fb[1077 * SV_FRAME_W + 1917] == 0xffaabbccu);

    /* 3x direct dirty-band rolling half-field blit (top [0..180) + bottom [180..360) == full!) */
    uint32_t *fb_band = (uint32_t *)calloc((size_t)SV_FRAME_W * SV_FRAME_H, 4u);
    assert(fb_band);
    for (int y = 0; y < (int)SV_CANVAS_H; y++) {
        for (int x = 0; x < (int)SV_CANVAS_W; x++) {
            int is_bar = (y >= 16 && (x < 80 || x >= 560));
            src[(size_t)y * SV_CANVAS_W + (size_t)x] = is_bar ? 0xff000000u : (0xff000000u | ((uint32_t)(y * 131 + x * 7) & 0x00ffffffu));
        }
    }
    sv_blit_3x_fullscreen(fb, SV_FRAME_W, SV_FRAME_H, src, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
    uint32_t *surfs[1] = { fb_band };
    sv_blit_3x_direct_rows(surfs, 1, src, 0, 180, 0, 1);
    sv_blit_3x_direct_rows(surfs, 1, src, 180, 360, 0, 1);
    assert(memcmp(fb, fb_band, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);
    /* 4:3 pillarbox-skip pass must leave pillarboxes untouched & match active region bit-exact */
    sv_blit_3x_direct_rows(surfs, 1, src, 0, 180, 1, 0);
    sv_blit_3x_direct_rows(surfs, 1, src, 180, 360, 1, 0);
    assert(memcmp(fb, fb_band, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);

    /* 4-strip quarter-field direct dirty-band blit ([0..90), [90..180), [180..270), [270..360)) */
    memset(fb_band, 0, (size_t)SV_FRAME_W * SV_FRAME_H * 4u);
    for (int k = 0; k < 4; k++)
        sv_blit_3x_direct_rows(surfs, 1, src, k * 90, (k + 1) * 90, 0, 1);
    assert(memcmp(fb, fb_band, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);
    for (int k = 0; k < 4; k++)
        sv_blit_3x_direct_rows(surfs, 1, src, k * 90, (k + 1) * 90, 1, 0);
    assert(memcmp(fb, fb_band, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);

    /* 4:3 side Antenna HUD mask (bit1=LEFT, bit2=RIGHT on y=[112..248)) updates active sidebar only */
    src[180 * SV_CANVAS_W + 20]  = 0xff28f29cu; /* left HUD pixel */
    src[180 * SV_CANVAS_W + 600] = 0xff2ae8ffu; /* right HUD pixel */
    sv_blit_3x_direct_rows(surfs, 1, src, 110, 250, 1 | 2, 0); /* LEFT HUD enabled */
    assert(fb_band[(180 * 3) * SV_FRAME_W + (20 * 3)]  == 0xff28f29cu);
    assert(fb_band[(180 * 3) * SV_FRAME_W + (600 * 3)] == 0xff000000u); /* right bar untouched */
    sv_blit_3x_direct_rows(surfs, 1, src, 110, 250, 1 | 4, 0); /* RIGHT HUD enabled */
    assert(fb_band[(180 * 3) * SV_FRAME_W + (600 * 3)] == 0xff2ae8ffu);
    free(fb_band);

    /* Popup parsing tests */
    sv_popup_t pop;
    assert(sv_parse_popup("SETUP|62|SETTING UP ANALOG RF...|STAGING VOLATILE FIRMWARE (8/12)\n", &pop) == 1);
    assert(pop.active == 1 && pop.kind == SV_POP_SETUP && pop.pct == 62);
    assert(strcmp(pop.line1, "SETTING UP ANALOG RF...") == 0);
    assert(strcmp(pop.line2, "STAGING VOLATILE FIRMWARE (8/12)") == 0);

    assert(sv_parse_popup("REVERT|50|REVERTING TO STOCK DIGITAL RF...|WIPING VOLATILE RF RAM (HW RESET)\n", &pop) == 1);
    assert(pop.active == 1 && pop.kind == SV_POP_REVERT && pop.pct == 50);

    assert(sv_parse_popup("DONE|120|STOCK DIGITAL RF RESTORED|VOLATILE IMAGE CLEARED", &pop) == 1);
    assert(pop.kind == SV_POP_DONE && pop.pct == 100);

    assert(sv_parse_popup("BOGUS|10|NO|NO", &pop) == 0);
    assert(sv_parse_popup("", &pop) == 0);

    /* Popup rendering tests (ensure outside pixels untouched & borders drawn) */
    for (size_t i = 0; i < (size_t)SV_FRAME_W * SV_FRAME_H; i++) fb[i] = 0xff223344u;
    assert(sv_parse_popup("SETUP|65|SETTING UP ANALOG RF...|STAGING VOLATILE FIRMWARE (8/12)", &pop) == 1);
    sv_draw_popup(fb, SV_FRAME_W, SV_FRAME_H, &pop);
    assert(fb[0] == 0xff223344u);
    assert(fb[(SV_POP_Y - 1) * SV_FRAME_W + SV_POP_X] == 0xff223344u);
    assert(fb[SV_POP_Y * SV_FRAME_W + SV_POP_X] == 0xff2fd3c8u); /* cyan SETUP border */
    if (argc >= 2) dump_ppm(argv[1], fb, SV_FRAME_W, SV_FRAME_H);

    for (size_t i = 0; i < (size_t)SV_FRAME_W * SV_FRAME_H; i++) fb[i] = 0xff223344u;
    assert(sv_parse_popup("REVERT|50|REVERTING TO STOCK DIGITAL RF...|WIPING VOLATILE RF RAM (HW RESET)", &pop) == 1);
    sv_draw_popup(fb, SV_FRAME_W, SV_FRAME_H, &pop);
    assert(fb[SV_POP_Y * SV_FRAME_W + SV_POP_X] == 0xffffb830u); /* amber REVERT border */
    if (argc >= 3) dump_ppm(argv[2], fb, SV_FRAME_W, SV_FRAME_H);

    /* Native 1080p DJI G3 Design #4 HUD unpack, customization (side/layout/font/size/color), and composite tests */
    {
        static g3h_cache_t hcache;
        memset(&hcache, 0, sizeof(hcache));
        g3h_params_t hp;
        uint32_t sflags = 1u | 64u | (2u << 8) | (2u << 10) | (3u << 12) | (0u << 15) | (1u << 16);
        uint32_t meta = (2u) | (4u << 2) | (4u << 6) | (1u << 9) | (1u << 10) |
                        (84u << 11) | (1u << 24) | (0u << 26) | G3H_META_VALID_BIT;
        g3h_unpack_params(sflags, meta, 5u, -36, 75, &hp);
        assert(hp.is_4_3 == 1 && hp.hud_side == G3H_SIDE_RIGHT && hp.hud_layout == G3H_LAY_BAR);
        assert(hp.hud_font == G3H_FONT_TACTICAL && hp.hud_size == G3H_SIZE_LARGE && hp.hud_color == G3H_COL_CYAN);
        assert(hp.show_banner == 0 && hp.cvbs_ok == 1 && hp.recording == 1 && hp.dvr_sec == 84u && hp.bat_pct == 75);

        for (size_t i = 0; i < (size_t)SV_FRAME_W * SV_FRAME_H; i++) fb[i] = 0xff223344u;
        for (size_t i = 0; i < (size_t)SV_CANVAS_W * SV_CANVAS_H; i++) src[i] = 0xff223344u;
        g3h_update_cache(&hcache, &hp);
        assert(hcache.main_valid == 1 && hcache.rec_valid == 1);
        assert(hcache.main_w > 450 && hcache.main_w <= 564); /* LARGE scale */
        uint32_t *one[1] = { fb };
        g3h_composite_band(&hcache, one, 1, src, 0, (int)SV_CANVAS_H);
        assert(fb[0] == 0xff223344u);
        int hud_lit = 0, rec_lit = 0;
        for (int y = hcache.main_y; y < hcache.main_y + hcache.main_h; y++)
            for (int x = hcache.main_x; x < hcache.main_x + hcache.main_w; x++)
                if (fb[y * SV_FRAME_W + x] != 0xff223344u) hud_lit++;
        for (int y = hcache.rec_y; y < hcache.rec_y + G3H_REC_H; y++)
            for (int x = hcache.rec_x; x < hcache.rec_x + G3H_REC_W; x++)
                if (fb[y * SV_FRAME_W + x] != 0xff223344u) rec_lit++;
        assert(hud_lit > 3000 && rec_lit > 600);

        /* Verify SIDE MIDDLE (LEFT, 4:3, RETRO PIXEL, XLARGE) stays centered inside left 0..240 pillarbox */
        hp.hud_side = G3H_SIDE_LEFT;
        hp.hud_layout = G3H_LAY_SIDE_MID;
        hp.hud_font = G3H_FONT_RETRO_PX;
        hp.hud_size = G3H_SIZE_XLARGE;
        hp.hud_color = G3H_COL_AMBER;
        hp.recording = 0;
        for (size_t i = 0; i < (size_t)SV_FRAME_W * SV_FRAME_H; i++) fb[i] = 0xff000000u;
        g3h_update_cache(&hcache, &hp);
        assert(hcache.main_valid == 1 && hcache.rec_valid == 0);
        assert(hcache.main_x >= 0 && (hcache.main_x + hcache.main_w) <= 240);
        assert(hcache.main_y >= 340 && (hcache.main_y + hcache.main_h) <= 740); /* middle of side! */
        g3h_composite_band(&hcache, one, 1, src, 0, (int)SV_CANVAS_H);
        assert(fb[540 * SV_FRAME_W + 250] == 0xff000000u); /* video area untouched */

        /* Verify G3 BAR on LEFT places horizontally at bottom-left of 4:3 frame */
        hp.hud_layout = G3H_LAY_BAR;
        hp.hud_font = G3H_FONT_CLEAN_SANS;
        hp.hud_size = G3H_SIZE_SMALL;
        g3h_update_cache(&hcache, &hp);
        assert(hcache.main_valid == 1 && hcache.main_x == 256 && hcache.main_y > 960);

        /* Verify OFF hides both main HUD and REC */
        hp.hud_side = G3H_SIDE_OFF;
        hp.recording = 1;
        g3h_update_cache(&hcache, &hp);
        assert(hcache.main_valid == 0 && hcache.rec_valid == 0);
    }

    /* SHM3 presenter path: scaled direct rows == reference scaler (+ overlay band),
     * band-split invariance, 4:3 pillar skipping, overlay transparency, and black-band probe. */
    {
        static uint32_t nat[640 * 480];
        static uint32_t ovl[SHM3_OVL_W * SHM3_OVL_H];
        uint32_t *ref = (uint32_t *)malloc((size_t)SV_FRAME_W * SV_FRAME_H * 4u);
        uint32_t *out = (uint32_t *)malloc((size_t)SV_FRAME_W * SV_FRAME_H * 4u);
        assert(ref && out);
        for (int i = 0; i < 640 * 480; i++) nat[i] = 0xff000000u | ((uint32_t)i * 2654435761u >> 8);
        memset(ovl, 0, sizeof ovl);
        for (int x = 100; x < 200; x++) ovl[5 * SHM3_OVL_W + x] = 0xffff0000u;
        static sv_scaler_t scl;
        memset(&scl, 0, sizeof scl);
        sdr_scale_setup(&scl.sc, nat, 640, 480, 640, 0, 0, 0, 240, 1440, SV_FRAME_H);
        scl.ovl = ovl;
        scl.epoch = 77u;
        static sdr_scale_cache_t rc;
        sdr_scale_cache_reset(&rc);
        sdr_scale_frame_band(ref, SV_FRAME_W, SV_FRAME_W, SV_FRAME_H, &scl.sc, &rc, 0, SV_FRAME_H);
        for (int oy = 0; oy < 48; oy++)
            for (int x = 0; x < SV_FRAME_W; x++) {
                uint32_t p = ovl[(oy / 3) * SHM3_OVL_W + x / 3];
                if (p >> 24) ref[(size_t)oy * SV_FRAME_W + x] = p;
            }
        uint32_t *one[1] = { out };
        memset(out, 0x11, (size_t)SV_FRAME_W * SV_FRAME_H * 4u);
        sv_blit_3x_direct_rows_hud(one, 1, NULL, 0, (int)SV_CANVAS_H, 1, 1, NULL, &scl);
        assert(memcmp(out, ref, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);
        assert(out[15 * SV_FRAME_W + 300] == 0xffff0000u);
        assert(out[15 * SV_FRAME_W + 900] == ref[15 * SV_FRAME_W + 900] && (out[15 * SV_FRAME_W + 900] >> 24) == 0xffu);
        memset(out, 0x22, (size_t)SV_FRAME_W * SV_FRAME_H * 4u);
        sv_blit_3x_direct_rows_hud(one, 1, NULL, 0, 117, 1, 1, NULL, &scl);
        sv_blit_3x_direct_rows_hud(one, 1, NULL, 117, 240, 1, 1, NULL, &scl);
        sv_blit_3x_direct_rows_hud(one, 1, NULL, 240, (int)SV_CANVAS_H, 1, 1, NULL, &scl);
        assert(memcmp(out, ref, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);
        memset(out, 0x33, (size_t)SV_FRAME_W * SV_FRAME_H * 4u);
        sv_blit_3x_direct_rows_hud(one, 1, NULL, 0, (int)SV_CANVAS_H, 1, 0, NULL, &scl);
        assert(out[100 * SV_FRAME_W + 10] == 0x33333333u && out[100 * SV_FRAME_W + 1900] == 0x33333333u);
        assert(out[10 * SV_FRAME_W + 10] == ref[10 * SV_FRAME_W + 10]);
        assert(out[100 * SV_FRAME_W + 960] == ref[100 * SV_FRAME_W + 960]);
        for (int i = 0; i < 640 * 480; i++) nat[i] ^= 0x00ffffffu;
        scl.epoch = 78u;
        sdr_scale_cache_reset(&rc);
        sdr_scale_frame_band(ref, SV_FRAME_W, SV_FRAME_W, SV_FRAME_H, &scl.sc, &rc, 48, SV_FRAME_H);
        sv_blit_3x_direct_rows_hud(one, 1, NULL, 16, (int)SV_CANVAS_H, 1, 1, NULL, &scl);
        assert(memcmp(out + 48 * SV_FRAME_W, ref + 48 * SV_FRAME_W, (size_t)SV_FRAME_W * (SV_FRAME_H - 48) * 4u) == 0);
        for (int i = 0; i < 640 * 480; i++) nat[i] |= 0xff606060u;
        sv_blit_3x_direct_rows_hud(one, 1, NULL, 0, (int)SV_CANVAS_H, 1, 1, NULL, &scl);
        unsigned long b0 = g_blk_ev[1];
        sv_black_probe(out, &scl, 1);
        assert(g_blk_ev[1] == b0);
        memset(out + (size_t)400 * SV_FRAME_W, 0, (size_t)SV_FRAME_W * 200u * 4u);
        sv_black_probe(out, &scl, 1);
        assert(g_blk_ev[1] == b0 + 1UL);
        sv_blit_3x_direct_rows_hud(one, 1, NULL, 0, (int)SV_CANVAS_H, 1, 1, NULL, &scl);
        memset(out + (size_t)400 * SV_FRAME_W, 0, (size_t)SV_FRAME_W * 24u * 4u);
        sv_black_probe(out, &scl, 1);
        assert(g_blk_ev[1] == b0 + 1UL);
        free(out);
        free(ref);
        printf("  SHM3 scaled presenter rows OK\n");
        printf("  black-band probe OK\n");
    }

    {   /* HYBRID: YUV source rows (SHM3_FMT_YUV) convert exactly like a reference BT.709 decode and scale like
         * the same picture handed over as ARGB */
        enum { YW = 646 };                                  /* 40 x 16 vector px + 6 scalar tail */
        uint8_t row[2 * YW];
        uint32_t got[YW];
        unsigned seed = 1;
        for (int i = 0; i < 2 * YW; i++) { seed = seed * 1103515245u + 12345u; row[i] = (uint8_t)(seed >> 16); }
        row[0] = 235; row[YW] = 128; row[YW + YW / 2] = 128;  /* px 0, 1: white */
        row[2] = 16;  row[YW + 1] = 128; row[YW + YW / 2 + 1] = 128;  /* px 2: black */
        sdr_scale_yuv_row(row, YW, got);
        int worst = 0;
        for (int x = 0; x < YW; x++) {
            double y = 1.164 * (row[x] - 16), u = row[YW + x / 2] - 128, v = row[YW + YW / 2 + x / 2] - 128;
            double want[3] = { y + 1.793 * v, y - 0.213 * u - 0.533 * v, y + 2.112 * u };
            for (int c = 0; c < 3; c++) {
                int w = (int)(want[c] < 0 ? 0 : want[c] > 255 ? 255 : want[c] + 0.5);
                int g = (int)((got[x] >> (16 - 8 * c)) & 255u), e = abs(g - w);
                if (e > worst) worst = e;
            }
            assert((got[x] >> 24) == 255u);
        }
        assert(worst <= 3);
        assert((got[0] & 0xffffffu) == 0xffffffu && (got[2] & 0xffffffu) == 0u);

        uint32_t *yuv = (uint32_t *)calloc((size_t)640 * 240, 4u), *argb = (uint32_t *)calloc((size_t)640 * 240, 4u);
        uint32_t *o1 = (uint32_t *)malloc((size_t)SV_FRAME_W * SV_FRAME_H * 4u), *o2 = (uint32_t *)malloc((size_t)SV_FRAME_W * SV_FRAME_H * 4u);
        assert(yuv && argb && o1 && o2);
        for (int y = 0; y < 240; y++) {
            uint8_t *r = (uint8_t *)yuv + (size_t)y * 1280u;   /* stride 640 px -> 1280 B pitch */
            for (int x = 0; x < 1280; x++) { seed = seed * 1103515245u + 12345u; r[x] = (uint8_t)(16 + (seed >> 16) % 220); }
            sdr_scale_yuv_row(r, 640, argb + (size_t)y * 640u);
        }
        sdr_scale_t s1, s2;
        sdr_scale_cache_t c1, c2;
        memset(&s1, 0, sizeof s1); memset(&s2, 0, sizeof s2);
        sdr_scale_cache_reset(&c1); sdr_scale_cache_reset(&c2);
        sdr_scale_setup(&s1, yuv, 640, 240, 640, 1, 1, 0, 240, 1440, 1080);
        sdr_scale_set_yuv(&s1, 1);
        sdr_scale_setup(&s2, argb, 640, 240, 640, 1, 1, 0, 240, 1440, 1080);
        sdr_scale_frame_band(o1, SV_FRAME_W, SV_FRAME_W, SV_FRAME_H, &s1, &c1, 0, SV_FRAME_H);
        sdr_scale_frame_band(o2, SV_FRAME_W, SV_FRAME_W, SV_FRAME_H, &s2, &c2, 0, SV_FRAME_H);
        assert(memcmp(o1, o2, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);
        free(yuv); free(argb); free(o1); free(o2);
        printf("  YUV source rows OK (worst %d levels vs BT.709 reference)\n", worst);
    }

    free(src);
    free(fb);
    printf("sdr-view host test: PASS\n");
    return 0;
}
