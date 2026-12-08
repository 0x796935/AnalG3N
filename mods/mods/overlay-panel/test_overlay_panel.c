/* Host test for the overlay-panel pure logic (x86-64, no device).
 *
 * Covers: config defaults/parse/clamp, /proc/self/maps parsing, panel draw
 * into a real 1920x1080 buffer, backup/restore, and the render-health hash.
 *
 * Usage:
 *   test_overlay_panel              run the assertions
 *   test_overlay_panel --parse FILE print the parsed config (round-trip check)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#define ODJI_OVERLAY_TEST 1
#include "overlay_panel.c"

static uint32_t *new_frame(void)
{
    size_t n = (size_t)OVR_FRAME_W * OVR_FRAME_H;
    uint32_t *fb = malloc(n * sizeof(uint32_t));
    assert(fb);
    for (size_t i = 0; i < n; i++) fb[i] = 0xDEADBEEFu;
    return fb;
}

static void test_defaults(void)
{
    ovr_config_t c;
    ovr_config_defaults(&c);
    assert(c.x == 560 && c.y == 360 && c.w == 800 && c.h == 340);
    assert(!strcmp(c.mode, "BENCH"));
    assert(c.bitrate_kbps == 0);
}

static void test_parse(void)
{
    ovr_config_t c;
    ovr_config_defaults(&c);
    const char *text =
        "# overlay panel\n"
        "; second comment style\n"
        "x=100\n"
        "  y = 120 \n"
        "w=700\n"
        "h=300\n"
        "mode = BENCH-2\n"
        "bitrate=30000\n"
        "bogus=1\n";
    int keys = ovr_config_parse(text, &c);
    assert(keys == 6);
    assert(c.x == 100 && c.y == 120 && c.w == 700 && c.h == 300);
    assert(!strcmp(c.mode, "BENCH-2"));
    assert(c.bitrate_kbps == 30000);

    /* clamping: oversized and negative values are pulled into the frame */
    ovr_config_defaults(&c);
    c.x = 5000; c.y = -10; c.w = 99999; c.h = 99999;
    ovr_config_clamp(&c);
    assert(c.w == OVR_FRAME_W && c.h == OVR_FRAME_H);
    assert(c.x == 0 && c.y == 0);

    ovr_config_defaults(&c);
    c.w = 10; c.h = 10;
    ovr_config_clamp(&c);
    assert(c.w == 240 && c.h == 120);
}

static void test_maps(void)
{
    /* 0x7e9000 = 8294400 = 1920*1080*4 */
    const char *maps =
        "7f0000000000-7f0000001000 r--p 00000000 00:00 0 /system/lib64/libc.so\n"
        "7f1000000000-7f10007e9000 rw-s 00000000 00:0e 11 /dmabuf:surf0\n"
        "7f2000000000-7f20007e9000 rw-s 00000000 00:0e 12 /anon\n"
        "7f3000000000-7f3000100000 rw-s 00000000 00:0e 13 /dmabuf:small\n"
        "7f4000000000-7f40007e9000 rw-s 00000000 00:0e 14 /dmabuf:surf1\n";
    unsigned long out[OVR_MAX_SURF];
    int n = ovr_maps_find(maps, out, OVR_MAX_SURF);
    assert(n == 2);
    assert(out[0] == 0x7f1000000000ul);
    assert(out[1] == 0x7f4000000000ul);
}

static void test_draw_and_restore(void)
{
    ovr_config_t c;
    ovr_config_defaults(&c);
    ovr_state_t st;
    memset(&st, 0, sizeof st);
    st.frames = 7;
    st.surfaces = 2;
    st.render_live = 1;
    st.uptime_s = 42;
    st.detail = -1;

    uint32_t *fb = new_frame();
    uint32_t *backup = malloc((size_t)c.w * c.h * sizeof(uint32_t));
    assert(backup);
    ovr_panel_backup(fb, OVR_FRAME_W, &c, backup);

    ovr_panel_draw(fb, OVR_FRAME_W, &c, &st);

    /* border + background + untouched outside */
    assert(fb[(long)c.y * OVR_FRAME_W + c.x] == OVR_C_BORDER);
    assert(fb[(long)(c.y + 2) * OVR_FRAME_W + (c.x + 2)] == OVR_C_BORDER);
    assert(fb[(long)(c.y + 50) * OVR_FRAME_W + (c.x + 50)] == OVR_C_BG);
    assert(fb[(long)(c.y - 1) * OVR_FRAME_W + (c.x - 1)] == 0xDEADBEEFu);

    /* some text pixel must differ from the panel background */
    int text_px = 0;
    for (int y = c.y + 20; y < c.y + 56 && !text_px; y++)
        for (int x = c.x + 30; x < c.x + 400; x++)
            if (fb[(long)y * OVR_FRAME_W + x] == OVR_C_TEXT) { text_px = 1; break; }
    assert(text_px);

    /* restore must reproduce the original pixels exactly */
    ovr_panel_restore(fb, OVR_FRAME_W, &c, backup);
    for (int y = 0; y < c.h; y++)
        for (int x = 0; x < c.w; x++)
            assert(fb[(long)(c.y + y) * OVR_FRAME_W + (c.x + x)] == 0xDEADBEEFu);

    free(backup);
    free(fb);
}

