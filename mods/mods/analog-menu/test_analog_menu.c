/* Host test for the analog-menu logic + renderer (x86-64, no device).
 *
 *   ./test_analog_menu
 *   ./test_analog_menu --render OUT.ppm [theme.json] [blade 0-2] [tab] [mode 0|1] [page 0=menu,1=channel,2=stats,3=pending,4=right,5=nolink]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define ODJI_ANALOG_TEST 1
#include "analog_menu.c"

static int fails;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

static void init_ui(am_ui_t *ui)
{
    memset(ui, 0, sizeof *ui);
    ui->blade = 0;
    ui->tab[0] = ui->tab[1] = ui->tab[2] = 0;
    ui->row[0] = ui->row[1] = ui->row[2] = 0;
}

static void preview(int argc, char **argv)
{
    const char *out = argc > 2 ? argv[2] : "/tmp/analog_preview.ppm";
    const char *theme_path = argc > 3 ? argv[3] : NULL;
    int blade = argc > 4 ? atoi(argv[4]) : 1;
    int tab = argc > 5 ? atoi(argv[5]) : 0;
    int mode = argc > 6 ? atoi(argv[6]) : 1;
    int page = argc > 7 ? atoi(argv[7]) : 0;

    am_theme_t t;
    am_settings_t s;
    am_status_t st;
    am_ui_t ui;
    am_theme_defaults(&t);
    if (theme_path) {
        char json[8192];
        FILE *f = fopen(theme_path, "rb");
        if (f) {
            size_t n = fread(json, 1, sizeof json - 1, f);
            json[n] = 0;
            fclose(f);
            am_theme_parse(json, &t);
        }
    }
    am_settings_defaults(&s);
    s.mode = mode ? 1 : 0;
    s.band = 4;
    s.channel = 2;
    s.freq_mhz = AM_BAND_FREQ[4][2];
    snprintf(s.theme, sizeof s.theme, "%s", t.name);
    am_status_defaults(&st);
    st.link = 1;
    st.signal_db = -58;
    st.temp_c = 41;
    st.frames = 12345;
    st.uptime_s = 3600;
    snprintf(st.die, sizeof st.die, "1020");
    snprintf(st.air_model, sizeof st.air_model, "P1 AIR");
    snprintf(st.air_sw, sizeof st.air_sw, "01.00.0800");
    snprintf(st.scan_mask, sizeof st.scan_mask, "000000ff0f000000000000");
    init_ui(&ui);
    ui.blade = am_clampi(blade, 0, 2);
    ui.tab[ui.blade] = am_clampi(tab, 0, am_tab_count(ui.blade) - 1);
    ui.row[ui.blade] = 0;
    if (page == 1) ui.channel_panel = 1;
    if (page == 2) ui.stats = 1;
    if (page == 3) {
        ui.pending = 1;
        ui.editing = 1;
        ui.backup = s;
        ui.backup.mode = 0;
        s.mode = 1;
    }
    if (page == 4) s.menu_side = 1;
    if (page == 5) st.link = 0;   /* no-link rendering */
    if (page == 1) { ui.chan_band = s.band; ui.chan_ch = s.channel; }

    uint32_t *fb = calloc((size_t)AM_FRAME_W * AM_FRAME_H, sizeof(uint32_t));
    if (!fb) exit(2);
    for (int y = 0; y < AM_FRAME_H; y++)
        for (int x = 0; x < AM_FRAME_W; x++) {
            int r = 12 + y * 18 / AM_FRAME_H;
            int g = 16 + y * 22 / AM_FRAME_H;
            int b = 22 + y * 26 / AM_FRAME_H;
            fb[(long)y * AM_FRAME_W + x] = 0xFF000000u |
                (uint32_t)(r << 16) | (uint32_t)(g << 8) | (uint32_t)b;
        }
    am_image_t bg;
    int have_bg = 0;
    if (theme_path && t.bg_image[0]) {
        char ip[512];
        const char *slash = strrchr(theme_path, '/');
        int dl = slash ? (int)(slash - theme_path) : 0;
        snprintf(ip, sizeof ip, "%.*s/%s", dl, theme_path, t.bg_image);
        have_bg = am_ppm_load(ip, &bg) == 0;
    }
    am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, have_bg ? &bg : NULL, 1000);
    FILE *o = fopen(out, "wb");
    if (!o) exit(2);
    fprintf(o, "P6\n%d %d\n255\n", AM_FRAME_W, AM_FRAME_H);
    for (long i = 0; i < (long)AM_FRAME_W * AM_FRAME_H; i++) {
        uint32_t c = fb[i];
        fputc((int)((c >> 16) & 0xff), o);
        fputc((int)((c >> 8) & 0xff), o);
        fputc((int)(c & 0xff), o);
    }
    fclose(o);
    if (have_bg) am_image_free(&bg);
    free(fb);
    printf("rendered %s (blade=%d tab=%d mode=%d page=%d theme=%s)\n",
           out, ui.blade, ui.tab[ui.blade], s.mode, page, t.name);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--render")) {
        preview(argc, argv);
        return 0;
    }

    /* ---- theme: role keys + legacy fallbacks ---- */
    am_theme_t t;
    const char *json =
        "{\"name\":\"Test\",\"text\":\"#ffffff\",\"data\":\"#00ff00\","
        "\"accent\":\"#ff8800\",\"ground\":\"#112233\",\"quiet\":\"#445566\","
        "\"border\":\"#aabbcc\",\"line\":\"#010203\","
        "\"panel\":{\"x\":10,\"y\":20,\"w\":900,\"h\":700},\"font_scale\":3}";
    am_theme_parse(json, &t);
    CHECK(!strcmp(t.name, "Test"), "theme name");
    CHECK(t.text == 0xFFFFFFFFu, "text role");
    CHECK(t.data == 0xFF00FF00u, "data role");
    CHECK(t.accent == 0xFFFF8800u, "accent role");
    CHECK(t.ground == 0xFF112233u, "ground role");
    CHECK(t.quiet == 0xFF445566u, "quiet role");
    CHECK(t.border == 0xFFAABBCCu, "border");
    CHECK(t.line == 0xFF010203u, "line");
    CHECK(t.panel.x == 10 && t.panel.y == 20 &&
          t.panel.w == 900 && t.panel.h == 700, "panel");
    CHECK(t.font_scale == 3, "font scale");

    const char *legacy =
        "{\"bg\":\"#112233\",\"dim\":\"#445566\",\"accent\":\"#778899\","
        "\"accent2\":\"#aabbcc\"}";
    am_theme_parse(legacy, &t);
    CHECK(t.ground == 0xFF112233u, "legacy bg -> ground");
    CHECK(t.quiet == 0xFF445566u, "legacy dim -> quiet");
    CHECK(t.data == 0xFF778899u, "legacy accent -> data");
    CHECK(t.accent == 0xFFAABBCCu, "legacy accent2 -> accent");

    /* ---- settings round-trip ---- */
    am_settings_t s, s2;
    am_settings_defaults(&s);
    s.mode = 1;
    s.band = 4;
    s.channel = 2;
    s.freq_mhz = 5806;
    s.fine_tune = -2;
    s.standard = 2;
    s.banner = 2;
    s.signal_readout = 1;
    s.menu_side = 1;
    s.startup = 1;
    s.theme_idx = 3;
    snprintf(s.theme, sizeof s.theme, "kestrel");
    s.brightness = -15;
    s.contrast = 120;
    s.aspect = 2;
    s.antenna = 8;
    s.route = 4;
    s.gain = 7;
    char conf[1024];
    am_settings_format(conf, sizeof conf, &s);
    am_settings_parse(conf, &s2);
    CHECK(s2.mode == 1 && s2.band == 4 && s2.channel == 2 &&
          s2.freq_mhz == 5806 && s2.fine_tune == -2, "settings numeric");
    CHECK(s2.standard == 2 && s2.banner == 2 && s2.signal_readout == 1 &&
          s2.menu_side == 1 && s2.startup == 1, "settings enums");
    CHECK(!strcmp(s2.theme, "kestrel") && s2.theme_idx == 3, "theme persist");
    CHECK(s2.brightness == -15 && s2.contrast == 120 && s2.aspect == 2 &&
          s2.antenna == 8 && s2.route == 4 && s2.gain == 7, "settings values");
    am_settings_parse("antenna=99\nroute=99\n", &s2);
    CHECK(s2.antenna == 8 && s2.route == 4, "antenna/route clamp");
    am_settings_parse("dvr_quality=5\n", &s2);
    CHECK(s2.dvr_quality == 6, "dvr quality snaps to 4/6/8");

    /* ---- sounds + background settings ---- */
    s.sounds = 2;
    snprintf(s.bg_home, sizeof s.bg_home, "aurora.jpg");
    snprintf(s.bg_idle, sizeof s.bg_idle, "idle-aurora.jpg");
    am_settings_format(conf, sizeof conf, &s);
    am_settings_parse(conf, &s2);
    CHECK(s2.sounds == 2, "sounds persist");
    CHECK(!strcmp(s2.bg_home, "aurora.jpg") &&
          !strcmp(s2.bg_idle, "idle-aurora.jpg"), "background names persist");
    am_settings_parse("sounds=9\nbg_home=../x\nbg_idle=a/b\n", &s2);
    CHECK(s2.sounds == 2, "sounds clamps to 0..2");
    CHECK(!strcmp(s2.bg_home, "stock") && !strcmp(s2.bg_idle, "stock"),
          "unsafe background names rejected");
    CHECK(am_bg_name_ok("stock") && am_bg_name_ok("aurora.jpg"), "bg name ok");
    CHECK(!am_bg_name_ok("") && !am_bg_name_ok("a/b") &&
          !am_bg_name_ok("../x"), "bg name rejected");

    am_settings_defaults(&s);
    snprintf(g_bg_home_names[0], 64, "aurora.jpg");
    snprintf(g_bg_home_names[1], 64, "stars.jpg");
    g_bg_home_count = 2;
    snprintf(s.bg_home, sizeof s.bg_home, "stock");
    am_cycle_bg(s.bg_home, g_bg_home_names, g_bg_home_count, 1);
    CHECK(!strcmp(s.bg_home, "aurora.jpg"), "bg cycle stock -> first");
    am_cycle_bg(s.bg_home, g_bg_home_names, g_bg_home_count, 1);
    CHECK(!strcmp(s.bg_home, "stars.jpg"), "bg cycle next");
    am_cycle_bg(s.bg_home, g_bg_home_names, g_bg_home_count, 1);
    CHECK(!strcmp(s.bg_home, "stock"), "bg cycle wraps to stock");
    am_cycle_bg(s.bg_home, g_bg_home_names, g_bg_home_count, -1);
    CHECK(!strcmp(s.bg_home, "stars.jpg"), "bg cycle backwards wraps");

    /* ---- status ---- */
    am_status_t st;
    am_status_defaults(&st);
    am_status_parse("link=1\narmed=0\nsignal_db=-61\ntemp_c=42\n"
                    "frames=999\nuptime_s=12\ndie=1020\n"
                    "air_model=P1 AIR\nair_sw=01.00\ndev=x\n", &st);
    CHECK(st.link == 1 && st.armed == 0 && st.signal_db == -61, "status link");
    CHECK(st.temp_c == 42 && st.frames == 999 && st.uptime_s == 12, "status num");
    CHECK(!strcmp(st.die, "1020") && !strcmp(st.air_model, "P1 AIR"), "status str");
    /* partial / mid-write status keeps the last good interlock state */
    st.armed = 1;
    st.link = 1;
    am_status_parse("signal_db=-60\n", &st);
    CHECK(st.armed == 1 && st.link == 1 && st.signal_db == -60,
          "partial status merges");
    am_status_parse("", &st);
    CHECK(st.armed == 1 && st.signal_db == -60, "empty status ignored");
    am_status_parse("air_link=9\nlink=1\n", &st);
    CHECK(st.link == 1, "status key anchored at line start");
    am_status_parse("recording=1\n", &st);
    CHECK(st.recording == 1, "recording status");

    /* ---- navigation: blade bar / tabs / rows ---- */
    am_ui_t ui;
    am_settings_defaults(&s);
    am_status_defaults(&st);
    st.link = 0;
    st.armed = 0;
    init_ui(&ui);
    CHECK(ui.blade == 0 && ui.row[0] == 0, "initial");
    /* right at row 0 -> tab 1 (GOGGLE DVR) */
    am_input(&ui, &s, &st, 106, 1000, 6);
    CHECK(ui.tab[0] == 1, "right cycles tab");
    /* up at row 0 -> blade bar */
    am_input(&ui, &s, &st, 108, 1000, 6);
    CHECK(ui.row[0] == -1, "up reaches blade bar");
    /* right at blade bar -> ANALOG blade */
    am_input(&ui, &s, &st, 106, 1000, 6);
    CHECK(ui.blade == 1 && ui.row[1] == -1, "blade cycle");
    /* down -> first row */
    am_input(&ui, &s, &st, 103, 1000, 6);
    CHECK(ui.row[1] == 0, "down enters rows");

    /* ---- pending + back restore ---- */
    /* ANALOG CHANNEL row 0 = MODE; edit, change, back -> restored */
    am_input(&ui, &s, &st, 28, 1000, 6);
    CHECK(ui.editing == 1, "center starts edit");
    am_input(&ui, &s, &st, 106, 1000, 6);
    CHECK(s.mode == 1 && ui.pending == 1, "right changes mode + pending");
    am_input(&ui, &s, &st, 158, 1000, 6);
    CHECK(s.mode == 0 && ui.editing == 0 && ui.pending == 0,
          "back restores pending change");

    /* ---- menu side moves the panel; BACK restores the side ---- */
    init_ui(&ui);
    s.menu_side = 0;
    am_theme_defaults(&t);
    am_rect_t lft = am_effective_panel(&t, &s);
    s.menu_side = 1;
    am_rect_t rgt = am_effective_panel(&t, &s);
    CHECK(lft.x == 60, "left panel x");
    CHECK(rgt.x == AM_FRAME_W - rgt.w - 60 && !am_same_rect(&lft, &rgt),
          "right panel x");
    /* a moddable theme cannot push the panel outside the frame */
    am_theme_defaults(&t);
    t.panel.w = AM_FRAME_W;
    t.panel.h = AM_FRAME_H;
    t.panel.y = 5000;
    s.menu_side = 0;
    am_rect_t wide = am_effective_panel(&t, &s);
    CHECK(wide.x == 0 && wide.y == 0 && wide.w == AM_FRAME_W &&
          wide.h == AM_FRAME_H, "wide panel clamped inside frame");
    s.menu_side = 1;
    wide = am_effective_panel(&t, &s);
    CHECK(wide.x == 0 && wide.w == AM_FRAME_W, "wide panel right clamped");
    s.menu_side = 0;
    s.menu_side = 0;
    ui.row[0] = 1; /* MENU SIDE */
    am_input(&ui, &s, &st, 28, 1500, 6);   /* edit */
    int mr = am_input(&ui, &s, &st, 106, 1500, 6);
    CHECK(mr == 0 && s.menu_side == 1 && ui.pending == 1,
          "menu side toggles live");
    am_input(&ui, &s, &st, 158, 1500, 6);  /* back */
    CHECK(s.menu_side == 0, "menu side undone");

    /* ---- theme picker applies on OK; BACK cancels ---- */
    init_ui(&ui);
    s.theme_idx = 2;
    ui.row[0] = 0; /* THEME */
    int tr = am_input(&ui, &s, &st, 28, 1600, 6);   /* open picker */
    CHECK(tr == 0 && ui.theme_page && ui.theme_sel == 2,
          "theme picker opens");
    tr = am_input(&ui, &s, &st, 103, 1600, 6);      /* next */
    CHECK(tr == 0 && ui.theme_sel == 3, "theme picker moves");
    tr = am_input(&ui, &s, &st, 28, 1600, 6);       /* apply */
    CHECK(tr == 3 && s.theme_idx == 3 && !ui.theme_page,
          "theme picker applies");
    init_ui(&ui);
    s.theme_idx = 2;
    ui.row[0] = 0;
    am_input(&ui, &s, &st, 28, 1600, 6);
    am_input(&ui, &s, &st, 103, 1600, 6);
    tr = am_input(&ui, &s, &st, 158, 1600, 6);
    CHECK(tr == 0 && !ui.theme_page && s.theme_idx == 2,
          "theme picker cancel");

    /* ---- sounds + background rows set their writer flags ---- */
    init_ui(&ui);
    s.sounds = 0;
    ui.row[0] = 3; /* GOGGLE DISPLAY / SOUNDS */
    CHECK(am_input(&ui, &s, &st, 28, 1700, 6) == 0 && ui.editing,
          "sounds starts edit");
    CHECK(am_input(&ui, &s, &st, 106, 1700, 6) == 0 && s.sounds == 1,
          "sounds cycles");
    CHECK(ui.snd_dirty == 1, "sounds marks dirty");
    CHECK(am_input(&ui, &s, &st, 28, 1700, 6) == 3, "sounds applies");

    init_ui(&ui);
    snprintf(s.bg_home, sizeof s.bg_home, "stock");
    snprintf(g_bg_home_names[0], 64, "aurora.jpg");
    g_bg_home_count = 1;
    ui.row[0] = 4; /* GOGGLE DISPLAY / BACKGROUND */
    am_input(&ui, &s, &st, 28, 1800, 6);
    am_input(&ui, &s, &st, 106, 1800, 6);
    CHECK(!strcmp(s.bg_home, "aurora.jpg") && ui.bg_dirty == 1,
          "background cycles and marks dirty");
    CHECK(am_input(&ui, &s, &st, 28, 1800, 6) == 3, "background applies");

    /* ---- armed interlock ---- */
    init_ui(&ui);
    ui.blade = 1;
    ui.row[1] = 0; /* ANALOG CHANNEL / MODE */
    st.armed = 1;
    am_input(&ui, &s, &st, 28, 2000, 6);   /* edit MODE */
    am_input(&ui, &s, &st, 106, 2000, 6);  /* try analog */
    CHECK(s.mode == 0, "armed refuses analog");
    CHECK(strstr(ui.toast, "REFUSED") != NULL, "armed toast");
    CHECK(ui.trial == 0, "armed refusal clears trial");
    am_input(&ui, &s, &st, 158, 2000, 6);
    st.armed = 0;

    /* ---- trial: apply analog, then expire -> revert ---- */
    am_input(&ui, &s, &st, 28, 3000, 6);
    am_input(&ui, &s, &st, 106, 3000, 6);
    CHECK(s.mode == 1 && ui.trial == 1, "trial started");
    am_input(&ui, &s, &st, 28, 3000, 6);   /* keep */
    CHECK(ui.editing == 0 && ui.trial == 1, "trial applies");
    am_input(&ui, &s, &st, 158, 20000, 6); /* expiry */
    CHECK(s.mode == 0 && ui.trial == 0, "trial expires and reverts");

    /* ---- a second edit during the trial must not defeat the revert ---- */
    init_ui(&ui);
    ui.blade = 1;
    ui.row[1] = 0; /* MODE */
    st.armed = 0;
    am_input(&ui, &s, &st, 28, 4000, 6);   /* edit */
    am_input(&ui, &s, &st, 106, 4000, 6);  /* analog -> trial */
    am_input(&ui, &s, &st, 28, 4000, 6);   /* keep */
    CHECK(s.mode == 1 && ui.trial == 1, "trial kept");
    ui.tab[1] = 1;
    ui.row[1] = 0; /* PICTURE / BRIGHT */
    am_input(&ui, &s, &st, 28, 4100, 6);
    am_input(&ui, &s, &st, 106, 4100, 6);
    am_input(&ui, &s, &st, 28, 4100, 6);
    CHECK(ui.trial == 1, "trial survives another edit");
    am_input(&ui, &s, &st, 158, 20000, 6);
    CHECK(s.mode == 0 && ui.trial == 0,
          "trial expiry still reverts mode");

    /* ---- channel panel ---- */
    init_ui(&ui);
    ui.channel_panel = 1;
    ui.chan_band = 4;
    ui.chan_ch = 2;
    am_input(&ui, &s, &st, 28, 21000, 6);
    CHECK(s.band == 4 && s.channel == 2 &&
          s.freq_mhz == AM_BAND_FREQ[4][2], "channel panel tunes");

    /* ---- action queue + scan mask ---- */
    init_ui(&ui);
    ui.blade = 1;
    ui.tab[1] = 0;
    ui.row[1] = 5; /* AUTO SEARCH */
    int r = am_input(&ui, &s, &st, 28, 22000, 6);
    CHECK(r == 3 && !strcmp(ui.action, "search all"), "search action");
    init_ui(&ui);
    ui.blade = 0;
    ui.tab[0] = 1;
    ui.row[0] = 3; /* RECORD */
    r = am_input(&ui, &s, &st, 28, 22000, 6);
    CHECK(r == 3 && !strcmp(ui.action, "record-toggle"), "dvr record action");
    snprintf(st.scan_mask, sizeof st.scan_mask, "000000ff0f000000000000");
    CHECK(am_scan_found(&st, 3, 0) == 1 && am_scan_found(&st, 4, 3) == 1 &&
          am_scan_found(&st, 0, 0) == 0, "scan mask decode");
    char bv[64];
    am_row_value(R_BACKEND, &s, &st, bv, sizeof bv);
    CHECK(strstr(bv, "DIE") != NULL, "backend readiness value");
    CHECK(am_row_desc(R_AIR_BITRATE).kind == 2 &&
          am_row_desc(R_AIR_MCS).kind == 2, "air rows read-only");
    init_ui(&ui);
    ui.blade = 2;
    ui.tab[2] = 0;
    ui.row[2] = 1; /* VIDEO / MAX BITRATE */
    am_input(&ui, &s, &st, 28, 7000, 6);
    CHECK(ui.editing == 0 && strstr(ui.toast, "READ ONLY") != NULL,
          "air row refuses edit");
    char dv[32];
    st.recording = 1;
    am_row_value(R_DVR_RECORD, &s, &st, dv, sizeof dv);
    CHECK(!strcmp(dv, "STOP"), "record row reflects state");
    st.recording = 0;

    /* ---- maps parser: only full 1920x1080 dmabuf surfaces ---- */
    {
        unsigned long addrs[4] = {0};
        const char *maps =
            "7f0000000000-7f00007e9000 rw-s 00000000 00:0e 123 /dmabuf:foo\n"
            "7f1000000000-7f10007e9000 rw-s 00000000 00:0e 124 /dmabuf:bar\n"
            "7f2000000000-7f2000100000 rw-s 00000000 00:0e 125 /dmabuf:small\n"
            "7f3000000000-7f30007e9000 rw-s 00000000 00:0e 126 /anon\n"
            "7f1000000000-7f10007e9000 rw-s 00000000 00:0e 124 /dmabuf:bar\n";
        int n = am_maps_find(maps, addrs, 4);
        CHECK(n == 2, "maps: only full dmabuf surfaces");
        CHECK(addrs[0] == 0x7f0000000000UL &&
              addrs[1] == 0x7f1000000000UL,
              "maps: start addresses + dedupe");
    }

    /* ---- touch: coordinate mapping + hit-test + tap semantics ---- */
    CHECK(am_touch_map(0, 0, 1919, 1920) == 0, "touch map min");
    CHECK(am_touch_map(1919, 0, 1919, 1920) == 1919, "touch map max");
    CHECK(am_touch_map(5000, 0, 1919, 1920) == 1919, "touch map clamps");
    CHECK(am_touch_map(100, 0, 100, 200) == 199, "touch map scales");
    CHECK(am_touch_map(123, 100, 100, 1920) == 123, "touch map bad range");
    {
        am_theme_t ht;
        am_theme_defaults(&ht);
        am_settings_defaults(&s);
        am_status_defaults(&st);
        s.menu_side = 0;
        ht.panel = am_effective_panel(&ht, &s);
        init_ui(&ui);
        ui.blade = 1;
        ui.tab[1] = 0;
        ui.row[1] = 0;
        am_rect_t br, tr, cr;
        CHECK(am_blade_rect(&ht, 0, &br), "blade rect");
        am_hit_t hit = am_hit_test(&ht, &ui, br.x + br.w / 2,
                                   br.y + br.h / 2);
        CHECK(hit.kind == AM_HIT_BLADE && hit.index == 0, "hit blade 0");
        CHECK(am_tab_rect(&ht, 1, 0, &tr), "tab rect");
        hit = am_hit_test(&ht, &ui, tr.x + tr.w / 2, tr.y + tr.h / 2);
        CHECK(hit.kind == AM_HIT_TAB && hit.index == 0, "hit tab 0");
        hit = am_hit_test(&ht, &ui, ht.panel.x + 30,
                          ht.panel.y + 140 + 20);
        CHECK(hit.kind == AM_HIT_ROW && hit.index == 0, "hit row 0");
        hit = am_hit_test(&ht, &ui, ht.panel.x + 30,
                          ht.panel.y + ht.panel.h - 20);
        CHECK(hit.kind == AM_HIT_BACK, "hit footer back");
        hit = am_hit_test(&ht, &ui, 10, 10);
        CHECK(hit.kind == AM_HIT_NONE, "hit outside");
        ui.channel_panel = 1;
        am_cell_rect(ht.panel.x, ht.panel.y + 130, ht.panel.w, 4, 2, &cr);
        hit = am_hit_test(&ht, &ui, cr.x + cr.w / 2, cr.y + cr.h / 2);
        CHECK(hit.kind == AM_HIT_CELL && hit.index == 4 && hit.sub == 2,
              "hit channel cell");

        /* first tap selects, second activates */
        init_ui(&ui);
        ui.blade = 1;
        ui.row[1] = 0;
        am_rect_t row3;
        am_theme_t h2 = ht;
        h2.panel = am_effective_panel(&h2, &s);
        row3.x = h2.panel.x + 24;
        row3.y = h2.panel.y + 140 + 3 * 62 - 6;
        row3.w = h2.panel.w - 48;
        row3.h = 56;
        hit = am_hit_test(&h2, &ui, row3.x + 20, row3.y + 20);
        CHECK(hit.kind == AM_HIT_ROW && hit.index == 3, "tap row 3");
        CHECK(am_touch_input(&ui, &s, &st, &hit, 8000, 6) == 0 &&
              ui.row[1] == 3, "tap selects row");
        CHECK(am_touch_input(&ui, &s, &st, &hit, 8000, 6) == 0 &&
              ui.editing == 1, "second tap opens edit");
        am_hit_t row0 = {AM_HIT_ROW, 0, 0};
        CHECK(am_touch_input(&ui, &s, &st, &row0, 8000, 6) == 0 &&
              ui.editing == 1 && ui.row[1] == 3,
              "other row ignored while editing");
        am_hit_t tab2 = {AM_HIT_TAB, 2, 0};
        CHECK(am_touch_input(&ui, &s, &st, &tab2, 8000, 6) == 0 &&
              ui.tab[1] == 0 && ui.editing == 1,
              "tab tap ignored while editing");
        CHECK(am_touch_input(&ui, &s, &st, &hit, 8000, 6) == 3 &&
              ui.editing == 0, "second tap applies");
        am_hit_t tab1 = {AM_HIT_TAB, 1, 0};
        CHECK(am_touch_input(&ui, &s, &st, &tab1, 8100, 6) == 0 &&
              ui.tab[1] == 1, "tap switches tab");
        am_hit_t blade0 = {AM_HIT_BLADE, 0, 0};
        CHECK(am_touch_input(&ui, &s, &st, &blade0, 8200, 6) == 0 &&
              ui.blade == 0, "tap switches blade");
        am_hit_t back = {AM_HIT_BACK, 0, 0};
        CHECK(am_touch_input(&ui, &s, &st, &back, 8300, 6) == 1,
              "footer closes");

        /* channel: first tap selects, second tunes */
        init_ui(&ui);
        ui.blade = 1;
        ui.channel_panel = 1;
        ui.chan_band = 0;
        ui.chan_ch = 0;
        am_hit_t cell = {AM_HIT_CELL, 4, 2};
        CHECK(am_touch_input(&ui, &s, &st, &cell, 8400, 6) == 0 &&
              ui.chan_band == 4 && ui.chan_ch == 2,
              "tap selects cell");
        CHECK(am_touch_input(&ui, &s, &st, &cell, 8400, 6) == 3 &&
              s.band == 4 && s.channel == 2, "second tap tunes");
    }

    /* ---- only backend-relevant rows queue set-* actions ---- */
    init_ui(&ui);
    ui.blade = 1;
    ui.tab[1] = 1; /* PICTURE */
    ui.row[1] = 0; /* BRIGHT */
    am_input(&ui, &s, &st, 28, 5000, 6);
    am_input(&ui, &s, &st, 106, 5000, 6);
    am_input(&ui, &s, &st, 28, 5000, 6);
    CHECK(ui.backend_dirty == 0, "picture edit does not queue RF");
    init_ui(&ui);
    ui.blade = 1;
    ui.row[1] = 1; /* BAND */
    am_input(&ui, &s, &st, 28, 5100, 6);
    am_input(&ui, &s, &st, 106, 5100, 6);
    am_input(&ui, &s, &st, 28, 5100, 6);
    CHECK(ui.backend_dirty == 1, "band edit queues RF");
    ui.backend_dirty = 0;

    /* ---- toggling the mode back cancels the trial ---- */
    init_ui(&ui);
    ui.blade = 1;
    ui.row[1] = 0; /* MODE */
    st.armed = 0;
    am_input(&ui, &s, &st, 28, 6000, 6);   /* edit */
    am_input(&ui, &s, &st, 106, 6000, 6);  /* analog -> trial */
    CHECK(s.mode == 1 && ui.trial == 1, "trial starts");
    am_input(&ui, &s, &st, 105, 6000, 6);  /* back to digital */
    CHECK(s.mode == 0 && ui.trial == 0, "toggling back cancels trial");

    /* ---- backup/restore/blit pixel path (geometry migration) ---- */
    {
        uint32_t *f0 = malloc((size_t)AM_FRAME_W * AM_FRAME_H * 4);
        uint32_t *f1 = malloc((size_t)AM_FRAME_W * AM_FRAME_H * 4);
        uint32_t *cv = malloc((size_t)AM_FRAME_W * AM_FRAME_H * 4);
        CHECK(f0 && f1 && cv, "backup buffers");
        if (f0 && f1 && cv) {
            unsigned long surf[2];
            uint32_t *bak[2] = {0, 0};
            int have[2] = {0, 0};
            surf[0] = (unsigned long)f0;
            surf[1] = (unsigned long)f1;
            for (long i = 0; i < (long)AM_FRAME_W * AM_FRAME_H; i++) {
                f0[i] = 0xAA000000u | (uint32_t)(i & 0xffff);
                f1[i] = 0xBB000000u | (uint32_t)(i & 0xffff);
                cv[i] = 0xCC000000u;
            }
            am_rect_t L = {60, 90, 120, 80};
            am_rect_t R = {AM_FRAME_W - 180, 90, 120, 80};
            am_capture_rects(surf, 2, have, bak, &L);
            CHECK(have[0] && have[1], "capture marks surfaces");
            am_blit_rect(cv, surf, 2, have, &L);
            CHECK(f0[(long)90 * AM_FRAME_W + 60] == 0xCC000000u,
                  "blit writes panel");
            CHECK(f0[(long)90 * AM_FRAME_W + 59] ==
                  (0xAA000000u |
                   (uint32_t)((90L * AM_FRAME_W + 59) & 0xffff)),
                  "blit leaves outside");
            am_restore_rects(surf, 2, have, bak, &L);
            CHECK(!have[0] && !have[1], "restore clears marks");
            CHECK(f0[(long)90 * AM_FRAME_W + 60] ==
                  (0xAA000000u |
                   (uint32_t)((90L * AM_FRAME_W + 60) & 0xffff)),
                  "restore is pixel exact");
            /* move the panel while open: restore old, capture new */
            am_capture_rects(surf, 2, have, bak, &L);
            am_blit_rect(cv, surf, 2, have, &L);
            am_restore_rects(surf, 2, have, bak, &L);
            am_capture_rects(surf, 2, have, bak, &R);
            am_blit_rect(cv, surf, 2, have, &R);
            am_restore_rects(surf, 2, have, bak, &R);
            CHECK(f0[(long)90 * AM_FRAME_W + 60] ==
                  (0xAA000000u |
                   (uint32_t)((90L * AM_FRAME_W + 60) & 0xffff)) &&
                  f0[(long)90 * AM_FRAME_W + R.x] ==
                  (0xAA000000u |
                   (uint32_t)((90L * AM_FRAME_W + R.x) & 0xffff)),
                  "geometry move restores both areas");
            free(bak[0]);
            free(bak[1]);
        }
        free(f0);
        free(f1);
        free(cv);
    }

    /* ---- draw all pages ---- */
    uint32_t *fb = calloc((size_t)AM_FRAME_W * AM_FRAME_H, sizeof(uint32_t));
    CHECK(fb != NULL, "canvas alloc");
    if (fb) {
        am_theme_defaults(&t);
        am_settings_defaults(&s);
        am_status_defaults(&st);
        st.link = 1;
        st.signal_db = -55;
        for (int b = 0; b < 3; b++) {
            for (int tabi = 0; tabi < am_tab_count(b); tabi++) {
                init_ui(&ui);
                ui.blade = b;
                ui.tab[b] = tabi;
                ui.row[b] = 0;
                memset(fb, 0, (size_t)AM_FRAME_W * AM_FRAME_H * 4);
                am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);
                uint32_t c = fb[(long)(t.panel.y + t.panel.h / 2) *
                                AM_FRAME_W + t.panel.x + t.panel.w / 2];
                CHECK(c != 0, "page drawn");
                CHECK(fb[0] == 0, "outside untouched");
            }
        }
        /* scroll to the last PICTURE row (10 rows) */
        init_ui(&ui);
        ui.blade = 1;
        ui.tab[1] = 1;
        ui.row[1] = 9;
        memset(fb, 0, (size_t)AM_FRAME_W * AM_FRAME_H * 4);
        am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);
        CHECK(1, "scrolled page draws");
        /* channel panel + stats */
        init_ui(&ui);
        ui.blade = 1;
        ui.channel_panel = 1;
        am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);
        init_ui(&ui);
        ui.stats = 1;
        am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);
        init_ui(&ui);
        ui.mods_page = 1;
        am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);
        CHECK(1, "channel + stats + mods draw");
        free(fb);
    }

    /* ---- PPM loader ---- */
    const char *ppm = "/tmp/am_test.ppm";
    FILE *f = fopen(ppm, "wb");
    CHECK(f != NULL, "ppm temp");
    if (f) {
        fputs("P6\n2 1\n255\n", f);
        fwrite("\x01\x02\x03\x04\x05\x06", 1, 6, f);
        fclose(f);
        am_image_t img;
        CHECK(am_ppm_load(ppm, &img) == 0 && img.w == 2 && img.h == 1,
              "ppm load");
        CHECK(img.px && img.px[0] == 0xFF010203u, "ppm pixel");
        am_image_free(&img);
        remove(ppm);
    }

    if (fails) {
        printf("%d FAILURE(S)\n", fails);
        return 1;
    }
    printf("analog_menu host test: OK\n");
    return 0;
}