static void test_nav(void)
{
    ovr_state_t st;
    memset(&st, 0, sizeof st);
    st.detail = -1;

    /* vertical is inverted on this unit: 103 = physical down, 108 = physical up;
     * left/right keep their original direction. */
    assert(ovr_nav(&st, 103) == 0 && st.sel == 1);
    assert(ovr_nav(&st, 106) == 0 && st.sel == 2);
    assert(ovr_nav(&st, 103) == 0 && st.sel == 3);
    assert(ovr_nav(&st, 103) == 0 && st.sel == 0);
    assert(ovr_nav(&st, 108) == 0 && st.sel == 3);
    assert(ovr_nav(&st, 105) == 0 && st.sel == 2);

    /* center opens the selected page; back returns to the list */
    st.sel = 1;
    assert(ovr_nav(&st, 28) == 0 && st.detail == 1);
    assert(ovr_nav(&st, 158) == 0 && st.detail == -1);

    /* CLOSE row closes, and BACK from the list closes */
    st.sel = 3;
    assert(ovr_nav(&st, 28) == 1);
    st.detail = -1;
    assert(ovr_nav(&st, 158) == 1);

    /* up/down do not change the selection while a detail page is open */
    st.detail = 0;
    st.sel = 1;
    assert(ovr_nav(&st, 103) == 0 && st.sel == 1);
    assert(ovr_nav(&st, 108) == 0 && st.sel == 1);
}

static void test_draw_states(void)
{
    ovr_config_t c;
    ovr_config_defaults(&c);
    ovr_state_t st;
    memset(&st, 0, sizeof st);
    st.detail = -1;
    st.sel = 1;

    uint32_t *fb = new_frame();
    ovr_panel_draw(fb, OVR_FRAME_W, &c, &st);

    /* selected row highlight bar (fill colour at x+12, first row + 46) */
    assert(fb[(long)(c.y + 82 + 46 - 8 + 10) * OVR_FRAME_W + (c.x + 20)] ==
           0xFF3A2350u);
    /* an unselected row is plain background */
    assert(fb[(long)(c.y + 82 - 8 + 10) * OVR_FRAME_W + (c.x + 20)] == OVR_C_BG);

    /* detail pages render text */
    for (int page = 0; page < 3; page++) {
        st.detail = page;
        ovr_panel_draw(fb, OVR_FRAME_W, &c, &st);
        int text = 0;
        for (int y = c.y + 70; y < c.y + 200 && !text; y++)
            for (int x = c.x + 20; x < c.x + 500; x++)
                if (fb[(long)y * OVR_FRAME_W + x] == OVR_C_TEXT) { text = 1; break; }
        assert(text);
    }
    free(fb);
}

static void test_health_hash(void)
{
    ovr_config_t c;
    ovr_config_defaults(&c);
    uint32_t *fb = new_frame();

    unsigned h0 = ovr_sample_hash(fb, OVR_FRAME_W, &c);

    /* a pixel inside the panel is skipped: no change */
    fb[(long)(c.y + 60) * OVR_FRAME_W + (c.x + 60)] = 0x11223344u;
    assert(ovr_sample_hash(fb, OVR_FRAME_W, &c) == h0);

    /* a pixel at a sampled point outside the panel changes the hash */
    fb[(long)60 * OVR_FRAME_W + 120] = 0x55667788u;
    assert(ovr_sample_hash(fb, OVR_FRAME_W, &c) != h0);

    free(fb);
}

static void test_settings(void)
{
    ovr_config_t c;
    ovr_config_defaults(&c);
    ovr_state_t st;
    memset(&st, 0, sizeof st);
    st.detail = 0;
    st.settings = 1;

    int w0 = c.w;
    assert(ovr_settings_nav(&c, &st, 106) == 0 && c.w == w0 + 80);
    assert(ovr_settings_nav(&c, &st, 105) == 0 && c.w == w0);

    st.settings_sel = 1;
    int h0 = c.h;
    assert(ovr_settings_nav(&c, &st, 106) == 0 && c.h == h0 + 40);

    st.settings_sel = 2;
    assert(strcmp(c.mode, "BENCH") == 0);
    assert(ovr_settings_nav(&c, &st, 106) == 0 && strcmp(c.mode, "PC") == 0);
    assert(ovr_settings_nav(&c, &st, 105) == 0 && strcmp(c.mode, "BENCH") == 0);

    st.settings_sel = 3;
    assert(ovr_settings_nav(&c, &st, 106) == 0 && c.bitrate_kbps == 5000);
    assert(ovr_settings_nav(&c, &st, 105) == 0 && c.bitrate_kbps == 0);

    st.settings_saved = 0;
    assert(ovr_settings_nav(&c, &st, 28) == 0 && st.settings_saved == 1);
    assert(ovr_settings_nav(&c, &st, 158) == 0 && st.settings == 0);

    /* width clamp: cannot go below 240 */
    c.w = 240;
    st.settings_sel = 0;
    assert(ovr_settings_nav(&c, &st, 105) == 0 && c.w == 240);

    /* draw the settings page without crashing */
    uint32_t *fb = new_frame();
    ovr_state_t ds;
    memset(&ds, 0, sizeof ds);
    ds.detail = 0;
    ds.settings = 1;
    ovr_config_defaults(&c);
    ovr_panel_draw(fb, OVR_FRAME_W, &c, &ds);
    free(fb);
}

static void test_parse_file(const char *path)
{
    ovr_config_t c;
    ovr_config_load(path, &c);
    printf("x=%d y=%d w=%d h=%d mode=%s bitrate=%d\n",
           c.x, c.y, c.w, c.h, c.mode, c.bitrate_kbps);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--parse")) {
        test_parse_file(argv[2]);
        return 0;
    }
    test_defaults();
    test_parse();
    test_maps();
    test_draw_and_restore();
    test_nav();
    test_settings();
    test_draw_states();
    test_health_hash();
    printf("test_overlay_panel: OK (nav + settings)\n");
    return 0;
}
