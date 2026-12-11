/*
 * test_fm_cvbs.c — Host testbench & synthetic 5.8 GHz FPV VTX I/Q generator
 * for fm_cvbs_demod.{c,h}.
 *
 * Synthesizes realistic NTSC composite baseband (H-sync, V-sync broad pulses,
 * 3.579545 MHz color burst, SMPTE color bars, grayscale ramp, FPV OSD reticle),
 * FM-modulates it to 15.36 MSPS / 7.68 MSPS signed int16 I/Q with intentional
 * +180 kHz LO frequency offset, +/-35% multipath fading, and AWGN noise, then
 * benchmarks our real-time C demodulator and writes a 4-panel visual proof PPM.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fm_cvbs_demod.h"
#include "fm_s8_ap.h"
#include "atan2_6x6_itcm.h"

#define TWO_PI 6.28318530717958647692

/* Deterministic xorshift32 PRNG + Box-Muller Gaussian noise */
static uint32_t g_rng = 0x13572468u;
static inline float rand_uniform(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return (float)(x & 0x00ffffffu) / (float)0x01000000u;
}

static float rand_gauss(void)
{
    float u1 = rand_uniform();
    float u2 = rand_uniform();
    if (u1 < 1e-6f) u1 = 1e-6f;
    return sqrtf(-2.0f * logf(u1)) * cosf((float)TWO_PI * u2);
}

/* Simple 5x7 uppercase glyphs for synthetic FPV OSD overlay */
static uint8_t glyph_row(char c, int r)
{
    if (r < 0 || r >= 7) return 0;
    switch (c) {
    case 'O': { static const uint8_t g[7]={0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}; return g[r]; }
    case 'D': { static const uint8_t g[7]={0x1e,0x11,0x11,0x11,0x11,0x11,0x1e}; return g[r]; }
    case 'J': { static const uint8_t g[7]={0x07,0x02,0x02,0x02,0x12,0x12,0x0c}; return g[r]; }
    case 'I': { static const uint8_t g[7]={0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}; return g[r]; }
    case 'A': { static const uint8_t g[7]={0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}; return g[r]; }
    case 'N': { static const uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; return g[r]; }
    case 'L': { static const uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1f}; return g[r]; }
    case 'G': { static const uint8_t g[7]={0x0e,0x11,0x10,0x17,0x11,0x11,0x0e}; return g[r]; }
    case 'R': { static const uint8_t g[7]={0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}; return g[r]; }
    case 'V': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0a,0x04}; return g[r]; }
    case '1': { static const uint8_t g[7]={0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}; return g[r]; }
    case '5': { static const uint8_t g[7]={0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}; return g[r]; }
    case '6': { static const uint8_t g[7]={0x0e,0x10,0x1e,0x11,0x11,0x11,0x0e}; return g[r]; }
    case '8': { static const uint8_t g[7]={0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}; return g[r]; }
    case '.': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}; return g[r]; }
    default: return 0;
    }
}

static void draw_osd_text(uint32_t *img, int w, int h, int x0, int y0, const char *s, int scale)
{
    for (int ci = 0; s[ci]; ci++) {
        for (int r = 0; r < 7; r++) {
            uint8_t bits = glyph_row(s[ci], r);
            for (int c = 0; c < 5; c++) {
                if ((bits >> (4 - c)) & 1) {
                    for (int sy = 0; sy < scale; sy++) {
                        for (int sx = 0; sx < scale; sx++) {
                            int px = x0 + ci * 6 * scale + c * scale + sx;
                            int py = y0 + r * scale + sy;
                            if (px >= 1 && px < w - 1 && py >= 1 && py < h - 1) {
                                /* Black drop shadow + crisp white FPV OSD foreground */
                                img[(py + 1) * w + (px + 1)] = 0xff000000u;
                                img[py * w + px] = 0xffffffffu;
                            }
                        }
                    }
                }
            }
        }
    }
}

/* Build 640x240 SMPTE color bars + grayscale ramp + FPV OSD reference image */
static void make_ref_image(uint32_t *img)
{
    static const uint32_t bars[8] = {
        0xffebebeb, /* 92% White */
        0xffebeb10, /* Yellow */
        0xff10ebeb, /* Cyan */
        0xff10eb10, /* Green */
        0xffeb10eb, /* Magenta */
        0xffeb1010, /* Red */
        0xff1010eb, /* Blue */
        0xff101010  /* Black */
    };

    for (int y = 0; y < 240; y++) {
        for (int x = 0; x < 640; x++) {
            uint32_t c;
            if (y < 148) {
                c = bars[(x * 8) / 640];
            } else if (y < 192) {
                int g = (x * 255) / 639;
                c = 0xff000000u | ((uint32_t)g << 16) | ((uint32_t)g << 8) | (uint32_t)g;
            } else {
                /* Dark HUD band with checkerboard patch */
                int blk = ((x / 16) ^ (y / 8)) & 1;
                c = (x > 460 && x < 620 && y > 198 && y < 232)
                        ? (blk ? 0xffe0e0e0u : 0xff202020u)
                        : 0xff182028u;
            }
            img[y * 640 + x] = c;
        }
    }

    /* Center FPV artificial horizon & crosshair */
    for (int x = 240; x <= 400; x++) {
        if (x < 306 || x > 334) {
            img[120 * 640 + x] = 0xffffffffu;
            img[121 * 640 + x] = 0xff000000u;
        }
    }
    for (int y = 104; y <= 136; y++) {
        if (y < 115 || y > 125) {
            img[y * 640 + 320] = 0xffffffffu;
            img[y * 640 + 321] = 0xff000000u;
        }
    }
    draw_osd_text(img, 640, 240, 24, 206, "ODJI ANALOG R1 5658", 2);
    draw_osd_text(img, 640, 240, 320, 206, "15.8V", 2);
}

/* Synthesize `n_fields` of FM-modulated NTSC I/Q (int16 interleaved) */
static int16_t *synthesize_ntsc_fm_iq(const uint32_t *ref_img, uint32_t fs,
                                      int n_fields, float snr_db, float lo_off_hz,
                                      float dev_hz, int fading, uint32_t *out_count)
{
    const double line_dur = 1.0 / 15734.2657;
    const double fsc      = 3579545.45;
    const int lines_per_field = 262;
    const uint32_t total_samples = (uint32_t)((double)n_fields * lines_per_field * line_dur * fs) + 2048u;

    int16_t *iq = (int16_t *)malloc((size_t)total_samples * 2u * sizeof(int16_t));
    if (!iq) return NULL;

    /* Signal amplitude ~ 9000 (comfortable headroom in int16), noise sigma from SNR */
    const double sig_amp = 9000.0;
    const double noise_sigma = sig_amp / pow(10.0, (double)snr_db / 20.0) * 0.70710678;

    double phase = 0.0;
    uint32_t n = 0;

    for (int fld = 0; fld < n_fields; fld++) {
        for (int line = 0; line < lines_per_field; line++) {
            double t0 = ((double)(fld * lines_per_field + line)) * line_dur;
            double t1 = ((double)(fld * lines_per_field + line + 1)) * line_dur;
            uint32_t s0 = (uint32_t)(t0 * fs);
            uint32_t s1 = (uint32_t)(t1 * fs);
            if (s1 > total_samples) s1 = total_samples;

            int active_y = line - 20;

            for (uint32_t s = s0; s < s1; s++) {
                double t_abs = (double)s / (double)fs;
                double t_us  = (t_abs - t0) * 1e6;
                double cvbs  = 0.286; /* blanking = 0.286 (40 IRE above sync tip) */

                if (line < 3) {
                    /* Vertical sync broad pulses (27.3 us low, 4.5 us high, twice per line) */
                    double half = t_us < 31.778 ? t_us : (t_us - 31.778);
                    cvbs = (half < 27.1) ? 0.0 : 0.286;
                } else if (line < 6) {
                    /* Equalizing pulses */
                    double half = t_us < 31.778 ? t_us : (t_us - 31.778);
                    cvbs = (half < 2.3) ? 0.0 : 0.286;
                } else {
                    if (t_us < 4.7) {
                        cvbs = 0.0; /* H-sync tip */
                    } else if (t_us >= 5.3 && t_us < 7.8) {
                        /* True SMPTE 170M continuous-clock NTSC color burst: 180 deg (-cos) */
                        double ph_b = TWO_PI * fsc * t_abs;
                        cvbs = 0.286 - 0.143 * cos(ph_b);
                    } else if (t_us >= 9.6 && t_us < 62.0 && active_y >= 0 && active_y < 240) {
                        int px = (int)(((t_us - 9.6) / 52.4) * 640.0);
                        if (px < 0) px = 0;
                        if (px >= 640) px = 639;
                        uint32_t argb = ref_img[active_y * 640 + px];
                        double r = ((argb >> 16) & 0xff) / 255.0;
                        double g = ((argb >>  8) & 0xff) / 255.0;
                        double b = ((argb >>  0) & 0xff) / 255.0;
                        double Y =  0.299 * r + 0.587 * g + 0.114 * b;
                        double U = -0.14713 * r - 0.28886 * g + 0.436 * b;
                        double V =  0.615 * r - 0.51499 * g - 0.10001 * b;
                        double ph_c = TWO_PI * fsc * t_abs;
                        double chroma = U * cos(ph_c) - V * sin(ph_c);
                        cvbs = 0.286 + 0.714 * (Y + chroma);
                    }
                }

                /* Map composite [0.0 .. 1.0] -> FM deviation [-dev_hz .. +dev_hz] + LO offset */
                double inst_freq = (double)lo_off_hz + (cvbs - 0.5) * 2.0 * (double)dev_hz;
                phase += TWO_PI * inst_freq / (double)fs;
                if (phase > TWO_PI)  phase -= TWO_PI;
                if (phase < -TWO_PI) phase += TWO_PI;

                /* Optional multipath envelope fading (+/-35% @ 190 Hz) */
                double amp = sig_amp;
                if (fading) {
                    amp *= (1.0 + 0.35 * sin(TWO_PI * 190.0 * t_abs));
                }

                double si = amp * cos(phase) + noise_sigma * (double)rand_gauss();
                double sq = amp * sin(phase) + noise_sigma * (double)rand_gauss();
                if (si >  32767.0) si =  32767.0;
                if (si < -32768.0) si = -32768.0;
                if (sq >  32767.0) sq =  32767.0;
                if (sq < -32768.0) sq = -32768.0;
                iq[2u * s]     = (int16_t)si;
                iq[2u * s + 1] = (int16_t)sq;
                n = s + 1;
            }
        }
    }

    *out_count = n;
    return iq;
}

/* Convert synthetic int16 I/Q to AP FM-S8 phase bytes (127 codes == pi). */
static int8_t *iq_to_fm_s8(const int16_t *iq, uint32_t n)
{
    int8_t *ph = (int8_t *)malloc(n ? n : 1u);
    if (!ph || n == 0) return ph;
    int16_t pi = iq[0], pq = iq[1];
    ph[0] = 0;
    for (uint32_t k = 1; k < n; k++) {
        int16_t ci = iq[2u * k], cq = iq[2u * k + 1u];
        ph[k] = odji_fm_s8_phase(pi, pq, ci, cq);
        pi = ci;
        pq = cq;
    }
    return ph;
}

/* Convert synthetic int16 I/Q to int8 I/Q (HOST8 route). */
static int8_t *iq16_to_i8(const int16_t *iq, uint32_t n, int shift)
{
    int8_t *out = (int8_t *)malloc(n ? 2u * n : 1u);
    if (!out || n == 0) return out;
    for (uint32_t k = 0; k < 2u * n; k++) {
        int32_t v = (int32_t)iq[k] >> shift;
        if (v > 127) v = 127;
        if (v < -128) v = -128;
        out[k] = (int8_t)v;
    }
    return out;
}

static double compute_luma_psnr_dy(const uint32_t *ref, const uint32_t *got, int dy)
{
    double mse = 0.0;
    int cnt = 0;
    for (int y = 12; y < 228; y++) {
        int gy = y + dy;
        if (gy < 0 || gy >= 240) continue;
        for (int x = 20; x < 620; x++) {
            uint32_t a = ref[y * 640 + x];
            uint32_t b = got[gy * 640 + x];
            double ya = 0.299 * ((a >> 16) & 0xff) + 0.587 * ((a >> 8) & 0xff) + 0.114 * (a & 0xff);
            double yb = 0.299 * ((b >> 16) & 0xff) + 0.587 * ((b >> 8) & 0xff) + 0.114 * (b & 0xff);
            double d = ya - yb;
            mse += d * d;
            cnt++;
        }
    }
    mse /= (double)cnt;
    if (mse < 1e-6) return 99.0;
    return 10.0 * log10((255.0 * 255.0) / mse);
}

static double compute_luma_psnr(const uint32_t *ref, const uint32_t *got)
{
    return compute_luma_psnr_dy(ref, got, 0);
}

static double compute_best_dy_psnr(const uint32_t *ref, const uint32_t *got, int *out_dy)
{
    double best = -1.0;
    int bdy = 0;
    for (int dy = -5; dy <= 5; dy++) {
        double p = compute_luma_psnr_dy(ref, got, dy);
        if (p > best) { best = p; bdy = dy; }
    }
    if (out_dy) *out_dy = bdy;
    return best;
}

static void save_quad_ppm(const char *path,
                          const uint32_t *p00, const uint32_t *p01,
                          const uint32_t *p10, const uint32_t *p11)
{
    const int W = 1280, H = 480;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    uint8_t row[1280 * 3];
    for (int y = 0; y < H; y++) {
        const uint32_t *left  = (y < 240) ? &p00[y * 640] : &p10[(y - 240) * 640];
        const uint32_t *right = (y < 240) ? &p01[y * 640] : &p11[(y - 240) * 640];
        for (int x = 0; x < 640; x++) {
            uint32_t c0 = left[x];
            uint32_t c1 = right[x];
            row[x * 3 + 0] = (c0 >> 16) & 0xff;
            row[x * 3 + 1] = (c0 >>  8) & 0xff;
            row[x * 3 + 2] = (c0 >>  0) & 0xff;
            row[(x + 640) * 3 + 0] = (c1 >> 16) & 0xff;
            row[(x + 640) * 3 + 1] = (c1 >>  8) & 0xff;
            row[(x + 640) * 3 + 2] = (c1 >>  0) & 0xff;
        }
        fwrite(row, 1, sizeof(row), f);
    }
    fclose(f);
}

/* TEST24 scene: smooth texture in frame-line coordinates (L = 2 * field row + parity). */
static double t24_scene(double x, double L)
{
    double v = 120.0 + 40.0 * sin(x * 0.17 + 0.3 * sin(L * 0.05)) * cos(L * 0.27)
             + 30.0 * sin(L * 0.11) + 25.0 * cos(x * 0.029) + 20.0 * sin((x + 0.6 * L) * 0.041);
    return v < 0.0 ? 0.0 : (v > 255.0 ? 255.0 : v);
}

static void t24_field(uint32_t *fb, int h, int t, int par, int y0, int y1)
{
    for (int y = y0; y < y1 && y < h; y++) {
        for (int x = 0; x < 640; x++) {
            uint32_t v = (uint32_t)(t24_scene((double)x - 3.0 * t, (double)(2 * y + par) - 2.0 * t) + 0.5);
            fb[y * 640 + x] = 0xff000000u | (v << 16) | (v << 8) | v;
        }
    }
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

int main(int argc, char **argv)
{
    const char *ppm_out = (argc > 1) ? argv[1] : NULL;

    static uint32_t ref_img[640 * 240];
    static uint32_t out_25db[640 * 240];
    static uint32_t out_10db[640 * 240];
    static uint32_t out_768m[640 * 240];
    make_ref_image(ref_img);

    int failures = 0;

    /* Test 1: 15.36 MSPS, 25 dB SNR, color ON, +180 kHz LO offset, +/-35% fading */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        const char *dump_iq = getenv("ODJI_DUMP_IQ16");
        if (dump_iq) {
            FILE *df = fopen(dump_iq, "wb");
            if (df) {
                for (uint32_t k = 0; k < nsamp; k++) {
                    int16_t w[4] = { iq[2u * k], iq[2u * k + 1u], 0, 0 };
                    fwrite(w, sizeof(int16_t), 4, df);
                }
                fclose(df);
            }
        }
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);

        double t0 = now_ms();
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double dt = now_ms() - t0;
        memcpy(out_25db, d.fb, sizeof(out_25db));
        double psnr = compute_luma_psnr(ref_img, out_25db);
        double ms_per_field = dt / 3.0;

        printf("TEST1 15.36M 25dB COLOR+FADE+180kHz: fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 600 || d.vsync_count < 2 || !d.color_locked || psnr < 22.0) {
            fprintf(stderr, "FAIL TEST1\n");
            failures++;
        }
        free(iq);
    }

    /* Test 2: 15.36 MSPS, 10 dB SNR (snowy long-range FPV) */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 10.0f, -120000.0f, 4000000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);

        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        memcpy(out_10db, d.fb, sizeof(out_10db));
        double psnr = compute_luma_psnr(ref_img, out_10db);

        printf("TEST2 15.36M 10dB SNOWY FPV:         fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr);
        if (fields < 2 || d.hsync_count < 550 || psnr < 14.0) {
            fprintf(stderr, "FAIL TEST2\n");
            failures++;
        }
        free(iq);
    }

    /* Test 3: 7.68 MSPS (bw_code=3, 30.72 MB/s raw 1-ant), 22 dB SNR, luma */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 7680000u, 3, 22.0f, 90000.0f, 2500000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 7680000u, 0);

        double t0 = now_ms();
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double dt = now_ms() - t0;
        memcpy(out_768m, d.fb, sizeof(out_768m));
        double psnr = compute_luma_psnr(ref_img, out_768m);
        double ms_per_field = dt / 3.0;

        printf("TEST3  7.68M 22dB BW3 LUMA:          fields=%d hsync=%u vsync=%u psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 600 || psnr < 20.0) {
            fprintf(stderr, "FAIL TEST3\n");
            failures++;
        }
        free(iq);
    }

    /* Test 4: AP FM-S8 route — integer phase LUT + E3T baseband pipeline */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        int8_t *ph = iq_to_fm_s8(iq, nsamp);
        const char *dump_ph = getenv("ODJI_DUMP_PHASE");
        if (dump_ph) {
            FILE *df = fopen(dump_ph, "wb");
            if (df) { fwrite(ph, 1, nsamp, df); fclose(df); }
        }
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);

        double t0 = now_ms();
        int fields = fm_cvbs_process_phase_i8(&d, ph, nsamp);
        double dt = now_ms() - t0;
        double psnr = compute_luma_psnr(ref_img, d.fb);
        double ms_per_field = dt / 3.0;

        printf("TEST4 15.36M AP8 LUT PHASE:          fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 550 || d.vsync_count < 1 || psnr < 18.0) {
            fprintf(stderr, "FAIL TEST4\n");
            failures++;
        }
        free(ph);
        free(iq);
    }

    /* Test 5: HOST8 route — 7.68 MSPS int8 I/Q + E3T discriminator */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 7680000u, 3, 25.0f, 90000.0f, 2500000.0f, 1, &nsamp);
        int8_t *iq8 = iq16_to_i8(iq, nsamp, 8);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 7680000u, 1);

        double t0 = now_ms();
        int fields = fm_cvbs_process_i8(&d, iq8, nsamp);
        double dt = now_ms() - t0;
        double psnr = compute_luma_psnr(ref_img, d.fb);
        double ms_per_field = dt / 3.0;

        printf("TEST5  7.68M HOST8 INT8 I/Q:         fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 550 || d.vsync_count < 1 || psnr < 18.0) {
            fprintf(stderr, "FAIL TEST5\n");
            failures++;
        }
        free(iq8);
        free(iq);
    }

    /* Test 6: AP8 split-block continuity — one long buffer vs 4 KiB chunks */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        int8_t *ph = iq_to_fm_s8(iq, nsamp);
        fm_cvbs_demod_t d_whole, d_split;
        fm_cvbs_init(&d_whole, 15360000u, 1);
        fm_cvbs_init(&d_split, 15360000u, 1);
        int fields_w = fm_cvbs_process_phase_i8(&d_whole, ph, nsamp);
        int fields_s = 0;
        for (uint32_t off = 0; off < nsamp; off += 4096u) {
            uint32_t n = nsamp - off;
            if (n > 4096u) n = 4096u;
            fields_s += fm_cvbs_process_phase_i8(&d_split, ph + off, n);
        }
        double psnr = compute_luma_psnr(ref_img, d_split.fb);
        int same = memcmp(d_whole.fb, d_split.fb, sizeof(d_whole.fb)) == 0;
        printf("TEST6 AP8 SPLIT 4K BLOCKS:           fields=%d/%d same_fb=%d hsync=%u psnr=%.2fdB\n",
               fields_w, fields_s, same, d_split.hsync_count, psnr);
        if (fields_w != fields_s || !same || d_split.hsync_count < 550 || psnr < 18.0) {
            fprintf(stderr, "FAIL TEST6\n");
            failures++;
        }
        free(ph);
        free(iq);
    }

    /* Test 7: Full-Field TBC + Rolling Half-Field Beam-Racing TBC + NEON 4:3 Band Blit + 6 ms DMA pause recovery */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 4, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        int8_t *ph = iq_to_fm_s8(iq, nsamp);

        /* 7a. Full-field TBC acquire on field 0..1 */
        fm_cvbs_demod_t d_full, d_slice;
        fm_cvbs_init(&d_full, 15360000u, 1);
        fm_cvbs_set_video_mode(&d_full, CVBS_VMODE_QUALITY);
        uint32_t f_len = 262144u; /* 17.07 ms NTSC field */
        double t0 = now_ms();
        int ok_full = fm_cvbs_decode_field_tbc_i8(&d_full, ph + 80000u, f_len);
        double dt_full = now_ms() - t0;
        int dy_full = 0;
        double psnr_full = compute_best_dy_psnr(ref_img, d_full.fb, &dy_full);

        printf("TEST7 FULL-FIELD TBC (QUALITY):      ok=%d std=%s vs=%d clr=%d L=%.3f psnr=%.2fdB(dy=%d) time=%.2fms\n",
               ok_full, d_full.detected_std == CVBS_STD_PAL ? "PAL" : "NTSC",
               d_full.tbc_has_vsync, d_full.color_locked, d_full.tbc_L_exact, psnr_full, dy_full, dt_full);
        if (!ok_full || !d_full.tbc_has_vsync || !d_full.color_locked || psnr_full < 22.0) {
            fprintf(stderr, "FAIL TEST7 (full TBC)\n");
            failures++;
        }

        /* 7b. Rolling Half-Field Beam-Racing TBC (Slice 0 + Slice 1 on next field) */
        memcpy(&d_slice, &d_full, sizeof(d_slice));
        double L = d_slice.tbc_L_exact;
        double v_abs = 80000.0 + d_slice.tbc_vsync_off + 262.0 * L;
        /* Slice 0 window: [v_abs - 6*L .. v_abs + (20 + 120 + 5)*L] */
        uint32_t s0_start = (uint32_t)(v_abs - 6.0 * L);
        uint32_t s0_end   = (uint32_t)(v_abs + (20.0 + 120.0 + 5.0) * L);
        double v_rel0 = v_abs - (double)s0_start;
        double ts0 = now_ms();
        int ok_s0 = fm_cvbs_decode_slice_tbc_i8(&d_slice, ph + s0_start, s0_end - s0_start, 0, &v_rel0);
        double dt_s0 = now_ms() - ts0;
        double v_snapped = (double)s0_start + v_rel0;

        /* Slice 1 window: [v_snapped + (20 + 120 - 3)*L .. v_snapped + (20 + 240 + 3)*L] */
        uint32_t s1_start = (uint32_t)(v_snapped + (20.0 + 120.0 - 3.0) * L);
        uint32_t s1_end   = (uint32_t)(v_snapped + (20.0 + 240.0 + 3.0) * L);
        double v_rel1 = v_snapped - (double)s1_start;
        double ts1 = now_ms();
        int ok_s1 = fm_cvbs_decode_slice_tbc_i8(&d_slice, ph + s1_start, s1_end - s1_start, 1, &v_rel1);
        double dt_s1 = now_ms() - ts1;
        int dy_slice = 0;
        double psnr_slice = compute_best_dy_psnr(ref_img, d_slice.fb, &dy_slice);
        /* Compare against full-field TBC decoded on the SAME field 1 window (proves zero midline seam!) */
        fm_cvbs_demod_t d_f1;
        fm_cvbs_init(&d_f1, 15360000u, 1);
        fm_cvbs_set_video_mode(&d_f1, CVBS_VMODE_QUALITY);
        fm_cvbs_decode_field_tbc_i8(&d_f1, ph + s0_start, f_len);
        double psnr_vs_same = compute_luma_psnr(d_f1.fb, d_slice.fb);

        /* Verify NEON 4:3 & 16:9 band blit (two halves == single full blit bit-exact!) */
        static uint32_t c_full43[640 * 360], c_band43[640 * 360];
        static uint32_t c_full16[640 * 360], c_band16[640 * 360];
        fm_cvbs_blit_640x360_aspect(&d_slice, c_full43, 640, 0);
        fm_cvbs_blit_band_640x360_aspect(&d_slice, c_band43, 640, 0, 0, 180);
        fm_cvbs_blit_band_640x360_aspect(&d_slice, c_band43, 640, 0, 180, 360);
        fm_cvbs_blit_640x360_aspect(&d_slice, c_full16, 640, 1);
        fm_cvbs_blit_band_640x360_aspect(&d_slice, c_band16, 640, 1, 0, 180);
        fm_cvbs_blit_band_640x360_aspect(&d_slice, c_band16, 640, 1, 180, 360);
        int blit_eq = (memcmp(c_full43, c_band43, sizeof(c_full43)) == 0 &&
                       memcmp(c_full16, c_band16, sizeof(c_full16)) == 0);

        printf("TEST8 ROLLING HALF-FIELD SLICE TBC:  s0=%d(%.2fms) s1=%d(%.2fms) clr=%d psnr=%.2fdB(dy=%d) vs_same=%.2fdB blit_eq=%d\n",
               ok_s0, dt_s0, ok_s1, dt_s1, d_slice.color_locked, psnr_slice, dy_slice, psnr_vs_same, blit_eq);
        if (!ok_s0 || !ok_s1 || !d_slice.color_locked || dy_slice != dy_full || psnr_slice < 22.0 || psnr_vs_same < 32.0 || !blit_eq) {
            fprintf(stderr, "FAIL TEST8 (rolling half-field TBC)\n");
            failures++;
        }

        /* 7c. 6.000 ms Sparrow2 DMA pause injection -> strip MUST seamlessly track the pause
         *     (return 2 with exact post-pause phase, ZERO corrupted lines!) AND full TBC recovers! */
        uint32_t pause_skip = 92160u; /* exact 6.000 ms @ 15.36 MSPS */
        uint32_t cut_off = s0_start + 50000u;
        uint32_t paused_len = f_len;
        int8_t *paused_bb = (int8_t *)malloc(paused_len);
        memcpy(paused_bb, ph + s0_start, 50000u);
        memcpy(paused_bb + 50000u, ph + cut_off + pause_skip, paused_len - 50000u);
        double v_rel_p = v_abs - (double)s0_start;
        double v_rel_expect = v_rel_p - (double)pause_skip;
        int ok_s0_paused = fm_cvbs_decode_slice_tbc_i8(&d_slice, paused_bb, s0_end - s0_start, 0, &v_rel_p);
        double track_err = v_rel_p - v_rel_expect;
        if (track_err < 0.0) track_err = -track_err;
        int ok_full_recov = fm_cvbs_decode_field_tbc_i8(&d_slice, paused_bb, paused_len);
        int dy_rec = 0;
        double psnr_recov = compute_best_dy_psnr(ref_img, d_slice.fb, &dy_rec);
        printf("TEST9 6.000ms DMA PAUSE TRACK+RECOV: pause_rc=%d(err=%.2fsamp) full_recov=%d(vs=%d) psnr=%.2fdB(dy=%d)\n",
               ok_s0_paused, track_err, ok_full_recov, d_slice.tbc_has_vsync, psnr_recov, dy_rec);
        if (ok_s0_paused != 2 || track_err > 5.0 || !ok_full_recov || !d_slice.tbc_has_vsync || psnr_recov < 20.0) {
            fprintf(stderr, "FAIL TEST9 (6 ms DMA pause track + recovery)\n");
            failures++;
        }

        /* 7d. 4-Strip (Quarter-Field) Beam-Racing TBC (AnalG3N v9.1):
         *     Decode Field 1 as 4 independent 60-line strips (~4.17 ms each!), verify zero seams
         *     vs full-field TBC, bit-exact 4-band canvas blit, and frames_completed increment! */
        fm_cvbs_demod_t d_q;
        memcpy(&d_q, &d_full, sizeof(d_q));
        double Lq = d_q.tbc_L_exact;
        double vq_abs = 80000.0 + d_q.tbc_vsync_off + 262.0 * Lq;
        uint32_t f_before_q = d_q.frames_completed;
        int q_ok = 1;
        double q_ms = 0.0;
        for (int k = 0; k < 4 && q_ok; k++) {
            int y0 = k * 60;
            int y1 = (k + 1) * 60;
            uint32_t qs = (k == 0) ? (uint32_t)(vq_abs - 6.0 * Lq)
                                   : (uint32_t)(vq_abs + (20.0 + (double)(y0 - 3)) * Lq);
            uint32_t qe = (k == 3) ? (uint32_t)(vq_abs + (20.0 + 240.0 + 3.0) * Lq)
                                   : (uint32_t)(vq_abs + (20.0 + (double)(y1 + 5)) * Lq);
            double v_relq = vq_abs - (double)qs;
            double tq0 = now_ms();
            int ok_k = fm_cvbs_decode_strip_tbc_i8(&d_q, ph + qs, qe - qs, k, 4, &v_relq);
            q_ms += now_ms() - tq0;
            if (!ok_k) q_ok = 0;
            if (k == 0) vq_abs = (double)qs + v_relq;
        }
        int dy_q = 0;
        double psnr_q = compute_best_dy_psnr(ref_img, d_q.fb, &dy_q);
        double psnr_q_same = compute_luma_psnr(d_f1.fb, d_q.fb);
        static uint32_t q_full43[640 * 360], q_band43[640 * 360];
        static uint32_t q_full16[640 * 360], q_band16[640 * 360];
        fm_cvbs_blit_640x360_aspect(&d_q, q_full43, 640, 0);
        fm_cvbs_blit_640x360_aspect(&d_q, q_full16, 640, 1);
        for (int k = 0; k < 4; k++) {
            fm_cvbs_blit_band_640x360_aspect(&d_q, q_band43, 640, 0, k * 90, (k + 1) * 90);
            fm_cvbs_blit_band_640x360_aspect(&d_q, q_band16, 640, 1, k * 90, (k + 1) * 90);
        }
        int q_blit_eq = (memcmp(q_full43, q_band43, sizeof(q_full43)) == 0 &&
                         memcmp(q_full16, q_band16, sizeof(q_full16)) == 0);
        printf("TEST10 4-STRIP QUARTER-FIELD TBC:    ok=%d(%.2fms/4) f_inc=%u clr=%d psnr=%.2fdB(dy=%d) vs_same=%.2fdB blit_eq=%d\n",
               q_ok, q_ms, d_q.frames_completed - f_before_q, d_q.color_locked,
               psnr_q, dy_q, psnr_q_same, q_blit_eq);
        if (!q_ok || (d_q.frames_completed - f_before_q) != 1u || !d_q.color_locked ||
            dy_q != dy_full || psnr_q < 22.0 || psnr_q_same < 32.0 || !q_blit_eq) {
            fprintf(stderr, "FAIL TEST10 (4-strip quarter-field TBC)\n");
            failures++;
        }

        /* 7e. Multi-field continuous-H interlaced 4-strip endurance test (AnalG3N v9.2):
         *     Synthesize 5 continuous fields where H-sync runs continuously at integer L while
         *     odd/even field V-sync alternates 262 / 263 lines (262.5 avg), proving integer
         *     +262.0*L advance keeps H-sync locked across ALL 16 strips (4 full fields, 0 resyncs)! */
        {
            const double fs_i = 15360000.0;
            const double L_i  = fs_i / 15734.265734265734;
            const uint32_t tot_lines = 1650u; /* > 6 NTSC fields */
            const uint32_t tot_samps = (uint32_t)(tot_lines * L_i) + 4096u;
            int8_t *bb_i = (int8_t *)malloc(tot_samps);
            /* Field start lines: 0, 262, 525 (+263), 787 (+262), 1050 (+263), 1312 (+262) -> 262.5 avg! */
            static const int f_starts[6] = { 0, 262, 525, 787, 1050, 1312 };
            for (uint32_t i = 0u; i < tot_samps; i++) bb_i[i] = 0;
            for (uint32_t ln = 0u; ln < tot_lines; ln++) {
                int fl = (int)ln;
                for (int fi = 5; fi >= 0; fi--) {
                    if ((int)ln >= f_starts[fi]) { fl = (int)ln - f_starts[fi]; break; }
                }
                int p0 = (int)((double)ln * L_i + 0.5);
                int iL_i = (int)(L_i + 0.5);
                for (int k = 0; k < iL_i && (uint32_t)(p0 + k) < tot_samps; k++) {
                    float us = (float)k / 15.36f;
                    float ire;
                    if (fl >= 3 && fl <= 5) {
                        /* Broad V-sync pulses */
                        ire = (us < 27.1f || (us >= 31.8f && us < 58.9f)) ? -40.0f : 0.0f;
                    } else if (fl < 3 || (fl >= 6 && fl <= 8)) {
                        /* 2.35 us NTSC 0.5H equalizing pulses (realistic VBI!) */
                        ire = (us < 2.35f || (us >= 31.8f && us < 34.15f)) ? -40.0f : 0.0f;
                    } else if (us < 4.7f) {
                        ire = -40.0f;
                    } else if (us < 10.2f || fl < 20) {
                        ire = 0.0f;
                    } else {
                        ire = 20.0f + 60.0f * (float)((fl - 20) % 240) / 240.0f;
                    }
                    int v = (int)((ire - 20.0f) * 1.15f);
                    if (v < -120) v = -120;
                    if (v > 120) v = 120;
                    bb_i[p0 + k] = (int8_t)v;
                }
            }
            fm_cvbs_demod_t di;
            fm_cvbs_init(&di, 15360000u, 1);
            fm_cvbs_set_video_mode(&di, CVBS_VMODE_QUALITY);
            int ok_init = fm_cvbs_decode_field_tbc_i8(&di, bb_i + 4000u, 262144u);
            int strips_ok = 0;
            if (ok_init && di.tbc_has_vsync) {
                double v_abs_i = 4000.0 + di.tbc_vsync_off + 262.0 * di.tbc_L_exact;
                for (int f = 0; f < 4; f++) {
                    for (int k = 0; k < 4; k++) {
                        double Li = di.tbc_L_exact;
                        int y0 = k * 60, y1 = (k + 1) * 60;
                        uint32_t qs = (k == 0) ? (uint32_t)(v_abs_i - 6.0 * Li)
                                               : (uint32_t)(v_abs_i + (20.0 + (double)(y0 - 3)) * Li);
                        uint32_t qe = (k == 3) ? (uint32_t)(v_abs_i + (20.0 + 240.0 + 3.0) * Li)
                                               : (uint32_t)(v_abs_i + (20.0 + (double)(y1 + 5)) * Li);
                        double vr = v_abs_i - (double)qs;
                        if (qe < tot_samps && fm_cvbs_decode_strip_tbc_i8(&di, bb_i + qs, qe - qs, k, 4, &vr)) {
                            strips_ok++;
                            if (k == 0) v_abs_i = (double)qs + vr;
                        } else {
                            f = 99; break;
                        }
                    }
                    v_abs_i += 262.0 * di.tbc_L_exact; /* exact integer step matching s2_sdr_daemon! */
                }
            }
            printf("TEST11 INTERLACED 4-FIELD STRIP4:    init=%d strips_ok=%d/16 L=%.3f\n",
                   ok_init, strips_ok, di.tbc_L_exact);
            if (!ok_init || strips_ok != 16) {
                fprintf(stderr, "FAIL TEST11 (interlaced 4-field continuous-H STRIP4)\n");
                failures++;
            }

            /* 7f. 6-Strip Pause-Immune Beam-Racing Endurance Test (AnalG3N v9.2):
             *     Splice a 6.0000 ms (92,160-sample) Sparrow2 TDD pause directly into the middle
             *     of a continuous multi-field stream, run 6-strip beam-racing (40 lines/strip = 2.54 ms!),
             *     and verify it tracks the pause (rc==2) and decodes post-pause strips (rc==1) with
             *     ZERO fallback to full-field TBC! */
            uint32_t cut_p = (uint32_t)(525.0 * L_i + 80.0 * L_i); /* mid-field 2 */
            uint32_t p6_len = tot_samps - 92160u;
            int8_t *bb_p6 = (int8_t *)malloc(p6_len);
            memcpy(bb_p6, bb_i, cut_p);
            memcpy(bb_p6 + cut_p, bb_i + cut_p + 92160u, p6_len - cut_p);

            fm_cvbs_demod_t d6;
            fm_cvbs_init(&d6, 15360000u, 1);
            fm_cvbs_set_video_mode(&d6, CVBS_VMODE_QUALITY);
            int ok6_init = fm_cvbs_decode_field_tbc_i8(&d6, bb_p6 + 4000u, 262144u);
            int s6_ok = 0, s6_ptrk = 0, s6_fail = 0;
            if (ok6_init && d6.tbc_has_vsync) {
                double v6 = 4000.0 + d6.tbc_vsync_off + 262.0 * d6.tbc_L_exact;
                int k = 0;
                for (int step = 0; step < 18; step++) {
                    double L6 = d6.tbc_L_exact;
                    int y0 = k * 40, y1 = (k + 1) * 40;
                    uint32_t qs = (k == 0) ? (uint32_t)(v6 - 6.0 * L6)
                                           : (uint32_t)(v6 + (20.0 + (double)(y0 - 3)) * L6);
                    uint32_t qe = (k == 5) ? (uint32_t)(v6 + (20.0 + 240.0 + 2.5) * L6)
                                           : (uint32_t)(v6 + (20.0 + (double)(y1 + 3.5)) * L6);
                    if (qe >= p6_len) break;
                    double vr = v6 - (double)qs;
                    int rc6 = fm_cvbs_decode_strip_tbc_i8(&d6, bb_p6 + qs, qe - qs, k, 6, &vr);
                    if (rc6 == 1) {
                        s6_ok++;
                        v6 = (double)qs + vr;
                        if (k == 5) { v6 += 262.0 * d6.tbc_L_exact; k = 0; }
                        else k++;
                    } else if (rc6 == 2 || rc6 == 3) {
                        if (rc6 == 3) s6_ok++;
                        s6_ptrk++;
                        double nv = (double)qs + vr;
                        double fstep = 262.0 * L6;
                        double pfloor = (double)qe - 2.0 * L6;
                        while (nv + (20.0 + 240.0 + 2.5) * L6 < pfloor + 40.0 * L6) nv += fstep;
                        int pk = -1;
                        for (int j = 0; j < 6; j++) {
                            double jks = (j == 0) ? (nv - 10.0 * L6) : (nv + (20.0 + (double)(j * 40 - 3)) * L6);
                            double jke = (j == 5) ? (nv + (20.0 + 240.0 + 2.5) * L6)
                                                  : (nv + (20.0 + (double)((j + 1) * 40 + 3.5)) * L6);
                            if (jke >= (double)qe && jks >= pfloor) { pk = j; break; }
                        }
                        if (pk >= 0) { v6 = nv; k = pk; }
                        else { while (nv - 10.0 * L6 < pfloor) nv += fstep; v6 = nv; k = 0; }
                    } else {
                        s6_fail++;
                        break;
                    }
                }
            }
            printf("TEST12 PAUSE-IMMUNE 6-STRIP TBC:     init=%d ok=%d ptrk=%d fail=%d\n",
                   ok6_init, s6_ok, s6_ptrk, s6_fail);
            if (!ok6_init || s6_ptrk < 1 || s6_ok < 12 || s6_fail != 0) {
                fprintf(stderr, "FAIL TEST12 (pause-immune 6-strip beam-racing)\n");
                failures++;
            }

            /* TEST 13: Jitter-immune STRIP4 endurance through TWO jittered Sparrow2 pauses
             * (+16 samples = +1.04 us AND -18 samples = -1.17 us — 8x real G3 jitter!) on interlaced NTSC! */
            uint32_t cut1 = (uint32_t)(380.0 * L_i), gap1 = 92160u + 16u;
            uint32_t cut2 = (uint32_t)(760.0 * L_i), gap2 = 92160u - 18u;
            uint32_t p4_len = tot_samps - gap1 - gap2;
            int8_t *bb_p4 = (int8_t *)malloc(p4_len);
            memcpy(bb_p4, bb_i, cut1);
            memcpy(bb_p4 + cut1, bb_i + cut1 + gap1, cut2 - cut1 - gap1);
            memcpy(bb_p4 + cut2 - gap1, bb_i + cut2 + gap2, tot_samps - cut2 - gap2);

            fm_cvbs_demod_t d4;
            fm_cvbs_init(&d4, 15360000u, 1);
            fm_cvbs_set_video_mode(&d4, CVBS_VMODE_QUALITY);
            int ok4_init = fm_cvbs_decode_field_tbc_i8(&d4, bb_p4 + 4000u, 262144u);
            int s4_ok = 0, s4_ptrk = 0, s4_fail = 0;
            if (ok4_init && d4.tbc_has_vsync) {
                double v4 = 4000.0 + d4.tbc_vsync_off + 262.0 * d4.tbc_L_exact;
                int fodd = 1;
                int k = 0;
                for (int step = 0; step < 20; step++) {
                    double L4 = d4.tbc_L_exact;
                    int y0 = k * 60, y1 = (k + 1) * 60;
                    uint32_t qs = (k == 0) ? (uint32_t)(v4 - 10.0 * L4)
                                           : (uint32_t)(v4 + (20.0 + (double)(y0 - 3)) * L4);
                    uint32_t qe = (k == 3) ? (uint32_t)(v4 + (20.0 + 240.0 + 2.5) * L4)
                                           : (uint32_t)(v4 + (20.0 + (double)(y1 + 3.5)) * L4);
                    if (qe >= p4_len) break;
                    double vr = v4 - (double)qs;
                    int rc4 = fm_cvbs_decode_strip_tbc_i8(&d4, bb_p4 + qs, qe - qs, k, 4, &vr);
                    if (rc4 == 1) {
                        s4_ok++;
                        v4 = (double)qs + vr;
                        if (k == 3) { v4 += (double)(262 + (fodd & 1)) * d4.tbc_L_exact; fodd ^= 1; k = 0; }
                        else k++;
                    } else if (rc4 == 2 || rc4 == 3) {
                        if (rc4 == 3) s4_ok++;
                        s4_ptrk++;
                        double nv = (double)qs + vr;
                        double pfloor = (double)qe - 2.0 * L4;
                        while (nv + (20.0 + 240.0 + 2.5) * L4 < pfloor + 60.0 * L4) {
                            nv += (double)(262 + (fodd & 1)) * L4;
                            fodd ^= 1;
                        }
                        int pk = -1;
                        for (int j = 0; j < 4; j++) {
                            double jks = (j == 0) ? (nv - 10.0 * L4) : (nv + (20.0 + (double)(j * 60 - 3)) * L4);
                            double jke = (j == 3) ? (nv + (20.0 + 240.0 + 2.5) * L4)
                                                  : (nv + (20.0 + (double)((j + 1) * 60 + 3.5)) * L4);
                            if (jke >= (double)qe && jks >= pfloor) { pk = j; break; }
                        }
                        if (pk >= 0) { v4 = nv; k = pk; }
                        else {
                            while (nv - 10.0 * L4 < pfloor) {
                                nv += (double)(262 + (fodd & 1)) * L4;
                                fodd ^= 1;
                            }
                            v4 = nv; k = 0;
                        }
                    } else {
                        s4_fail++;
                        break;
                    }
                }
            }
            printf("TEST13 JITTERED-PAUSE 4-STRIP TBC:   init=%d ok=%d ptrk=%d fail=%d\n",
                   ok4_init, s4_ok, s4_ptrk, s4_fail);
            if (!ok4_init || s4_ptrk < 2 || s4_ok < 8 || s4_fail != 0) {
                fprintf(stderr, "FAIL TEST13 (jittered-pause 4-strip beam-racing)\n");
                failures++;
            }

            /* TEST 26: gap fill (ported from djAI). The hook keeps the timeline across the 6.000 ms DMA
             * seize and the daemon blanks the run, so the strip loop must coast across hole strips (err 9),
             * never pause-track (no time jump), decode strip 0 on the predicted origin when the hole hides
             * its V-sync, and leave the hole's rows to the concealment (row_ok = 0). */
            {
                int8_t *bb_g = (int8_t *)malloc(tot_samps);
                memcpy(bb_g, bb_i, tot_samps);
                fm_cvbs_demod_t dg;
                fm_cvbs_init(&dg, 15360000u, 1);
                fm_cvbs_set_video_mode(&dg, CVBS_VMODE_QUALITY);
                int okg_init = fm_cvbs_decode_field_tbc_i8(&dg, bb_g + 4000u, 262144u);
                const int blank = (int)(dg.tbc_frame_blank + (dg.tbc_frame_blank >= 0.0f ? 0.5f : -0.5f));
                /* hole 1 mid-field (field at line 787: rows ~78..174), hole 2 over the V-sync at line 1050 */
                const uint32_t hs1 = (uint32_t)((787.0 + 100.0) * L_i), hs2 = (uint32_t)((1050.0 - 40.0) * L_i);
                const uint32_t hlen = 92160u;
                for (uint32_t i = 0u; i < hlen; i++) {
                    bb_g[hs1 + i] = (int8_t)blank;
                    bb_g[hs2 + i] = (int8_t)blank;
                }
                int g_ok = 0, g_coast = 0, g_bad = 0, g_pred = 0, g_rows_leak = -1;
                if (okg_init && dg.tbc_has_vsync) {
                    double vg = 4000.0 + dg.tbc_vsync_off + 262.0 * dg.tbc_L_exact;
                    int fodd = 1, k = 0;
                    for (int step = 0; step < 24; step++) {
                        double Lg = dg.tbc_L_exact;
                        int y0 = k * 60, y1 = (k + 1) * 60;
                        uint32_t qs = (k == 0) ? (uint32_t)(vg - 10.0 * Lg)
                                               : (uint32_t)(vg + (20.0 + (double)(y0 - 3)) * Lg);
                        uint32_t qe = (k == 3) ? (uint32_t)(vg + (20.0 + 240.0 + 2.5) * Lg)
                                               : (uint32_t)(vg + (20.0 + (double)(y1 + 3.5)) * Lg);
                        if (qe >= tot_samps) break;
                        dg.hole_s = dg.hole_e = 0;
                        const uint32_t hss[2] = { hs1, hs2 };
                        for (int h = 0; h < 2; h++) {
                            if (hss[h] + hlen > qs && hss[h] < qe) {
                                dg.hole_s = (hss[h] > qs) ? (int)(hss[h] - qs) : 0;
                                dg.hole_e = (hss[h] + hlen < qe) ? (int)(hss[h] + hlen - qs) : (int)(qe - qs);
                            }
                        }
                        const int vs_in_hole = (k == 0 && dg.hole_e > dg.hole_s &&
                                                (double)(hs2 + hlen) > vg && (double)hs2 < vg);
                        double vr = vg - (double)qs;
                        int rc = fm_cvbs_decode_strip_tbc_i8(&dg, bb_g + qs, qe - qs, k, 4, &vr);
                        if (rc == 1) {
                            g_ok++;
                            vg = (double)qs + vr;
                            if (vs_in_hole) {
                                g_pred++;
                                g_rows_leak = 0;
                                for (int y = 0; y < 30; y++) g_rows_leak += dg.row_ok[y] ? 1 : 0;   /* rows inside hole 2 */
                            }
                        } else if (rc == 0 && dg.tbc_last_err == 9) {
                            g_coast++;
                        } else {
                            g_bad++;   /* pause tracking (2/3) or a real failure: the timeline was intact */
                            break;
                        }
                        if (k == 3) { vg += (double)(262 + (fodd & 1)) * dg.tbc_L_exact; fodd ^= 1; k = 0; }
                        else k++;
                    }
                }
                dg.hole_s = dg.hole_e = 0;
                printf("TEST26 GAP-FILL HOLES (INTACT TIMELINE): init=%d ok=%d coast=%d bad=%d s0_pred=%d hole_rows_ok=%d\n",
                       okg_init, g_ok, g_coast, g_bad, g_pred, g_rows_leak);
                if (!okg_init || g_bad != 0 || g_coast < 1 || g_ok + g_coast < 16 || g_pred != 1 || g_rows_leak != 0) {
                    fprintf(stderr, "FAIL TEST26 (gap-fill holes)\n");
                    failures++;
                }
                free(bb_g);
            }

            /* TEST 14: Realistic G3 10.000 ms ON / 6.0000 ms OFF rapid-pause stress test!
             * Synthesizes 15 continuous interlaced NTSC fields (with 2.35 us equalizing pulses)
             * and slices out 6.0000 ms pauses every 10.000 ms (so ~36% of fields have V-sync
             * completely swallowed by a pause!). Pre-fills fb with a sentinel before every
             * TBC and STRIP4 render and verifies EVERY rendered active line matches the clean
             * reference ramp within +/-22 luma counts (catching even a 25-line vertical roll!). */
            const uint32_t r_lines = 4000u;
            const uint32_t r_full  = (uint32_t)((double)r_lines * L_i) + 4096u;
            int8_t *bb_full14 = (int8_t *)malloc(r_full);
            memset(bb_full14, 0, r_full);
            for (uint32_t ln = 0u; ln < r_lines; ln++) {
                /* Exact 262 / 263 alternating field starts */
                int f_idx = (int)((double)ln / 262.5);
                int f_st  = (f_idx / 2) * 525 + (f_idx & 1) * 262;
                int fl    = (int)ln - f_st;
                if (fl < 0) { f_idx--; f_st = (f_idx / 2) * 525 + (f_idx & 1) * 262; fl = (int)ln - f_st; }
                int p0 = (int)((double)ln * L_i + 0.5);
                int iL_i = (int)(L_i + 0.5);
                for (int kk = 0; kk < iL_i && (uint32_t)(p0 + kk) < r_full; kk++) {
                    float us = (float)kk / 15.36f;
                    float ire;
                    if (fl >= 3 && fl <= 5) {
                        ire = (us < 27.1f || (us >= 31.8f && us < 58.9f)) ? -40.0f : 0.0f;
                    } else if (fl < 3 || (fl >= 6 && fl <= 8)) {
                        ire = (us < 2.35f || (us >= 31.8f && us < 34.15f)) ? -40.0f : 0.0f;
                    } else if (us < 4.7f) {
                        ire = -40.0f;
                    } else if (us < 10.2f || fl < 20) {
                        ire = 0.0f;
                    } else {
                        ire = 15.0f + 70.0f * (float)((fl - 20) % 240) / 240.0f;
                    }
                    int v = (int)((ire - 20.0f) * 1.15f);
                    if (v < -120) v = -120;
                    if (v > 120) v = 120;
                    bb_full14[p0 + kk] = (int8_t)v;
                }
            }
            /* Decode one clean un-paused field to establish exact per-row reference luma */
            fm_cvbs_demod_t dr_ref;
            fm_cvbs_init(&dr_ref, 15360000u, 1);
            fm_cvbs_set_video_mode(&dr_ref, CVBS_VMODE_QUALITY);
            fm_cvbs_decode_field_tbc_i8(&dr_ref, bb_full14 + 4000u, 262144u);
            double ref_row_y[240];
            for (int y = 0; y < 240; y++) {
                double sum = 0.0;
                for (int x = 160; x < 480; x += 4) sum += (double)((dr_ref.fb[y * 640 + x] >> 8) & 0xff);
                ref_row_y[y] = sum / 80.0;
            }

            /* Slice with 10.000 ms ON / 6.0000 ms OFF Sparrow2 pauses */
            int8_t *bb_rap = (int8_t *)malloc(r_full);
            uint32_t r_out = 0u, r_in = 0u;
            while (r_in + 153600u <= r_full) {
                memcpy(bb_rap + r_out, bb_full14 + r_in, 153600u);
                r_out += 153600u;
                r_in  += 153600u + 92160u;
            }
            free(bb_full14);

            const uint32_t SENTINEL = 0xFF01FE01u;
            fm_cvbs_demod_t dr;
            fm_cvbs_init(&dr, 15360000u, 1);
            fm_cvbs_set_video_mode(&dr, CVBS_VMODE_QUALITY);
            int r_tbc_ok = 0, r_tbc_lines = 0, r_v_bad = 0;
            int r_s4_ok = 0, r_s4_ptrk = 0, r_s4_lines = 0;
            double max_row_err = 0.0;
            double first_v_abs = -1.0;
            double first_sfloor = 0.0;
            uint32_t first_pos = 0u;

            for (uint32_t pos = 0u; pos + 262144u <= r_out; pos += 65536u) {
                for (int i = 0; i < 640 * 240; i++) dr.fb[i] = SENTINEL;
                int ok = fm_cvbs_decode_field_tbc_i8(&dr, bb_rap + pos, 262144u);
                if (ok && dr.tbc_has_vsync) {
                    r_tbc_ok++;
                    int bad_here = 0;
                    for (int y = 12; y < 228; y++) {
                        uint32_t c_mid = dr.fb[y * 640 + 320];
                        int mr = (int)((c_mid >> 16) & 0xff), mg = (int)((c_mid >> 8) & 0xff);
                        if (mg - mr > 40 || mr - mg > 40) continue; /* untouched green sentinel */
                        double sum = 0.0;
                        for (int x = 160; x < 480; x += 4) sum += (double)((dr.fb[y * 640 + x] >> 8) & 0xff);
                        double got = sum / 80.0;
                        double err = fabs(got - ref_row_y[y]);
                        if (err > max_row_err) max_row_err = err;
                        r_tbc_lines++;
                        if (err > 25.0) {
                            if (bad_here == 0)
                                fprintf(stderr, "  TEST14 TBC V-ROLL @ pos=%u y=%d: got=%.1f exp=%.1f\n",
                                        pos, y, got, ref_row_y[y]);
                            bad_here++;
                        }
                    }
                    if (bad_here > 4) r_v_bad++;
                    if (first_v_abs < 0.0) {
                        first_v_abs = (double)pos + dr.tbc_vsync_off;
                        first_sfloor = (double)pos + dr.tbc_last_seg_lo;
                        first_pos = pos;
                    }
                }
            }

            /* Now run STRIP4 continuously across the entire 15-field rapid-pause stream! */
            if (first_v_abs >= 0.0) {
                fm_cvbs_init(&dr, 15360000u, 1);
                fm_cvbs_set_video_mode(&dr, CVBS_VMODE_QUALITY);
                int ok_i14 = fm_cvbs_decode_field_tbc_i8(&dr, bb_rap + first_pos, 262144u);
                if (ok_i14 && dr.tbc_has_vsync) {
                    double vr_abs = (double)first_pos + dr.tbc_vsync_off;
                    double Lr = dr.tbc_L_exact;
                    double sfloor = (double)first_pos + dr.tbc_last_seg_lo;
                    int fodd = 0, k = 0;
                    while (vr_abs + (20.0 + 240.0 + 2.5) * Lr < (double)(first_pos + 262144u) - 15.0 * Lr) {
                        vr_abs += (double)(262 + (fodd & 1)) * Lr; fodd ^= 1;
                    }
                    int pk = -1;
                    for (int j = 0; j < 4; j++) {
                        double jks = (j == 0) ? (vr_abs - 10.0 * Lr) : (vr_abs + (20.0 + (double)(j * 60 - 3)) * Lr);
                        double jke = (j == 3) ? (vr_abs + (20.0 + 240.0 + 2.5) * Lr)
                                              : (vr_abs + (20.0 + (double)((j + 1) * 60 + 3.5)) * Lr);
                        if (jke >= (double)(first_pos + 262144u) - 15.0 * Lr && jks >= sfloor) { pk = j; break; }
                    }
                    if (pk >= 0) k = pk;
                    else {
                        while (vr_abs - 10.0 * Lr < sfloor) { vr_abs += (double)(262 + (fodd & 1)) * Lr; fodd ^= 1; }
                        k = 0;
                    }
                    for (int step = 0; step < 64; step++) {
                        Lr = dr.tbc_L_exact;
                        int y0 = k * 60, y1 = (k + 1) * 60;
                        uint32_t qs = (k == 0) ? (uint32_t)(vr_abs - 10.0 * Lr)
                                               : (uint32_t)(vr_abs + (20.0 + (double)(y0 - 3)) * Lr);
                        uint32_t qe = (k == 3) ? (uint32_t)(vr_abs + (20.0 + 240.0 + 2.5) * Lr)
                                               : (uint32_t)(vr_abs + (20.0 + (double)(y1 + 3.5)) * Lr);
                        if (qe >= r_out) break;
                        for (int y = y0; y < y1; y++)
                            for (int x = 0; x < 640; x++) dr.fb[y * 640 + x] = SENTINEL;
                        double vr = vr_abs - (double)qs;
                        int rcr = fm_cvbs_decode_strip_tbc_i8(&dr, bb_rap + qs, qe - qs, k, 4, &vr);
                        if (rcr == 1 || rcr == 3) {
                            r_s4_ok++;
                            int bad_s = 0;
                            for (int y = (y0 < 12 ? 12 : y0); y < (y1 > 228 ? 228 : y1); y++) {
                                uint32_t c_mid = dr.fb[y * 640 + 320];
                                int mr = (int)((c_mid >> 16) & 0xff), mg = (int)((c_mid >> 8) & 0xff);
                                if (mg - mr > 40 || mr - mg > 40) continue; /* untouched green sentinel */
                                double sum = 0.0;
                                for (int x = 160; x < 480; x += 4) sum += (double)((dr.fb[y * 640 + x] >> 8) & 0xff);
                                double got = sum / 80.0;
                                double err = fabs(got - ref_row_y[y]);
                                if (err > max_row_err) max_row_err = err;
                                r_s4_lines++;
                                if (err > 25.0) {
                                    if (bad_s == 0)
                                        fprintf(stderr, "  TEST14 STRIP4 V-ROLL @ step=%d k=%d rcr=%d qs=%u qe=%u vr_abs=%.1f y=%d: got=%.1f exp=%.1f\n",
                                                step, k, rcr, qs, qe, vr_abs, y, got, ref_row_y[y]);
                                    bad_s++;
                                }
                            }
                            if (bad_s > 4) r_v_bad++;
                        }
                        if (rcr == 1) {
                            vr_abs = (double)qs + vr;
                            if (k == 3) { vr_abs += (double)(262 + (fodd & 1)) * dr.tbc_L_exact; fodd ^= 1; k = 0; }
                            else k++;
                        } else if (rcr == 2 || rcr == 3) {
                            r_s4_ptrk++;
                            double nv = (double)qs + vr;
                            double pfloor = (double)qe - 2.0 * Lr;
                            while (nv + (20.0 + 240.0 + 2.5) * Lr < pfloor + 60.0 * Lr) {
                                nv += (double)(262 + (fodd & 1)) * Lr; fodd ^= 1;
                            }
                            int npk = -1;
                            for (int j = 0; j < 4; j++) {
                                double jks = (j == 0) ? (nv - 10.0 * Lr) : (nv + (20.0 + (double)(j * 60 - 3)) * Lr);
                                double jke = (j == 3) ? (nv + (20.0 + 240.0 + 2.5) * Lr)
                                                      : (nv + (20.0 + (double)((j + 1) * 60 + 3.5)) * Lr);
                                if (jke >= (double)qe && jks >= pfloor) { npk = j; break; }
                            }
                            if (npk >= 0) { vr_abs = nv; k = npk; }
                            else {
                                while (nv - 10.0 * Lr < pfloor) { nv += (double)(262 + (fodd & 1)) * Lr; fodd ^= 1; }
                                vr_abs = nv; k = 0;
                            }
                        } else {
                            /* Pause dropped lock — re-acquire cleanly via full-field TBC */
                            uint32_t rp = qs;
                            if (rp + 262144u > r_out) break;
                            if (!fm_cvbs_decode_field_tbc_i8(&dr, bb_rap + rp, 262144u) || !dr.tbc_has_vsync) break;
                            vr_abs = (double)rp + dr.tbc_vsync_off;
                            double rf = (double)rp + dr.tbc_last_seg_lo;
                            while (vr_abs - 10.0 * dr.tbc_L_exact < rf) { vr_abs += (double)(262 + (fodd & 1)) * dr.tbc_L_exact; fodd ^= 1; }
                            k = 0;
                        }
                    }
                }
            }
            (void)first_sfloor;
            printf("TEST14 RAPID 10ms/6ms ZERO-ROLL:     tbc_ok=%d(%dln) s4_ok=%d(%dln) ptrk=%d max_err=%.1f v_roll_bad=%d\n",
                   r_tbc_ok, r_tbc_lines, r_s4_ok, r_s4_lines, r_s4_ptrk, max_row_err, r_v_bad);
            if (r_tbc_ok < 10 || r_s4_ok < 10 || r_v_bad != 0) {
                fprintf(stderr, "FAIL TEST14 (rapid 10ms/6ms zero-roll)\n");
                failures++;
            }

            /* TEST 15: High-Luma White Desaturation & Zero-Green-Halo Test (QUALITY mode):
             * Synthesizes an NTSC scene with an overbright white light (115 IRE) contaminated
             * with strong green cross-color (negative U & V subcarrier leakage) next to a normal
             * vivid red block (50 IRE), verifying QUALITY suppresses green halos on bright white
             * (max_gex <= 8) while preserving vivid saturated mid-tone color (red_ex >= 80)! */
            {
                const uint32_t ns15 = 327680u;
                int8_t *bb15 = (int8_t *)calloc(ns15, 1);
                const double fsc15 = 3579545.454545;
                for (int ln = 0; ln < 320; ln++) {
                    int fl = ln % 262;
                    int p0 = (int)((double)ln * L_i + 0.5);
                    int iL = (int)(L_i + 0.5);
                    int y  = fl - 20;
                    for (int kk = 0; kk < iL && (uint32_t)(p0 + kk) < ns15; kk++) {
                        double t_abs = (double)(p0 + kk) / fs_i;
                        double us    = (double)kk / 15.36;
                        double ire   = 0.0;
                        if (fl >= 3 && fl <= 5) {
                            ire = (us < 27.1 || (us >= 31.8 && us < 58.9)) ? -40.0 : 0.0;
                        } else if (us < 4.7) {
                            ire = -40.0;
                        } else if (us >= 5.3 && us < 7.8) {
                            ire = -20.0 * cos(TWO_PI * fsc15 * t_abs);
                        } else if (us >= 9.75 && us < 62.15 && y >= 0 && y < 240) {
                            double px = (us - 9.75) / 52.4 * 640.0;
                            double ph = TWO_PI * fsc15 * t_abs;
                            if (px >= 120 && px <= 300 && y >= 60 && y <= 160) {
                                /* Overbright white light + harsh artificial green cross-color (-U, -V) */
                                ire = 112.0 + (-24.0 * cos(ph) + 28.0 * sin(ph));
                            } else if (px >= 360 && px <= 520 && y >= 60 && y <= 160) {
                                /* Normal mid-tone vivid red (U=-12.5, V=+37.0 -> vivid red!) */
                                ire = 34.0 + (-12.5 * cos(ph) - 37.0 * sin(ph));
                            } else {
                                ire = 15.0;
                            }
                        }
                        int v = (int)((ire - 25.0) * 1.05);
                        if (v < -127) v = -127;
                        if (v >  127) v =  127;
                        bb15[p0 + kk] = (int8_t)v;
                    }
                }
                fm_cvbs_demod_t d15;
                fm_cvbs_init(&d15, 15360000u, 1);
                fm_cvbs_set_video_mode(&d15, CVBS_VMODE_QUALITY);
                int ok15 = fm_cvbs_decode_field_tbc_i8(&d15, bb15, ns15);
                int max_gex = -999, red_ex_sum = 0, red_cnt = 0;
                for (int y = 75; y <= 145; y++) {
                    for (int x = 140; x <= 280; x++) {
                        uint32_t c = d15.fb[y * 640 + x];
                        int r = (int)((c >> 16) & 255), g = (int)((c >> 8) & 255), b = (int)(c & 255);
                        int gex = g - ((r + b) >> 1);
                        if (gex > max_gex) max_gex = gex;
                    }
                    for (int x = 385; x <= 495; x++) {
                        uint32_t c = d15.fb[y * 640 + x];
                        int r = (int)((c >> 16) & 255), g = (int)((c >> 8) & 255), b = (int)(c & 255);
                        red_ex_sum += r - ((g + b) >> 1);
                        red_cnt++;
                    }
                }
                int avg_red = red_cnt ? (red_ex_sum / red_cnt) : 0;
                printf("TEST15 HIGH-LUMA ZERO-GREEN-HALO:    ok=%d clr=%d white_max_gex=%+d vivid_red_ex=%+d\n",
                       ok15, d15.color_locked, max_gex, avg_red);
                if (!ok15 || !d15.color_locked || max_gex > 8 || avg_red < 80) {
                    fprintf(stderr, "FAIL TEST15 (high-luma zero-green-halo)\n");
                    failures++;
                }
                free(bb15);
            }

            /* TEST 16: RapidFIRE Weak-Signal Flywheel & Auto-Color-Killer Test:
             * Locks on clean interlaced fields, then feeds a heavily degraded long-range field
             * with 50% of H-sync pulses obliterated + weakened V-sync + 8% FM click spikes,
             * verifying STRIP4 stays locked on all 4 strips (4/4), Auto-Color-Killer cleanly
             * suppresses noisy rainbow chroma, AND pure white noise (VTX OFF) still rejects (0/4)! */
            {
                const uint32_t ns16 = 327680u;
                int8_t *bb16_clean = (int8_t *)calloc(ns16, 1);
                int8_t *bb16_snow  = (int8_t *)calloc(ns16, 1);
                int8_t *bb16_dead  = (int8_t *)calloc(ns16, 1);
                const double fsc16 = 3579545.454545;
                uint32_t rng16 = 0x9e3779b9u;
                for (int ln = 0; ln < 320; ln++) {
                    int fl = ln % 262;
                    int p0 = (int)((double)ln * L_i + 0.5);
                    int iL = (int)(L_i + 0.5);
                    int y  = fl - 20;
                    int kill_hs = ((ln & 1) == 1); /* Wipe out 50% of H-sync pulses in snow! */
                    for (int kk = 0; kk < iL && (uint32_t)(p0 + kk) < ns16; kk++) {
                        double t_abs = (double)(p0 + kk) / fs_i;
                        double us    = (double)kk / 15.36;
                        double ire   = 0.0;
                        if (fl >= 3 && fl <= 5) {
                            ire = (us < 27.1 || (us >= 31.8 && us < 58.9)) ? -40.0 : 0.0;
                        } else if (us < 4.7) {
                            ire = -40.0;
                        } else if (us >= 5.3 && us < 7.8) {
                            ire = -20.0 * cos(TWO_PI * fsc16 * t_abs);
                        } else if (us >= 9.75 && us < 62.15 && y >= 0 && y < 240) {
                            double ph = TWO_PI * fsc16 * t_abs;
                            ire = 50.0 + 25.0 * cos(ph);
                        }
                        int vc = (int)((ire - 25.0) * 1.05);
                        if (vc < -127) vc = -127; else if (vc > 127) vc = 127;
                        bb16_clean[p0 + kk] = (int8_t)vc;

                        /* Snowy weak-signal version: obliterate every other H-sync + corrupt V-sync + 8% spikes */
                        rng16 = rng16 * 1664525u + 1013904223u;
                        int n8 = (int)((rng16 >> 24) & 31u) - 16;
                        int vs = vc + n8;
                        if (kill_hs && us < 4.7 && !(fl >= 3 && fl <= 5)) vs = 10 + n8;
                        if (fl >= 3 && fl <= 5 && ((kk / 16) & 1)) vs = 5 + n8; /* weaken V-sync duty by 50%! */
                        if (((rng16 >> 16) & 15u) == 0u) vs = ((rng16 & 1u) ? 120 : -120); /* ~6.25% FM clicks */
                        if (vs < -127) vs = -127; else if (vs > 127) vs = 127;
                        bb16_snow[p0 + kk] = (int8_t)vs;
                    }
                }
                for (uint32_t k = 0; k < ns16; k++) {
                    rng16 = rng16 * 1664525u + 1013904223u;
                    bb16_dead[k] = (int8_t)((int)((rng16 >> 24) & 255u) - 128);
                }

                fm_cvbs_demod_t d16;
                fm_cvbs_init(&d16, 15360000u, 1);
                fm_cvbs_set_video_mode(&d16, CVBS_VMODE_QUALITY);
                int ok16_init = 0;
                for (int w = 0; w < 5; w++) ok16_init = fm_cvbs_decode_field_tbc_i8(&d16, bb16_clean, ns16);
                double vr16 = d16.tbc_vsync_off;
                double L16  = d16.tbc_L_exact;
                /* Advance click_rate as if flying into deep snow */
                d16.click_rate = 0.085f;
                int snow_ok = 0, snow_clr = 0;
                for (int s = 0; s < 4; s++) {
                    double ws = (s == 0) ? (vr16 - 10.0 * L16) : (vr16 + (20.0 + (double)(s * 60 - 3)) * L16);
                    double we = (s == 3) ? (vr16 + (20.0 + 240.0 + 2.5) * L16)
                                         : (vr16 + (20.0 + (double)((s + 1) * 60 + 3.5)) * L16);
                    if (ws < 0.0) ws = 0.0;
                    uint32_t w0 = (uint32_t)ws, wlen = (uint32_t)(we - ws);
                    double vloc = vr16 - (double)w0;
                    int r = fm_cvbs_decode_strip_tbc_i8(&d16, bb16_snow + w0, wlen, s, 4, &vloc);
                    if (r == 1) { snow_ok++; if (d16.color_locked) snow_clr++; }
                }
                /* Now verify pure white noise (VTX OFF) does NOT false-lock! */
                int dead_ok = 0;
                for (int s = 0; s < 4; s++) {
                    double ws = (s == 0) ? (vr16 - 10.0 * L16) : (vr16 + (20.0 + (double)(s * 60 - 3)) * L16);
                    double we = (s == 3) ? (vr16 + (20.0 + 240.0 + 2.5) * L16)
                                         : (vr16 + (20.0 + (double)((s + 1) * 60 + 3.5)) * L16);
                    if (ws < 0.0) ws = 0.0;
                    uint32_t w0 = (uint32_t)ws, wlen = (uint32_t)(we - ws);
                    double vloc = vr16 - (double)w0;
                    int r = fm_cvbs_decode_strip_tbc_i8(&d16, bb16_dead + w0, wlen, s, 4, &vloc);
                    if (r > 0) dead_ok++;
                }
                printf("TEST16 WEAK-SIGNAL FLYWHEEL+CKILL:   init=%d snow_s4=%d/4 clr_killed=%d dead_false=%d/4\n",
                       ok16_init, snow_ok, (snow_clr == 0) ? 1 : 0, dead_ok);
                if (!ok16_init || snow_ok < 4 || snow_clr != 0 || dead_ok != 0) {
                    fprintf(stderr, "FAIL TEST16 (weak-signal flywheel + auto-color-killer)\n");
                    failures++;
                }
                free(bb16_clean);
                free(bb16_snow);
                free(bb16_dead);
            }

            /* TEST17: Bit-accurate Cortex-M7 Dual-Antenna MRC verification (m7_fm_dual_coh_decim2_asm
             * @ 7.68 MSPS + m7_fm_dual_15m_asm @ 15.36 MSPS) on live-verified hardware 8 B/sample DMA layout
             * [A[k], B[k]] @ bw=4 with independent DC offsets, +137 deg static RF phase offset,
             * alternating -20 dB multipath nulls, ultra-fringe 0.0 dB C/N, and hot VTX +-4.5 MHz! */
            {
                const uint32_t N17 = 262144u;
                uint32_t *dma2 = (uint32_t *)malloc((size_t)N17 * 2u * sizeof(uint32_t));
                int8_t   *fm1a = (int8_t *)malloc(N17);
                int8_t   *fm2_15 = (int8_t *)malloc(N17);
                int8_t   *fm2_7  = (int8_t *)malloc(N17 / 2u);
                uint32_t rng17 = 0x55aa1234u;
                const double fs17 = 15360000.0;
                const double L17  = fs17 / 15734.265734265734;
                const double fsc17 = 3579545.454545;
                int mp_1a_ok = 0, mp_2c_ok = 0, mp_2b_ok = 0, mp_2c_clr = 0;
                int fr_1a_ok = 0, fr_2b_ok = 0;
                int hv_2c_ok = 0, hv_2b_ok = 0;
                uint32_t mp_1a_hs = 0u, mp_2c_hs = 0u, mp_2b_hs = 0u, fr_2b_hs = 0u, hv_2c_hs = 0u, hv_2b_hs = 0u;
                float mp_1a_cr = 0.0f, mp_2c_cr = 0.0f, hv_2b_cr = 1.0f;

                /* 3 scenarios: 0=multipath -20dB nulls (12dB), 1=ultra-fringe 0.0dB, 2=hot VTX +-4.5MHz (6dB) */
                for (int sc = 0; sc < 3; sc++) {
                    double cnr_db = (sc == 0) ? 12.0 : ((sc == 1) ? 0.0 : 6.0);
                    double dev_m  = (sc == 2) ? 4.5 : 3.2;
                    double df_hz  = (sc == 2) ? 400000.0 : 120000.0;
                    int    mpath  = (sc == 0) ? 1 : 0;
                    double amp0   = 120.0 * sqrt(2.0 * pow(10.0, cnr_db / 10.0));
                    double ph17   = 0.0;
                    int64_t siA = 0, sqA = 0, siB = 0, sqB = 0;

                    for (uint32_t k = 0u; k < N17; k++) {
                        int ln = (int)((double)k / L17);
                        double us = ((double)k - (double)ln * L17) * 1e6 / fs17;
                        double cvbs = 0.286;
                        if (ln >= 3 && ln < 6) {
                            cvbs = (us < 27.1 || (us >= 31.78 && us < 58.88)) ? 0.0 : 0.286;
                        } else if (us < 4.7) {
                            cvbs = 0.0;
                        } else if (us >= 5.3 && us < 7.8) {
                            cvbs = 0.286 + 0.143 * sin(TWO_PI * fsc17 * ((double)k / fs17) + 3.14159265359);
                        } else if (us >= 10.0 && us < 62.0) {
                            int bar = (int)(((us - 10.0) / 52.0) * 6.0);
                            static const double Y17[6] = {0.95, 0.80, 0.65, 0.50, 0.35, 0.20};
                            static const double U17[6] = {0.0, -0.25, 0.20, -0.15, 0.25, -0.10};
                            static const double V17[6] = {0.0,  0.10, -0.25, 0.25, 0.15,  0.20};
                            if (bar < 0) bar = 0; else if (bar > 5) bar = 5;
                            double sp = TWO_PI * fsc17 * ((double)k / fs17);
                            cvbs = 0.286 + 0.714 * Y17[bar] + 0.35 * (U17[bar] * sin(sp) + V17[bar] * cos(sp));
                        }
                        ph17 += TWO_PI * ((cvbs - 0.5) * (dev_m * 2.0e6) + df_hz) / fs17;
                        double gA = 1.0, gB = 1.0;
                        if (mpath) {
                            double fp = TWO_PI * (double)k / (80.0 * L17);
                            double sA = 0.5 + 0.5 * cos(fp), sB = 0.5 - 0.5 * cos(fp);
                            gA = 0.08 + 0.92 * sA * sA;
                            gB = 0.08 + 0.92 * sB * sB;
                        }
                        /* 4 independent Gaussian draws for I_A, Q_A, I_B, Q_B */
                        double n4[4];
                        for (int gi = 0; gi < 4; gi += 2) {
                            rng17 = rng17 * 1664525u + 1013904223u;
                            double u1 = ((double)(rng17 >> 8) + 1.0) / 16777217.0;
                            rng17 = rng17 * 1664525u + 1013904223u;
                            double u2 = ((double)(rng17 >> 8) + 1.0) / 16777217.0;
                            double r  = sqrt(-2.0 * log(u1));
                            n4[gi]     = r * cos(TWO_PI * u2);
                            n4[gi + 1] = r * sin(TWO_PI * u2);
                        }
                        double vAi = amp0 * gA * cos(ph17)         + 120.0 * n4[0] + 35.0;
                        double vAq = amp0 * gA * sin(ph17)         + 120.0 * n4[1] - 22.0;
                        double vBi = amp0 * gB * cos(ph17 + 2.391) + 120.0 * n4[2] - 41.0;
                        double vBq = amp0 * gB * sin(ph17 + 2.391) + 120.0 * n4[3] + 18.0;
                        if (vAi > 30000) vAi = 30000; else if (vAi < -30000) vAi = -30000;
                        if (vAq > 30000) vAq = 30000; else if (vAq < -30000) vAq = -30000;
                        if (vBi > 30000) vBi = 30000; else if (vBi < -30000) vBi = -30000;
                        if (vBq > 30000) vBq = 30000; else if (vBq < -30000) vBq = -30000;
                        int16_t iA = (int16_t)vAi, qA = (int16_t)vAq;
                        int16_t iB = (int16_t)vBi, qB = (int16_t)vBq;
                        siA += iA; sqA += qA; siB += iB; sqB += qB;
                        uint32_t wA = ((uint32_t)(uint16_t)iA) | ((uint32_t)(uint16_t)qA << 16);
                        uint32_t wB = ((uint32_t)(uint16_t)iB) | ((uint32_t)(uint16_t)qB << 16);
                        /* Live-verified Sparrow2 2-ant bw=4 hardware DMA beat: [A[k], B[k]] (8 B/sample!) */
                        dma2[2u * k + 0u] = wA;
                        dma2[2u * k + 1u] = wB;
                    }
                    int16_t dcAi = (int16_t)(siA / (int64_t)N17), dcAq = (int16_t)(sqA / (int64_t)N17);
                    int16_t dcBi = (int16_t)(siB / (int64_t)N17), dcBq = (int16_t)(sqB / (int64_t)N17);
                    uint64_t esA = 0, esB = 0;
                    for (uint32_t k = 0u; k < N17; k += 16u) {
                        int32_t dAi = (int16_t)(dma2[2u * k + 0u] & 0xffffu) - dcAi;
                        int32_t dAq = (int16_t)(dma2[2u * k + 0u] >> 16)     - dcAq;
                        int32_t dBi = (int16_t)(dma2[2u * k + 1u] & 0xffffu) - dcBi;
                        int32_t dBq = (int16_t)(dma2[2u * k + 1u] >> 16)     - dcBq;
                        esA += (uint64_t)(dAi < 0 ? -dAi : dAi) + (uint64_t)(dAq < 0 ? -dAq : dAq);
                        esB += (uint64_t)(dBi < 0 ? -dBi : dBi) + (uint64_t)(dBq < 0 ? -dBq : dBq);
                    }
                    uint32_t maA = (uint32_t)(esA / (2u * (N17 / 16u)));
                    uint32_t maB = (uint32_t)(esB / (2u * (N17 / 16u)));
                    uint32_t thr1  = (maA * maA) >> 4;
                    uint32_t thr7  = (maA * maA + maB * maB) >> 3;

                    /* Bit-accurate mirror of 1-ANT A (shsub16 + shadd16 + atan2 LUT + env blanker) */
                    {
                        int32_t pAi = 1, pAq = 0, rAi = 0, rAq = 0;
                        int8_t pb = 0;
                        for (uint32_t k = 0u; k < N17; k++) {
                            uint32_t wA = dma2[2u * k + 0u];
                            int32_t hAi = ((int32_t)(int16_t)(wA & 0xffffu) - (int32_t)dcAi) >> 1;
                            int32_t hAq = ((int32_t)(int16_t)(wA >> 16)     - (int32_t)dcAq) >> 1;
                            int32_t fAi = (hAi + rAi) >> 1, fAq = (hAq + rAq) >> 1;
                            rAi = hAi; rAq = hAq;
                            int32_t dot = fAi * pAi + fAq * pAq;
                            int32_t crs = fAq * pAi - fAi * pAq;
                            uint32_t mag = (uint32_t)(dot ^ (dot >> 31)) | (uint32_t)(crs ^ (crs >> 31));
                            if (mag >= thr1) {
                                int sh = 27 - __builtin_clz(mag | 16u);
                                pb = g_atan2_6x6[((uint32_t)(dot >> sh) & 63u) | (((uint32_t)(crs >> sh) & 63u) << 6)];
                            }
                            fm1a[k] = pb; pAi = fAi; pAq = fAq;
                        }
                    }
                    /* Bit-accurate mirror of zero-spill single-pass m7_fm_agc4_asm (256-samp block MRC + SMULBB+SSAT+USUB8!) */
                    {
                        uint32_t prev_a = 1u, prev_b = 1u;
                        int32_t re_ema = 0, im_ema = 0;
                        uint32_t ea_ema = (maA * maA) >> 5;
                        uint32_t eb_ema = (maB * maB) >> 5;
                        uint32_t dca = ((uint32_t)(uint16_t)dcAi) | ((uint32_t)(uint16_t)dcAq << 16);
                        uint32_t dcb = ((uint32_t)(uint16_t)dcBi) | ((uint32_t)(uint16_t)dcBq << 16);
                        for (uint32_t blk0 = 0u; blk0 < N17; blk0 += 256u) {
                            uint32_t blk_n = (N17 - blk0 > 256u) ? 256u : (N17 - blk0);
                            uint32_t step = (blk_n >= 16u) ? (blk_n >> 2) : 4u;
                            uint32_t ea = 0u, eb = 0u;
                            int32_t cre = 0, cim = 0;
                            for (uint32_t j = 0u; j < 4u && j * step < blk_n; j++) {
                                uint32_t wa = dma2[2u * (blk0 + j * step) + 0u];
                                uint32_t wb = dma2[2u * (blk0 + j * step) + 1u];
                                int32_t zai = ((int32_t)(int16_t)(wa & 0xffffu) - (int32_t)dcAi) >> 1;
                                int32_t zaq = ((int32_t)(int16_t)(wa >> 16)     - (int32_t)dcAq) >> 1;
                                int32_t zbi = ((int32_t)(int16_t)(wb & 0xffffu) - (int32_t)dcBi) >> 1;
                                int32_t zbq = ((int32_t)(int16_t)(wb >> 16)     - (int32_t)dcBq) >> 1;
                                ea  += (uint32_t)(zai * zai + zaq * zaq) >> 6;
                                eb  += (uint32_t)(zbi * zbi + zbq * zbq) >> 6;
                                cre += (zai * zbi + zaq * zbq) >> 6;
                                cim += (zaq * zbi - zai * zbq) >> 6;
                            }
                            ea_ema = (ea_ema * 3u + ea) >> 2;
                            eb_ema = (eb_ema * 3u + eb) >> 2;
                            re_ema = (re_ema * 7 + cre) >> 3;
                            im_ema = (im_ema * 7 + cim) >> 3;
                            uint32_t mode;
                            if (ea_ema >= (eb_ema << 1)) mode = 0u;
                            else if (eb_ema >= (ea_ema << 1)) mode = 1u;
                            else {
                                int32_t are = re_ema < 0 ? -re_ema : re_ema;
                                int32_t aim = im_ema < 0 ? -im_ema : im_ema;
                                if (are >= aim) mode = (re_ema >= 0) ? 2u : 3u;
                                else            mode = (im_ema >= 0) ? 4u : 5u;
                            }
                            uint32_t ez = (mode == 0u) ? ea_ema : ((mode == 1u) ? eb_ema : ((ea_ema + eb_ema) >> 1));
                            uint32_t rz = (uint32_t)sqrt((double)ez);
                            if (rz < 1u) rz = 1u;
                            int32_t agc_q10 = (int32_t)(((mode >= 2u) ? 6400u : 5632u) / rz);
                            if (agc_q10 < 1) agc_q10 = 1;
                            if (agc_q10 > 28672) agc_q10 = 28672;
                            int32_t dci = 0, dcq = 0;
                            uint8_t prev_ph = 0u;
                            for (int pass = 0; pass < 2; pass++) {
                                uint32_t wa = (pass == 0) ? dca : prev_a;
                                uint32_t wb = (pass == 0) ? dcb : prev_b;
                                int32_t ai = (int16_t)(wa & 0xffffu), aq = (int16_t)(wa >> 16);
                                int32_t bi = (int16_t)(wb & 0xffffu), bq = (int16_t)(wb >> 16);
                                int32_t ci, cq;
                                if (mode == 0u)      { ci = ai; cq = aq; }
                                else if (mode == 1u) { ci = bi; cq = bq; }
                                else if (mode == 2u) { ci = (ai + bi) >> 1; cq = (aq + bq) >> 1; }
                                else if (mode == 3u) { ci = (ai - bi) >> 1; cq = (aq - bq) >> 1; }
                                else if (mode == 4u) { ci = (ai - bq) >> 1; cq = (aq + bi) >> 1; }
                                else                 { ci = (ai + bq) >> 1; cq = (aq - bi) >> 1; }
                                if (pass == 0) { dci = ci; dcq = cq; }
                                else {
                                    int32_t xi = (((ci - dci) >> 1) * agc_q10) >> 10;
                                    int32_t xq = (((cq - dcq) >> 1) * agc_q10) >> 10;
                                    if (xi < -32) xi = -32; else if (xi > 31) xi = 31;
                                    if (xq < -32) xq = -32; else if (xq > 31) xq = 31;
                                    prev_ph = (uint8_t)g_atan2_6x6[((uint32_t)xi & 63u) | (((uint32_t)xq & 63u) << 6)];
                                }
                            }
                            for (uint32_t k = blk0; k < blk0 + blk_n; k++) {
                                uint32_t wa = dma2[2u * k + 0u], wb = dma2[2u * k + 1u];
                                int32_t ai = (int16_t)(wa & 0xffffu), aq = (int16_t)(wa >> 16);
                                int32_t bi = (int16_t)(wb & 0xffffu), bq = (int16_t)(wb >> 16);
                                int32_t ci, cq;
                                if (mode == 0u)      { ci = ai; cq = aq; }
                                else if (mode == 1u) { ci = bi; cq = bq; }
                                else if (mode == 2u) { ci = (ai + bi) >> 1; cq = (aq + bq) >> 1; }
                                else if (mode == 3u) { ci = (ai - bi) >> 1; cq = (aq - bq) >> 1; }
                                else if (mode == 4u) { ci = (ai - bq) >> 1; cq = (aq + bi) >> 1; }
                                else                 { ci = (ai + bq) >> 1; cq = (aq - bi) >> 1; }
                                int32_t xi = (((ci - dci) >> 1) * agc_q10) >> 10;
                                int32_t xq = (((cq - dcq) >> 1) * agc_q10) >> 10;
                                if (xi < -32) xi = -32; else if (xi > 31) xi = 31;
                                if (xq < -32) xq = -32; else if (xq > 31) xq = 31;
                                uint8_t ph_c = (uint8_t)g_atan2_6x6[((uint32_t)xi & 63u) | (((uint32_t)xq & 63u) << 6)];
                                fm2_15[k] = (int8_t)(uint8_t)(ph_c - prev_ph);
                                prev_ph = ph_c;
                            }
                            prev_a = dma2[2u * (blk0 + blk_n - 1u) + 0u];
                            prev_b = dma2[2u * (blk0 + blk_n - 1u) + 1u];
                        }
                    }
                    /* Bit-accurate mirror of m7_fm_dual_coh_decim2_asm @ 7.68 MSPS (2-transition MRC!) */
                    {
                        int32_t pAi = 1, pAq = 0, pBi = 1, pBq = 0;
                        int8_t pb = 0;
                        for (uint32_t k = 0u; k < N17 / 2u; k++) {
                            uint32_t wA0 = dma2[4u * k + 0u], wB0 = dma2[4u * k + 1u];
                            uint32_t wA1 = dma2[4u * k + 2u], wB1 = dma2[4u * k + 3u];
                            int32_t a0i = ((int32_t)(int16_t)(wA0 & 0xffffu) - (int32_t)dcAi) >> 1;
                            int32_t a0q = ((int32_t)(int16_t)(wA0 >> 16)     - (int32_t)dcAq) >> 1;
                            int32_t a1i = ((int32_t)(int16_t)(wA1 & 0xffffu) - (int32_t)dcAi) >> 1;
                            int32_t a1q = ((int32_t)(int16_t)(wA1 >> 16)     - (int32_t)dcAq) >> 1;
                            int32_t b0i = ((int32_t)(int16_t)(wB0 & 0xffffu) - (int32_t)dcBi) >> 1;
                            int32_t b0q = ((int32_t)(int16_t)(wB0 >> 16)     - (int32_t)dcBq) >> 1;
                            int32_t b1i = ((int32_t)(int16_t)(wB1 & 0xffffu) - (int32_t)dcBi) >> 1;
                            int32_t b1q = ((int32_t)(int16_t)(wB1 >> 16)     - (int32_t)dcBq) >> 1;
                            int32_t dot = (a0i * pAi + a0q * pAq) + (a1i * a0i + a1q * a0q)
                                        + (b0i * pBi + b0q * pBq) + (b1i * b0i + b1q * b0q);
                            int32_t crs = (a0q * pAi - a0i * pAq) + (a1q * a0i - a1i * a0q)
                                        + (b0q * pBi - b0i * pBq) + (b1q * b0i - b1i * b0q);
                            uint32_t mag = (uint32_t)(dot ^ (dot >> 31)) | (uint32_t)(crs ^ (crs >> 31));
                            if (mag >= thr7) {
                                int sh = 27 - __builtin_clz(mag | 16u);
                                pb = g_atan2_6x6[((uint32_t)(dot >> sh) & 63u) | (((uint32_t)(crs >> sh) & 63u) << 6)];
                            }
                            fm2_7[k] = pb; pAi = a1i; pAq = a1q; pBi = b1i; pBq = b1q;
                        }
                    }

                    fm_cvbs_demod_t *d17 = (fm_cvbs_demod_t *)malloc(sizeof(*d17));
                    fm_cvbs_init(d17, 15360000u, 1); fm_cvbs_set_video_mode(d17, CVBS_VMODE_QUALITY);
                    int ok1 = fm_cvbs_decode_field_tbc_i8(d17, fm1a, N17);
                    uint32_t hs1 = d17->hsync_count; float cr1 = d17->click_rate;
                    fm_cvbs_init(d17, 15360000u, 1); fm_cvbs_set_video_mode(d17, CVBS_VMODE_QUALITY);
                    int okc = fm_cvbs_decode_field_tbc_i8(d17, fm2_15, N17);
                    uint32_t hsc = d17->hsync_count; int clrc = d17->color_locked; float crc = d17->click_rate;
                    fm_cvbs_init(d17,  7680000u, 0); fm_cvbs_set_video_mode(d17, CVBS_VMODE_FAST_BW);
                    int okb = fm_cvbs_decode_field_tbc_i8(d17, fm2_7, N17 / 2u);
                    uint32_t hsb = d17->hsync_count; float crb = d17->click_rate;
                    free(d17);
                    if (sc == 0) {
                        mp_1a_ok = ok1; mp_1a_hs = hs1; mp_1a_cr = cr1;
                        mp_2c_ok = okc; mp_2c_hs = hsc; mp_2c_cr = crc; mp_2c_clr = clrc;
                        mp_2b_ok = okb; mp_2b_hs = hsb;
                    } else if (sc == 1) {
                        fr_1a_ok = ok1; fr_2b_ok = okb;
                        fr_2b_hs = hsb;
                    } else {
                        hv_2c_ok = okc; hv_2c_hs = hsc;
                        hv_2b_ok = okb; hv_2b_hs = hsb; hv_2b_cr = crb;
                    }
                }
                printf("TEST17 DUAL-ANT MRC (15M+7.68M):     mpath(1a=%d/%uhs/cr=%.3f -> 2c=%d/%uhs/clr%d/cr=%.4f 2b=%d/%uhs) fringe0dB(1a=%d -> 2b=%d/%uhs) hotVTX(2c=%d/%uhs 2b=%d/%uhs cr=%.4f)\n",
                       mp_1a_ok, mp_1a_hs, mp_1a_cr, mp_2c_ok, mp_2c_hs, mp_2c_clr, mp_2c_cr, mp_2b_ok, mp_2b_hs,
                       fr_1a_ok, fr_2b_ok, fr_2b_hs,
                       hv_2c_ok, hv_2c_hs, hv_2b_ok, hv_2b_hs, hv_2b_cr);
                int mp_beats_1a = (!mp_1a_ok || mp_2c_hs > mp_1a_hs + 40u || mp_1a_cr > mp_2c_cr * 5.0f + 0.02f);
                if (!mp_beats_1a || !mp_2c_ok || mp_2c_hs < 250u || !mp_2c_clr || mp_2c_cr > 0.025f ||
                    !mp_2b_ok || mp_2b_hs < 250u ||
                    fr_1a_ok != 0 || !fr_2b_ok || fr_2b_hs < 120u ||
                    !hv_2c_ok || hv_2c_hs < 200u ||
                    !hv_2b_ok || hv_2b_hs < 250u || hv_2b_cr > 0.01f) {
                    fprintf(stderr, "FAIL TEST17 (dual-antenna MRC verification)\n");
                    failures++;
                }
                free(dma2);
                free(fm1a);
                free(fm2_15);
                free(fm2_7);
            }

            /* TEST18: True Half-Line Interlace Parity (PAL 625i + NTSC 525i + 240p) & 4-Mode Deinterlacer
             * (BOB, ELA, WEAVE, ADAPTIVE YADIF-lite) — verifies parity alternation, static 480i detail,
             * diagonal ELA gain, zero motion combing in ADAPTIVE, 4:3/16:9 band equality, and blit speed! */
            {
                int pal_par[4] = { -1, -1, -1, -1 }, ntsc_par[4] = { -1, -1, -1, -1 }, p240_par[4] = { -1, -1, -1, -1 };
                int pal_isc = 0, ntsc_isc = 0, p240_isc = 0;

                /* 18a. True 525i NTSC (262.5 L/f) & 625i PAL (312.5 L/f) + 240p progressive parity checks */
                for (int mode_p = 0; mode_p < 3; mode_p++) {
                    const int is_pal_t = (mode_p == 1) ? 1 : 0;
                    const int is_prog  = (mode_p == 2) ? 1 : 0;
                    const double fs_t  = 15360000.0;
                    const double L_t   = fs_t / (is_pal_t ? 15625.0 : 15734.265734265734);
                    const double fl_f  = is_pal_t ? (is_prog ? 312.0 : 312.5) : (is_prog ? 262.0 : 262.5);
                    const double tot_l = fl_f * 6.0 + 40.0;
                    const uint32_t ns  = (uint32_t)(tot_l * L_t) + 4096u;
                    int8_t *buf = (int8_t *)malloc(ns);
                    if (!buf) { failures++; break; }
                    for (uint32_t i = 0u; i < ns; i++) {
                        double lpos = (double)i / L_t;
                        int fld     = (int)(lpos / fl_f);
                        double fl   = lpos - (double)fld * fl_f; /* line phase within field [0 .. 262.5/312.5) */
                        double lmod = lpos - floor(lpos);        /* horizontal phase [0 .. 1.0) */
                        double hmod = (lmod < 0.5) ? lmod : (lmod - 0.5);
                        double us_h = lmod * (is_pal_t ? 64.0 : 63.5555);
                        double us_2 = hmod * (is_pal_t ? 64.0 : 63.5555);
                        float ire = 0.0f;
                        if (is_pal_t) {
                            /* ITU-R BT.470 PAL: 2.5L broad V-sync [0.0..2.5), 2.5L post-eq [2.5..5.0),
                             * 2.5L pre-eq [310.0..312.5); odd field naturally starts at 0.5H! */
                            if (fl < 2.5) {
                                ire = (us_2 < 27.3) ? -40.0f : 0.0f;
                            } else if (fl < 5.0 || fl >= fl_f - 2.5) {
                                ire = (us_2 < 2.35) ? -40.0f : 0.0f;
                            } else if (us_h < 4.7) {
                                ire = -40.0f;
                            } else if (fl >= 23.0 && us_h >= 10.5 && us_h < 62.0) {
                                ire = 30.0f + 50.0f * (float)((int)(fl - 23.0) % 288) / 288.0f;
                            }
                        } else {
                            /* SMPTE 170M NTSC: 3.0L pre-eq [0..3), 3.0L broad [3..6), 3.0L post-eq [6..9) */
                            if (fl >= 3.0 && fl < 6.0) {
                                ire = (us_2 < 27.1) ? -40.0f : 0.0f;
                            } else if (fl < 3.0 || (fl >= 6.0 && fl < 9.0)) {
                                ire = (us_2 < 2.35) ? -40.0f : 0.0f;
                            } else if (us_h < 4.7) {
                                ire = -40.0f;
                            } else if (fl >= 20.0 && us_h >= 10.2 && us_h < 61.5) {
                                ire = 30.0f + 50.0f * (float)((int)(fl - 20.0) % 240) / 240.0f;
                            }
                        }
                        int v = (int)((ire - 20.0f) * 1.15f);
                        if (v < -120) v = -120;
                        if (v >  120) v =  120;
                        buf[i] = (int8_t)v;
                    }
                    fm_cvbs_demod_t *dp = (fm_cvbs_demod_t *)calloc(1, sizeof(*dp));
                    fm_cvbs_init(dp, 15360000u, 1);
                    fm_cvbs_set_video_mode(dp, CVBS_VMODE_QUALITY);
                    fm_cvbs_set_deinterlace(dp, CVBS_DEINT_ADAPTIVE);
                    uint32_t fbytes = is_pal_t ? 315392u : 262144u;
                    for (int fi = 0; fi < 4; fi++) {
                        /* Start 12 lines before field (fi+2)'s V-sync so each window frames that field cleanly! */
                        uint32_t off = (uint32_t)(((double)(fi + 2) * fl_f - 12.0) * L_t);
                        if (off + fbytes <= ns) {
                            fm_cvbs_decode_field_tbc_i8(dp, buf + off, fbytes);
                            if (mode_p == 0) ntsc_par[fi] = dp->field_parity;
                            else if (mode_p == 1) pal_par[fi] = dp->field_parity;
                            else p240_par[fi] = dp->field_parity;
                        }
                    }
                    if (mode_p == 0) ntsc_isc = dp->interlaced_score;
                    else if (mode_p == 1) pal_isc = dp->interlaced_score;
                    else p240_isc = dp->interlaced_score;
                    free(dp);
                    free(buf);
                }

                /* 18b. Quantitative quality + combing + band-equality + timing test for all 4 deinterlace modes */
                fm_cvbs_demod_t *d18 = (fm_cvbs_demod_t *)calloc(1, sizeof(*d18));
                uint32_t *out_bob = (uint32_t *)calloc(640u * 360u, 4u);
                uint32_t *out_ela = (uint32_t *)calloc(640u * 360u, 4u);
                uint32_t *out_wve = (uint32_t *)calloc(640u * 360u, 4u);
                uint32_t *out_adp = (uint32_t *)calloc(640u * 360u, 4u);
                uint32_t *out_bnd = (uint32_t *)calloc(640u * 360u, 4u);
                uint32_t *out_43a = (uint32_t *)calloc(640u * 360u, 4u);
                uint32_t *out_43b = (uint32_t *)calloc(640u * 360u, 4u);

                /* Helper-free inline 3-field synthetic 480i render into d18->fb using real decode_field_tbc
                 * parity/history plumbing via fm_cvbs_set_deinterlace -> evaluate on exact 480i ground truth! */
                int band_eq_all = 1;
                double bob_detail = 0.0, wve_detail = 0.0, adp_detail = 0.0;
                double bob_diag_mse = 0.0, ela_diag_mse = 0.0;
                double wve_comb = 0.0, adp_comb = 0.0, ela_comb = 0.0;
                double t_ms[4] = { 0.0, 0.0, 0.0, 0.0 };

                if (d18 && out_bob && out_ela && out_wve && out_adp && out_bnd && out_43a && out_43b) {
                    /* Synthesize 3 consecutive 480i fields (F0 even, F1 odd, F2 even) with real 525i sync
                     * plus exact pixel injection after each TBC decode so noise-free geometry is verified! */
                    const double L_n = 15360000.0 / 15734.265734265734;
                    const uint32_t ns3 = (uint32_t)(1650.0 * L_n) + 4096u;
                    int8_t *bb3 = (int8_t *)malloc(ns3);
                    for (uint32_t i = 0u; i < ns3; i++) {
                        double lpos = (double)i / L_n;
                        int fld = (int)(lpos / 262.5);
                        double fl = lpos - (double)fld * 262.5;
                        double lmod = lpos - floor(lpos);
                        double hmod = (lmod < 0.5) ? lmod : (lmod - 0.5);
                        double us_h = lmod * 63.5555, us_2 = hmod * 63.5555;
                        float ire = 0.0f;
                        if (fl >= 3.0 && fl < 6.0) ire = (us_2 < 27.1) ? -40.0f : 0.0f;
                        else if (fl < 3.0 || (fl >= 6.0 && fl < 9.0)) ire = (us_2 < 2.35) ? -40.0f : 0.0f;
                        else if (us_h < 4.7) ire = -40.0f;
                        else if (fl >= 20.0 && us_h >= 10.2 && us_h < 61.5) ire = 50.0f;
                        int v = (int)((ire - 20.0f) * 1.15f);
                        bb3[i] = (int8_t)(v < -120 ? -120 : (v > 120 ? 120 : v));
                    }

                    /* Populate 480i scene directly into d18->fb across 4 consecutive interlaced fields
                     * (F0=even, F1=odd, F2=even, F3=odd) so ADAPTIVE has full F_cur/F_prev/F_prev2/F_prev3! */
                    fm_cvbs_init(d18, 15360000u, 1);
                    fm_cvbs_set_video_mode(d18, CVBS_VMODE_QUALITY);
                    fm_cvbs_set_deinterlace(d18, CVBS_DEINT_ADAPTIVE);

                    for (int fi = 0; fi < 4; fi++) {
                        uint32_t off = (uint32_t)(((double)(fi + 2) * 262.5 - 12.0) * L_n);
                        fm_cvbs_decode_field_tbc_i8(d18, bb3 + off, 262144u);
                        int p = d18->field_parity & 1;
                        int bar_x = 390 + fi * 44; /* fast moving vertical bar: 390 -> 434 -> 478 -> 522 */
                        for (int y = 0; y < 240; y++) {
                            int y480 = y * 2 + p;
                            for (int x = 0; x < 640; x++) {
                                uint8_t lum = 40u;
                                /* Zone A (static 1-px horizontal stripes: even=220, odd=30) */
                                if (x >= 40 && x < 180 && y480 >= 40 && y480 < 120) {
                                    lum = (y480 & 1) ? 30u : 220u;
                                }
                                /* Zone B (static 45-deg tilted horizon edge) */
                                if (x >= 200 && x < 390 && y480 >= 140 && y480 < 290) {
                                    lum = ((x - 200) > (y480 - 140)) ? 225u : 25u;
                                }
                                /* Zone C (moving vertical white bar) */
                                if (x >= bar_x && x < bar_x + 28 && y480 >= 300 && y480 < 440) {
                                    lum = 235u;
                                }
                                d18->fb[y * 640 + x] = 0xff000000u | ((uint32_t)lum << 16) | ((uint32_t)lum << 8) | lum;
                            }
                        }
                    }

                    /* Blit the exact same F2 + history (F1, F0) across all 4 deinterlace modes! */
                    uint32_t *outs[4] = { out_bob, out_ela, out_wve, out_adp };
                    const cvbs_deint_t modes[4] = {
                        CVBS_DEINT_BOB, CVBS_DEINT_ELA, CVBS_DEINT_WEAVE, CVBS_DEINT_ADAPTIVE
                    };
                    /* Preserve s_deint history while switching read-only mode on d18 directly for A/B compare */
                    for (int m = 0; m < 4; m++) {
                        d18->deinterlace_mode = modes[m];
                        double t0 = now_ms();
                        for (int rep = 0; rep < 40; rep++) {
                            fm_cvbs_blit_640x360_aspect(d18, outs[m], 640, 1);
                        }
                        t_ms[m] = (now_ms() - t0) / 40.0;

                        /* Check 4-band == full-frame bit equality (16:9 and 4:3) */
                        for (int k = 0; k < 4; k++)
                            fm_cvbs_blit_band_640x360_aspect(d18, out_bnd, 640, 1, k * 90, (k + 1) * 90);
                        if (memcmp(outs[m], out_bnd, 640u * 360u * 4u) != 0) band_eq_all = 0;

                        fm_cvbs_blit_640x360_aspect(d18, out_43a, 640, 0);
                        for (int k = 0; k < 4; k++)
                            fm_cvbs_blit_band_640x360_aspect(d18, out_43b, 640, 0, k * 90, (k + 1) * 90);
                        if (memcmp(out_43a, out_43b, 640u * 360u * 4u) != 0) band_eq_all = 0;
                    }

                    /* Metric 1: Zone A static 1-px vertical detail (mean |row[y] - row[y+1]| in y=[34..84]) */
                    for (int y = 34; y < 84; y++) {
                        for (int x = 60; x < 160; x++) {
                            int b0 = (int)(out_bob[y * 640 + x] & 0xffu), b1 = (int)(out_bob[(y + 1) * 640 + x] & 0xffu);
                            int w0 = (int)(out_wve[y * 640 + x] & 0xffu), w1 = (int)(out_wve[(y + 1) * 640 + x] & 0xffu);
                            int a0 = (int)(out_adp[y * 640 + x] & 0xffu), a1 = (int)(out_adp[(y + 1) * 640 + x] & 0xffu);
                            bob_detail += abs(b0 - b1);
                            wve_detail += abs(w0 - w1);
                            adp_detail += abs(a0 - a1);
                        }
                    }
                    bob_detail /= 5000.0; wve_detail /= 5000.0; adp_detail /= 5000.0;

                    /* Metric 2: Zone B 45-deg diagonal edge MSE vs exact 480p->360p downsampled ground truth */
                    int diag_cnt = 0;
                    for (int y = 112; y < 210; y++) {
                        uint32_t fy_q8 = (uint32_t)((y * 479 * 256) / 359);
                        int fy0 = (int)(fy_q8 >> 8);
                        int fy1 = (fy0 + 1 < 480) ? (fy0 + 1) : fy0;
                        double ff = (double)(fy_q8 & 0xffu) / 256.0;
                        int cx = 200 + (fy0 - 140);
                        for (int dx = -4; dx <= 4; dx++) {
                            int x = cx + dx;
                            if (x < 204 || x >= 386) continue;
                            double r0 = ((x - 200) > (fy0 - 140)) ? 225.0 : 25.0;
                            double r1 = ((x - 200) > (fy1 - 140)) ? 225.0 : 25.0;
                            double ref_l = r0 * (1.0 - ff) + r1 * ff;
                            double db = (double)(out_bob[y * 640 + x] & 0xffu) - ref_l;
                            double de = (double)(out_ela[y * 640 + x] & 0xffu) - ref_l;
                            bob_diag_mse += db * db;
                            ela_diag_mse += de * de;
                            diag_cnt++;
                        }
                    }
                    bob_diag_mse /= (double)(diag_cnt ? diag_cnt : 1);
                    ela_diag_mse /= (double)(diag_cnt ? diag_cnt : 1);

                    /* Metric 3: Zone C motion combing at stale F2 bar position (x in [482..502], y in [235..320]) */
                    for (int y = 235; y < 320; y++) {
                        for (int x = 482; x < 502; x++) {
                            int wg = (int)(out_wve[y * 640 + x] & 0xffu) - 40;
                            int ag = (int)(out_adp[y * 640 + x] & 0xffu) - 40;
                            int eg = (int)(out_ela[y * 640 + x] & 0xffu) - 40;
                            wve_comb += (double)abs(wg);
                            adp_comb += (double)abs(ag);
                            ela_comb += (double)abs(eg);
                        }
                    }
                    wve_comb /= (85.0 * 20.0); adp_comb /= (85.0 * 20.0); ela_comb /= (85.0 * 20.0);

                    free(bb3);
                }

                int ntsc_alt = (ntsc_par[0] == 0 && ntsc_par[1] == 1 && ntsc_par[2] == 0 && ntsc_par[3] == 1);
                int pal_alt  = (pal_par[0]  == 0 && pal_par[1]  == 1 && pal_par[2]  == 0 && pal_par[3]  == 1);
                int p240_ok  = (p240_par[0] == 0 && p240_par[1] == 0 && p240_par[2] == 0 && p240_par[3] == 0 && p240_isc == 0);
                printf("TEST18 4-MODE DEINTERLACE+PARITY:    ntsc=%d%d%d%d(i%d) pal=%d%d%d%d(i%d) 240p=%d%d%d%d(i%d) detail(B=%.1f/W=%.1f/A=%.1f) diagMSE(B=%.0f->E=%.0f) comb(W=%.1f->A=%.1f/E=%.1f) bEq=%d ms(B=%.3f/E=%.3f/W=%.3f/A=%.3f)\n",
                       ntsc_par[0], ntsc_par[1], ntsc_par[2], ntsc_par[3], ntsc_isc,
                       pal_par[0],  pal_par[1],  pal_par[2],  pal_par[3],  pal_isc,
                       p240_par[0], p240_par[1], p240_par[2], p240_par[3], p240_isc,
                       bob_detail, wve_detail, adp_detail,
                       bob_diag_mse, ela_diag_mse,
                       wve_comb, adp_comb, ela_comb,
                       band_eq_all, t_ms[0], t_ms[1], t_ms[2], t_ms[3]);
                if (!ntsc_alt || ntsc_isc < 4 || !pal_alt || pal_isc < 4 || !p240_ok ||
                    !band_eq_all ||
                    wve_detail < 40.0 || adp_detail < 40.0 || bob_detail > 2.0 ||
                    ela_diag_mse >= bob_diag_mse * 0.90 ||
                    wve_comb < 40.0 || adp_comb > 2.0 || ela_comb > 2.0) {
                    fprintf(stderr, "FAIL TEST18 (4-mode deinterlacer + interlace parity verification)\n");
                    failures++;
                }
                free(d18);
                free(out_bob); free(out_ela); free(out_wve); free(out_adp);
                free(out_bnd); free(out_43a); free(out_43b);
            }

            /* TEST19: Black-Bar Elimination (Strip-2 6ms->VBI pause), 10.667ms SHARERAM Ring-Wrap
             * Tracking (ev=417 -> sl_ok=2!), Parity-Centered Anchor-A (0-line NTSC F0/F1 jitter),
             * and fm_cvbs_notify_discontinuity() parity safety! */
            {
                const double fs19 = 15360000.0;
                const double Ln   = fs19 / 15734.265734265734;
                const double Lp   = fs19 / 15625.0;
                const uint32_t n_ntsc = (uint32_t)(1900.0 * Ln) + 8192u;
                const uint32_t n_pal  = (uint32_t)(2200.0 * Lp) + 8192u;
                int8_t *bb_n = (int8_t *)malloc(n_ntsc);
                int8_t *bb_p = (int8_t *)malloc(n_pal);
                fm_cvbs_demod_t *d19 = (fm_cvbs_demod_t *)calloc(1, sizeof(*d19));
                int t19_min_y = 255, t19_s2_ret = -1, t19_s3_ret = -1;
                double t19_s3_err = 999.0;
                int t19_rw_n_ok = 0, t19_rw_p_ok = 0;
                double t19_rw_n_err = 999.0, t19_rw_p_err = 999.0;
                double t19_anc_f0_err = 999.0, t19_anc_f1_err = 999.0;
                int t19_disc_ok = 0;
                int t19_s0_guard = 0, t19_s1_vbi_guard = 0;

                if (bb_n && bb_p && d19) {
                    /* Synthesize clean 75-IRE bright 525i NTSC & 625i PAL baseband streams */
                    for (uint32_t i = 0u; i < n_ntsc; i++) {
                        double lpos = (double)i / Ln;
                        int fld = (int)(lpos / 262.5);
                        double fl = lpos - (double)fld * 262.5;
                        double lmod = lpos - floor(lpos);
                        double hmod = (lmod < 0.5) ? lmod : (lmod - 0.5);
                        double us_h = lmod * 63.5555, us_2 = hmod * 63.5555;
                        float ire = 0.0f;
                        if (fl >= 3.0 && fl < 6.0) ire = (us_2 < 27.1) ? -40.0f : 0.0f;
                        else if (fl < 3.0 || (fl >= 6.0 && fl < 9.0)) ire = (us_2 < 2.35) ? -40.0f : 0.0f;
                        else if (us_h < 4.7) ire = -40.0f;
                        else if (fl >= 20.0 && us_h >= 10.2 && us_h < 61.5) ire = 75.0f;
                        int v = (int)((ire - 20.0f) * 1.15f);
                        bb_n[i] = (int8_t)(v < -120 ? -120 : (v > 120 ? 120 : v));
                    }
                    for (uint32_t i = 0u; i < n_pal; i++) {
                        double lpos = (double)i / Lp;
                        int fld = (int)(lpos / 312.5);
                        double fl = lpos - (double)fld * 312.5;
                        double lmod = lpos - floor(lpos);
                        double hmod = (lmod < 0.5) ? lmod : (lmod - 0.5);
                        double us_h = lmod * 64.0, us_2 = hmod * 64.0;
                        float ire = 0.0f;
                        if (fl < 2.5) ire = (us_2 < 27.3) ? -40.0f : 0.0f;
                        else if (fl < 5.0 || fl >= 310.0) ire = (us_2 < 2.35) ? -40.0f : 0.0f;
                        else if (us_h < 4.7) ire = -40.0f;
                        else if (fl >= 23.0 && us_h >= 10.5 && us_h < 62.0) ire = 75.0f;
                        int v = (int)((ire - 20.0f) * 1.15f);
                        bb_p[i] = (int8_t)(v < -120 ? -120 : (v > 120 ? 120 : v));
                    }

                    /* 19a. Exact Frame #28 / #100 repro: 6.000 ms pause mid-Strip-2 jumping into NTSC VBI! */
                    fm_cvbs_init(d19, 15360000u, 1);
                    fm_cvbs_set_video_mode(d19, CVBS_VMODE_QUALITY);
                    fm_cvbs_set_deinterlace(d19, CVBS_DEINT_ADAPTIVE);
                    uint32_t off0 = (uint32_t)((2.0 * 262.5 - 12.0) * Ln);
                    fm_cvbs_decode_field_tbc_i8(d19, bb_n + off0, 262144u);
                    d19->frames_completed = 10u; /* enable weak_flywheel eligibility to prove old bug stays dead! */
                    /* Fill d19->fb with bright 190-luma reference pixels (previous clean field) */
                    for (int i = 0; i < 640 * 240; i++) d19->fb[i] = 0xffbebebeu;

                    /* Build a paused stream where 92,160 samples (6.000 ms) are dropped at Strip 2 line 154 */
                    const uint32_t s2_ws = (uint32_t)((2.0 * 262.5 + 20.0 + 117.0) * Ln);
                    const uint32_t s2_len = (uint32_t)(67.0 * Ln);
                    const uint32_t cut_in_s2 = (uint32_t)(37.0 * Ln); /* 35 clean lines -> < 68%, >= 25%, tail jumps into VBI! */
                    const uint32_t p_6ms = 92160u;
                    int8_t *s2_buf = (int8_t *)malloc(s2_len + 131072u);
                    if (s2_buf) {
                        memcpy(s2_buf, bb_n + s2_ws, cut_in_s2);
                        memcpy(s2_buf + cut_in_s2, bb_n + s2_ws + cut_in_s2 + p_6ms, s2_len - cut_in_s2 + 131072u);
                        double v_rel = (2.0 * 262.5) * Ln - (double)s2_ws;
                        t19_s2_ret = fm_cvbs_decode_strip_tbc_i8(d19, s2_buf, s2_len, 2, 4, &v_rel);
                        /* Check EVERY row in Strip 2 [120..180): ZERO black VBI rows allowed! */
                        for (int y = 120; y < 180; y++) {
                            int rsum = 0;
                            for (int x = 64; x < 576; x += 4) rsum += (int)(d19->fb[y * 640 + x] & 0xffu);
                            int rmean = rsum / 128;
                            if (rmean < t19_min_y) t19_min_y = rmean;
                        }
                        /* Verify that Strip 3 (60 lines later, now in post-pause active video) tracks 6.000 ms! */
                        uint32_t s3_off = (uint32_t)(60.0 * Ln);
                        double v_rel3 = (2.0 * 262.5) * Ln - (double)(s2_ws + s3_off);
                        t19_s3_ret = fm_cvbs_decode_strip_tbc_i8(d19, s2_buf + s3_off, s2_len, 3, 4, &v_rel3);
                        double expected_v3 = (2.0 * 262.5) * Ln - (double)p_6ms - (double)(s2_ws + s3_off);
                        double dv3 = v_rel3 - expected_v3;
                        while (dv3 >  131.0 * Ln) dv3 -= 262.5 * Ln;
                        while (dv3 < -131.0 * Ln) dv3 += 262.5 * Ln;
                        t19_s3_err = fabs(dv3);
                        free(s2_buf);
                    }

                    /* 19b. Full SHARERAM Ring Wrap (10.6667 ms = 163,840 samples, old ev=417) on NTSC & PAL!
                     * Place cut at line 25 of active field so +167.8L stays purely in active video (forces Anchor B ring-wrap!) */
                    for (int is_p = 0; is_p < 2; is_p++) {
                        const double Lx = is_p ? Lp : Ln;
                        const double flx = is_p ? 312.5 : 262.5;
                        const int fa = is_p ? 23 : 20;
                        const int sh = is_p ? 72 : 60;
                        const int8_t *src_b = is_p ? bb_p : bb_n;
                        fm_cvbs_init(d19, 15360000u, 1);
                        fm_cvbs_set_video_mode(d19, CVBS_VMODE_QUALITY);
                        uint32_t f_off = (uint32_t)((2.0 * flx - 12.0) * Lx);
                        fm_cvbs_decode_field_tbc_i8(d19, src_b + f_off, is_p ? 315392u : 262144u);
                        d19->frames_completed = 10u;

                        /* Strip 0 starts at line -10; cut right after V-sync at line +25 so post-wrap lands at line ~193 (active!) */
                        const double true_v0 = (double)f_off + d19->tbc_vsync_off;
                        const uint32_t ws = (uint32_t)(true_v0 - 10.0 * Lx);
                        const uint32_t wl = (uint32_t)((double)(fa + sh + 15) * Lx);
                        const uint32_t cut = (uint32_t)(35.0 * Lx);
                        const uint32_t p_ring = 163840u; /* exact 0x140000 / 8 SHARERAM wrap! */
                        int8_t *rbuf = (int8_t *)malloc(wl);
                        if (rbuf) {
                            memcpy(rbuf, src_b + ws, cut);
                            memcpy(rbuf + cut, src_b + ws + cut + p_ring, wl - cut);
                            double vr = true_v0 - (double)ws;
                            int rret = fm_cvbs_decode_strip_tbc_i8(d19, rbuf, wl, 0, 4, &vr);
                            double exp_vr = true_v0 - (double)p_ring - (double)ws;
                            double dvr = fabs(vr - exp_vr);
                            if (!is_p) { t19_rw_n_ok = (rret == 2); t19_rw_n_err = dvr; }
                            else       { t19_rw_p_ok = (rret == 2); t19_rw_p_err = dvr; }
                            free(rbuf);
                        }
                    }

                    /* 19c. Parity-centered Anchor A on NTSC Field 0 (even) & Field 1 (odd) via arbitrary non-6ms pause! */
                    fm_cvbs_init(d19, 15360000u, 1);
                    fm_cvbs_set_video_mode(d19, CVBS_VMODE_QUALITY);
                    fm_cvbs_set_deinterlace(d19, CVBS_DEINT_ADAPTIVE);
                    fm_cvbs_decode_field_tbc_i8(d19, bb_n + off0, 262144u);
                    const double v0_base_err = ((double)off0 + d19->tbc_vsync_off) - 2.0 * 262.5 * Ln;
                    d19->frames_completed = 10u;
                    for (int par = 0; par < 2; par++) {
                        /* Field 4 = Even (0), Field 5 = Odd (1): place broad V-sync at line 15 of strip! */
                        double true_v_abs = (double)(4 + par) * 262.5 * Ln + v0_base_err;
                        uint32_t true_s = (uint32_t)(true_v_abs - 15.0 * Ln);
                        uint32_t wl = (uint32_t)(72.0 * Ln);
                        /* Give wrong v_rel so seg_t0 = wrong_v + 78*Ln lands at ~5*Ln with non-6ms +333 samp offset! */
                        double wrong_v = (5.0 - 78.0) * Ln + 333.0;
                        int aret = fm_cvbs_decode_strip_tbc_i8(d19, bb_n + true_s, wl, 1, 4, &wrong_v);
                        /* Expected integer line origin matching full-field TBC: F0 -> 0.0L, F1 -> +0.5L (exact 0-line jitter!) */
                        double exp_v = (par == 0) ? (true_v_abs - (double)true_s)
                                                  : (true_v_abs + 0.5 * Ln - (double)true_s);
                        double lerr = fabs(wrong_v - exp_v) / Ln;
                        if (aret == 2) {
                            if (par == 0) t19_anc_f0_err = lerr;
                            else          t19_anc_f1_err = lerr;
                        }
                    }

                    /* 19d. fm_cvbs_notify_discontinuity clears field_parity_valid cleanly */
                    d19->field_parity_valid = 1;
                    fm_cvbs_notify_discontinuity(d19);
                    t19_disc_ok = (d19->field_parity_valid == 0) ? 1 : 0;

                    /* 19e. Shifted clean-signal V-sync flywheel & active-strip VBI guards:
                     * Shift predicted V-sync by -100 lines on clean NTSC (click_rate ~ 0):
                     *  - Strip 0 sees NO broad V-sync in [-9..+14] -> MUST reject (rc=0, err=3), NOT coast!
                     *  - Strip 1 (y=60..120) now overlaps true broad V-sync at +100L -> MUST reject (rc=0, err=8, 0 px)! */
                    d19->click_rate = 0.001f;
                    d19->tbc_best_R = 0.99f;
                    d19->frames_completed = 20u;
                    for (int i = 0; i < 640 * 240; i++) d19->fb[i] = 0xffbebebeu;
                    {
                        double bad_v_abs = (2.0 * 262.5 - 100.0) * Ln;
                        uint32_t s0_ws = (uint32_t)(bad_v_abs - 10.0 * Ln);
                        uint32_t s0_len = (uint32_t)(95.0 * Ln);
                        double vrel0 = bad_v_abs - (double)s0_ws;
                        int r0 = fm_cvbs_decode_strip_tbc_i8(d19, bb_n + s0_ws, s0_len, 0, 4, &vrel0);
                        t19_s0_guard = (r0 == 0 && d19->tbc_last_err == 3) ? 1 : 0;

                        uint32_t s1_ws = (uint32_t)(bad_v_abs + (20.0 + 57.0) * Ln);
                        uint32_t s1_len = (uint32_t)(67.0 * Ln);
                        double vrel1 = bad_v_abs - (double)s1_ws;
                        double true_vrel1 = (2.0 * 262.5) * Ln - (double)s1_ws;
                        int r1 = fm_cvbs_decode_strip_tbc_i8(d19, bb_n + s1_ws, s1_len, 1, 4, &vrel1);
                        int untouched = 1;
                        for (int y = 60; y < 120; y++) {
                            if (d19->fb[y * 640 + 320] != 0xffbebebeu) { untouched = 0; break; }
                        }
                        double dv1 = fabs(vrel1 - true_vrel1);
                        /* Guard must NEVER paint VBI pixels: either Anchor-A snaps to exact true V-sync (rc=2)
                         * OR aborts with err=8 (rc=0) for immediate TBC re-lock — with 0 pixels modified! */
                        t19_s1_vbi_guard = (untouched &&
                                            ((r1 == 2 && dv1 < 1.5 * Ln) ||
                                             (r1 == 0 && d19->tbc_last_err == 8))) ? 1 : 0;
                    }
                }
                printf("TEST19 BLACKBAR+RINGWRAP+ANCHORA:    s2(ret=%d minY=%d) s3(ret=%d err=%.1f) ringWrap(N=%d/%.1f P=%d/%.1f) ancA(f0=%.2fL f1=%.2fL) disc=%d vbiG=%d/%d\n",
                       t19_s2_ret, t19_min_y, t19_s3_ret, t19_s3_err,
                       t19_rw_n_ok, t19_rw_n_err, t19_rw_p_ok, t19_rw_p_err,
                       t19_anc_f0_err, t19_anc_f1_err, t19_disc_ok,
                       t19_s0_guard, t19_s1_vbi_guard);
                if (t19_min_y < 150 || (t19_s2_ret != 0 && t19_s2_ret != 2) ||
                    t19_s3_ret != 2 || t19_s3_err > 5.0 ||
                    !t19_rw_n_ok || t19_rw_n_err > 5.0 ||
                    !t19_rw_p_ok || t19_rw_p_err > 5.0 ||
                    t19_anc_f0_err > 0.15 || t19_anc_f1_err > 0.15 ||
                    !t19_disc_ok || !t19_s0_guard || !t19_s1_vbi_guard) {
                    fprintf(stderr, "FAIL TEST19 (black-bar / ring-wrap / Anchor-A parity regression)\n");
                    failures++;
                }
                free(d19);
                free(bb_n);
                free(bb_p);
            }

            /* ================================================================
             * TEST 20: Exact 10.24 MSPS (3:2 Polyphase Color) End-to-End Verify
             *   20a. NTSC SMPTE color bars (15.36 -> 10.24 MSPS via exact M7
             *        [1,1]/2 & [5,22,5]/32 polyphase filter): color lock, PSNR,
             *        4-strip SYNC4 (16/16 strips), and 10.60 ms ring-wrap track.
             *   20b. PAL 4.4336 MHz color bars (15.36 -> 10.24 MSPS): proves
             *        12-tap Lanczos-6 resampler + PAL ACC recover vivid, beat-free
             *        R/G/B/Y/C/M bars and clean neutral white right near Nyquist!
             * ================================================================ */
            {
                const double Ln15 = 15360000.0 / 15734.265734265734;
                const double Ln10 = 10240000.0 / 15734.265734265734;
                const double Lp15 = 15360000.0 / 15625.0;

                /* 20a. NTSC SMPTE color bars + 4-strip SYNC4 @ 10.24 MSPS via EXACT m7_fm_32_asm
                 * complex-interpolated 3:2 FM discriminator (z0 at t=0.0, (z1+z2)/2 at t=1.5)! */
                uint32_t ntsc15_n = 0u;
                int16_t *ntsc15_iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 6, 25.0f, 0.0f, 2.2e6f, 0, &ntsc15_n);
                uint32_t g3_n = ntsc15_n / 3u;
                uint32_t ntsc10_n = g3_n * 2u;
                int8_t *ntsc10_fm = (int8_t *)malloc(ntsc10_n);
                int t20_ntsc_ok = 0, t20_ntsc_clr = 0, t20_s4_ok = 0, t20_rw_ok = 0;
                double t20_ntsc_psnr = 0.0, t20_rw_err = 999.0;
                int t20_white_gex = 999;

                if (ntsc15_iq && ntsc10_fm) {
                    int16_t prev_i = 1, prev_q = 0;
                    for (uint32_t g = 0u; g < g3_n; g++) {
                        uint32_t k = g * 3u;
                        int16_t i0 = ntsc15_iq[2u * k], q0 = ntsc15_iq[2u * k + 1u];
                        int16_t im = (int16_t)(((int32_t)ntsc15_iq[2u * (k + 1u)] + ntsc15_iq[2u * (k + 2u)]) >> 1);
                        int16_t qm = (int16_t)(((int32_t)ntsc15_iq[2u * (k + 1u) + 1u] + ntsc15_iq[2u * (k + 2u) + 1u]) >> 1);
                        ntsc10_fm[2u * g]      = odji_fm_s8_phase(prev_i, prev_q, i0, q0);
                        ntsc10_fm[2u * g + 1u] = odji_fm_s8_phase(i0, q0, im, qm);
                        prev_i = im; prev_q = qm;
                    }

                    fm_cvbs_demod_t *d20 = (fm_cvbs_demod_t *)calloc(1, sizeof(*d20));
                    if (d20) {
                        fm_cvbs_init(d20, 10240000u, 1);
                        fm_cvbs_set_video_mode(d20, CVBS_VMODE_QUALITY);
                        uint32_t f_off = (uint32_t)(0.35 * 262.0 * Ln10);
                        uint32_t f_len = 180224u;
                        if (f_off + f_len <= ntsc10_n) {
                            t20_ntsc_ok = fm_cvbs_decode_field_tbc_i8(d20, ntsc10_fm + f_off, f_len);
                            t20_ntsc_clr = d20->color_locked ? 1 : 0;
                            if (t20_ntsc_ok) {
                                int best_dy = 0;
                                t20_ntsc_psnr = compute_best_dy_psnr(ref_img, d20->fb, &best_dy);
                                int sum_gex = 0, cnt_w = 0;
                                for (int y = 30; y < 120; y++) {
                                    for (int x = 16; x < 64; x++) {
                                        uint32_t px = d20->fb[y * 640 + x];
                                        int r = (int)((px >> 16) & 0xffu);
                                        int g = (int)((px >>  8) & 0xffu);
                                        int b = (int)(px & 0xffu);
                                        sum_gex += g - ((r > b) ? r : b);
                                        cnt_w++;
                                    }
                                }
                                t20_white_gex = cnt_w ? (sum_gex / cnt_w) : 999;

                                /* 4-strip SYNC4 across 4 consecutive fields (16 strips) */
                                double v_abs = (double)f_off + d20->tbc_vsync_off;
                                const double L = d20->tbc_L_exact;
                                const int first_act = 20, strip_h = 60;
                                for (int fi = 0; fi < 4; fi++) {
                                    for (int st = 0; st < 4; st++) {
                                        double ws_d = (st == 0) ? (v_abs - 10.0 * L)
                                                                : (v_abs + (double)(first_act + st * strip_h - 3) * L);
                                        double we_d = (st == 3) ? (v_abs + (double)(first_act + 240 + 2.5) * L)
                                                                : (v_abs + (double)(first_act + (st + 1) * strip_h + 3.5) * L);
                                        if (ws_d < 0.0 || we_d >= (double)ntsc10_n) continue;
                                        uint32_t ws = (uint32_t)ws_d, wl = (uint32_t)(we_d - ws_d);
                                        double vr = v_abs - (double)ws;
                                        if (fm_cvbs_decode_strip_tbc_i8(d20, ntsc10_fm + ws, wl, st, 4, &vr) == 1) {
                                            t20_s4_ok++;
                                            v_abs = (double)ws + vr;
                                        }
                                    }
                                    v_abs += 262.0 * L;
                                }

                                /* Exact 10.6000 ms (162,816 in = 108,544 out) SHARERAM ring wrap tracking */
                                uint32_t rw_off = 108544u;
                                uint32_t wl = (uint32_t)(72.0 * L);
                                uint32_t cut = wl / 4u;
                                uint32_t base_s = (uint32_t)(v_abs - 2.0 * 262.0 * L + 74.0 * L);
                                if (base_s + cut + rw_off + wl < ntsc10_n) {
                                    int8_t *rb = (int8_t *)malloc(wl);
                                    memcpy(rb, ntsc10_fm + base_s, cut);
                                    memcpy(rb + cut, ntsc10_fm + base_s + cut + rw_off, wl - cut);
                                    double vr = (v_abs - 2.0 * 262.0 * L) - (double)base_s;
                                    int rc_rw = fm_cvbs_decode_strip_tbc_i8(d20, rb, wl, 1, 4, &vr);
                                    if (rc_rw == 2 || rc_rw == 3) {
                                        double exp_vr = (v_abs - 2.0 * 262.0 * L) - (double)base_s - (double)rw_off;
                                        double err = fabs(vr - exp_vr);
                                        double fstep = 262.0 * L;
                                        while (err > 0.5 * fstep) err = fabs(err - fstep);
                                        t20_rw_err = err;
                                        t20_rw_ok = (err < 5.0) ? 1 : 0;
                                    }
                                    free(rb);
                                }

                                /* 20c. Camera frame-restart H step (+-20 samples ~2 us): strips 0 and 1
                                 * must re-anchor (rc 2, same field, true phase) and then decode (rc 1).
                                 * A fixed 24-sample "no step" threshold failed these every frame. */
                                int hs_ok = 0, hs_tot = 0;
                                for (int sgn = -1; sgn <= 1; sgn += 2) {
                                    for (int st = 0; st < 2; st++) {
                                        const double vt = v_abs - 262.0 * L;      /* true V-sync */
                                        double vp = vt + (double)(20 * sgn);      /* stale prediction */
                                        int rc_a = 0, rc_b = 0;
                                        for (int pass = 0; pass < 2; pass++) {
                                            double ws_d = (st == 0) ? (vp - 10.0 * L)
                                                                    : (vp + (double)(first_act + strip_h - 3) * L);
                                            double we_d = (st == 0) ? (vp + (double)(first_act + strip_h + 4.5) * L)
                                                                    : (vp + (double)(first_act + 2 * strip_h + 3.5) * L);
                                            uint32_t ws = (uint32_t)ws_d, wl = (uint32_t)(we_d - ws_d);
                                            double vr = vp - (double)ws;
                                            int rc = fm_cvbs_decode_strip_tbc_i8(d20, ntsc10_fm + ws, wl, st, 4, &vr);
                                            if (pass == 0) { rc_a = rc; vp = (double)ws + vr; }
                                            else rc_b = rc;
                                        }
                                        hs_tot++;
                                        if (rc_a == 2 && fabs(vp - vt) < 3.0 && rc_b == 1) hs_ok++;
                                        else fprintf(stderr, "  TEST20c st=%d step=%+d: rc=%d err=%.1f retry_rc=%d\n",
                                                     st, 20 * sgn, rc_a, vp - vt, rc_b);
                                    }
                                }
                                printf("TEST20c 10.24M FRAME-RESTART H STEP: re-anchored %d/%d\n", hs_ok, hs_tot);
                                if (hs_ok != hs_tot) {
                                    fprintf(stderr, "FAIL TEST20c (H-step re-anchor)\n");
                                    failures++;
                                }
                            }
                        }
                        free(d20);
                    }
                }
                free(ntsc15_iq);
                free(ntsc10_fm);

                /* 20b. PAL 4.4336 MHz SMPTE color bars @ 10.24 MSPS (3:2 polyphase + Lanczos-6 + PAL ACC) */
                const uint32_t pal15_n = (uint32_t)(2.6 * 312.5 * Lp15) + 4096u;
                const uint32_t g12_p = pal15_n / 12u;
                const uint32_t pal10_n = g12_p * 8u;
                int8_t *pal15_fm = (int8_t *)malloc(pal15_n);
                int8_t *pal10_fm = (int8_t *)malloc(pal10_n);
                int t20_pal_ok = 0, t20_pal_std = 0, t20_pal_clr = 0, t20_pal_bars = 0;
                int pal_r_ex = 0, pal_g_ex = 0, pal_b_ex = 0, pal_y_ex = 0, pal_w_diff = 999;

                if (pal15_fm && pal10_fm) {
                    static const float p_bar_rgb[8][3] = {
                        {0.92f, 0.92f, 0.92f}, {0.92f, 0.92f, 0.06f},
                        {0.06f, 0.92f, 0.92f}, {0.06f, 0.92f, 0.06f},
                        {0.92f, 0.06f, 0.92f}, {0.92f, 0.06f, 0.06f},
                        {0.06f, 0.06f, 0.92f}, {0.06f, 0.06f, 0.06f}
                    };
                    const double fsc_p = 4433618.75;
                    const double two_pi_p = 6.28318530717958647692;
                    for (uint32_t i = 0u; i < pal15_n; i++) {
                        double t = (double)i / 15360000.0;
                        double lpos = (double)i / Lp15;
                        int li = (int)floor(lpos);
                        int fld = (int)(lpos / 312.5);
                        double fl = lpos - (double)fld * 312.5;
                        double lmod = lpos - floor(lpos);
                        double hmod = (lmod < 0.5) ? lmod : (lmod - 0.5);
                        double us_h = lmod * 64.0, us_2 = hmod * 64.0;
                        double ph = two_pi_p * fsc_p * t;
                        float vsign = (li & 1) ? -1.0f : 1.0f;
                        float cv = 0.0f;
                        if (fl >= 2.5 && fl < 5.0) cv = (us_2 < 27.3) ? -0.43f : 0.0f;
                        else if (fl < 2.5 || (fl >= 5.0 && fl < 7.5)) cv = (us_2 < 2.35) ? -0.43f : 0.0f;
                        else if (us_h < 4.7) cv = -0.43f;
                        else if (us_h >= 5.6 && us_h < 7.85 && fl >= 7.5) {
                            /* PAL swinging burst: -U +/- V at +-135 deg, 0.15 Vpp */
                            cv = 0.15f * (-0.70710678f * (float)sin(ph) + vsign * 0.70710678f * (float)cos(ph));
                        } else if (fl >= 23.0 && fl < 311.0 && us_h >= 10.6 && us_h < 62.6) {
                            int bi = (int)(((us_h - 10.6) / 52.0) * 8.0);
                            if (bi < 0) bi = 0; else if (bi > 7) bi = 7;
                            float r = p_bar_rgb[bi][0], g = p_bar_rgb[bi][1], b = p_bar_rgb[bi][2];
                            float yv = 0.299f * r + 0.587f * g + 0.114f * b;
                            float u  = 0.493f * (b - yv);
                            float v  = 0.877f * (r - yv);
                            cv = yv + u * (float)sin(ph) + vsign * v * (float)cos(ph);
                        }
                        int q = (int)((cv - 0.20f) * 72.0f);
                        pal15_fm[i] = (int8_t)(q < -120 ? -120 : (q > 120 ? 120 : q));
                    }
                    int32_t pf = 0;
                    for (uint32_t g = 0u; g < g12_p; g++) {
                        const int8_t *f = pal15_fm + g * 12u;
                        int8_t *o = pal10_fm + g * 8u;
                        o[0] = (int8_t)((pf   + f[0] + 1) >> 1);
                        o[1] = (int8_t)((5 * (f[0] + f[2])  + 22 * f[1]  + 16) >> 5);
                        o[2] = (int8_t)((f[2] + f[3] + 1) >> 1);
                        o[3] = (int8_t)((5 * (f[3] + f[5])  + 22 * f[4]  + 16) >> 5);
                        o[4] = (int8_t)((f[5] + f[6] + 1) >> 1);
                        o[5] = (int8_t)((5 * (f[6] + f[8])  + 22 * f[7]  + 16) >> 5);
                        o[6] = (int8_t)((f[8] + f[9] + 1) >> 1);
                        o[7] = (int8_t)((5 * (f[9] + f[11]) + 22 * f[10] + 16) >> 5);
                        pf = f[11];
                    }

                    fm_cvbs_demod_t *d20p = (fm_cvbs_demod_t *)calloc(1, sizeof(*d20p));
                    if (d20p) {
                        fm_cvbs_init(d20p, 10240000u, 1);
                        fm_cvbs_set_video_mode(d20p, CVBS_VMODE_QUALITY);
                        uint32_t p_off = (uint32_t)(0.80 * 312.5 * (10240000.0 / 15625.0));
                        uint32_t p_len = 212992u;
                        if (p_off + p_len <= pal10_n) {
                            t20_pal_ok  = fm_cvbs_decode_field_tbc_i8(d20p, pal10_fm + p_off, p_len);
                            t20_pal_std = (d20p->detected_std == CVBS_STD_PAL) ? 1 : 0;
                            t20_pal_clr = d20p->color_locked ? 1 : 0;
                            if (t20_pal_ok) {
                                int sum_r[8] = {0}, sum_g[8] = {0}, sum_b[8] = {0}, cnt[8] = {0};
                                for (int y = 40; y < 240; y++) {
                                    for (int bi = 0; bi < 8; bi++) {
                                        int x0 = bi * 80 + 20, x1 = bi * 80 + 60;
                                        for (int x = x0; x < x1; x++) {
                                            uint32_t px = d20p->fb[y * 640 + x];
                                            sum_r[bi] += (int)((px >> 16) & 0xffu);
                                            sum_g[bi] += (int)((px >>  8) & 0xffu);
                                            sum_b[bi] += (int)(px & 0xffu);
                                            cnt[bi]++;
                                        }
                                    }
                                }
                                int mr[8], mg[8], mb[8];
                                for (int bi = 0; bi < 8; bi++) {
                                    int c = cnt[bi] ? cnt[bi] : 1;
                                    mr[bi] = sum_r[bi] / c; mg[bi] = sum_g[bi] / c; mb[bi] = sum_b[bi] / c;
                                }
                                /* White(0), Yellow(1), Green(3), Red(5), Blue(6) */
                                pal_w_diff = abs(mr[0] - mg[0]) + abs(mg[0] - mb[0]);
                                pal_y_ex   = ((mr[1] < mg[1] ? mr[1] : mg[1]) - mb[1]);
                                pal_g_ex   = mg[3] - (mr[3] > mb[3] ? mr[3] : mb[3]);
                                pal_r_ex   = mr[5] - (mg[5] > mb[5] ? mg[5] : mb[5]);
                                pal_b_ex   = mb[6] - (mr[6] > mg[6] ? mr[6] : mg[6]);
                                t20_pal_bars = (pal_w_diff < 35 && pal_y_ex > 60 && pal_g_ex > 55 &&
                                                pal_r_ex > 60 && pal_b_ex > 60) ? 1 : 0;
                            }
                        }
                        free(d20p);
                    }
                }
                free(pal15_fm);
                free(pal10_fm);

                (void)Ln15;
                printf("TEST20 10.24M 3:2 COLOR (NTSC+PAL):  ntsc(ok=%d clr=%d psnr=%.2fdB wGex=%+d s4=%d/16 rw=%d/%.1f) pal(ok=%d std=%d clr=%d bars=%d W=%d Y=%+d G=%+d R=%+d B=%+d)\n",
                       t20_ntsc_ok, t20_ntsc_clr, t20_ntsc_psnr, t20_white_gex, t20_s4_ok, t20_rw_ok, t20_rw_err,
                       t20_pal_ok, t20_pal_std, t20_pal_clr, t20_pal_bars, pal_w_diff, pal_y_ex, pal_g_ex, pal_r_ex, pal_b_ex);
                if (!t20_ntsc_ok || !t20_ntsc_clr || t20_ntsc_psnr < 21.0 || t20_white_gex > 6 ||
                    t20_s4_ok < 16 || !t20_rw_ok ||
                    !t20_pal_ok || !t20_pal_std || !t20_pal_clr || !t20_pal_bars) {
                    fprintf(stderr, "FAIL TEST20 (10.24 MSPS 3:2 polyphase color regression)\n");
                    failures++;
                }
            }

            /* TEST21: Sparrow2 CP 624 MHz DSP Pipeline (15.36 MSPS + [1,1]/2 IF + 360-deg Coherent
             * Dual MRC + 42.29 dB CLZ-Norm LUT + Click Blanker) head-to-head vs OLD AP 10.24M! */
            {
                static int8_t cp_lut64[4096];
                static int8_t ap_lut64[4096];
                for (int q = -32; q < 32; q++) {
                    for (int i = -32; i < 32; i++) {
                        int idx = (i & 63) | ((q & 63) << 6);
                        double ac = atan2((double)q + 0.5, (double)i + 0.5) * (128.0 / M_PI);
                        int vc = (int)llround(ac);
                        if (vc > 127) vc = 127; else if (vc < -128) vc = -128;
                        cp_lut64[idx] = (int8_t)vc;
                        double aa = (i == 0 && q == 0) ? 0.0 : atan2((double)q, (double)i) * (128.0 / M_PI);
                        int va = (int)llround(aa);
                        if (va > 127) va = 127; else if (va < -128) va = -128;
                        ap_lut64[idx] = (int8_t)va;
                    }
                }
                const double fs15 = 15360000.0;
                const double Lp15 = fs15 / 15625.0;
                const uint32_t ns15 = 360000u; /* > 1.15 PAL fields */
                const float bars[8][3] = {
                    {0.92f, 0.92f, 0.92f}, {0.90f, 0.90f, 0.08f}, {0.08f, 0.90f, 0.90f}, {0.08f, 0.90f, 0.08f},
                    {0.90f, 0.08f, 0.90f}, {0.90f, 0.08f, 0.08f}, {0.08f, 0.08f, 0.90f}, {0.10f, 0.10f, 0.10f}
                };
                float *cvbs21 = (float *)malloc(ns15 * sizeof(float));
                int16_t *ia21 = (int16_t *)malloc(ns15 * 2u * sizeof(int16_t));
                int16_t *ib21 = (int16_t *)malloc(ns15 * 2u * sizeof(int16_t));
                int8_t  *out_cp = (int8_t *)malloc(ns15);
                int8_t  *out_ap = (int8_t *)malloc((ns15 / 3u) * 2u + 16u);
                fm_cvbs_demod_t *d21 = (fm_cvbs_demod_t *)calloc(1, sizeof(*d21));
                int t21_ok = 1;
                double sd_clean_ap = 99.0, sd_clean_cp = 99.0;
                double sd_hot_ap = 99.0, sd_hot_cp = 99.0;
                double sd_mp_ap = 99.0, sd_mp_cp = 99.0;
                int mp_clr_cp = 0, fr_ok_cp = 0, fr_lines_cp = 0;

                if (cvbs21 && ia21 && ib21 && out_cp && out_ap && d21) {
                    const double two_pi = 2.0 * M_PI;
                    const double fsc_p = 4433618.75;
                    for (uint32_t i = 0u; i < ns15; i++) {
                        double t = (double)i / fs15;
                        double lpos = (double)i / Lp15;
                        int li = (int)floor(lpos);
                        int fld = (int)(lpos / 312.5);
                        double fl = lpos - (double)fld * 312.5;
                        double lmod = lpos - floor(lpos);
                        double hmod = (lmod < 0.5) ? lmod : (lmod - 0.5);
                        double us_h = lmod * 64.0, us_2 = hmod * 64.0;
                        double ph = two_pi * fsc_p * t;
                        float vsign = (li & 1) ? -1.0f : 1.0f;
                        float cv = 0.0f;
                        if (fl >= 2.5 && fl < 5.0) cv = (us_2 < 27.3) ? -0.43f : 0.0f;
                        else if (fl < 2.5 || (fl >= 5.0 && fl < 7.5)) cv = (us_2 < 2.35) ? -0.43f : 0.0f;
                        else if (us_h < 4.7) cv = -0.43f;
                        else if (us_h >= 5.6 && us_h < 7.85 && fl >= 7.5)
                            cv = 0.15f * (-0.70710678f * (float)sin(ph) + vsign * 0.70710678f * (float)cos(ph));
                        else if (fl >= 23.0 && fl < 311.0 && us_h >= 10.6 && us_h < 62.6) {
                            int bi = (int)(((us_h - 10.6) / 52.0) * 8.0);
                            if (bi < 0) bi = 0; else if (bi > 7) bi = 7;
                            float r = bars[bi][0], g = bars[bi][1], b = bars[bi][2];
                            float yv = 0.299f * r + 0.587f * g + 0.114f * b;
                            float u  = 0.493f * (b - yv);
                            float v  = 0.877f * (r - yv);
                            cv = yv + u * (float)sin(ph) + vsign * v * (float)cos(ph);
                        }
                        cvbs21[i] = cv;
                    }

                    /* 4 test scenarios: 0=Clean 25dB 1-ant, 1=Hot VTX +1.5MHz/4MHz 1-ant,
                     * 2=Multipath 92% fade+4kHz spin 2-ant, 3=Weak Fringe 6dB 2-ant */
                    const struct { double cn_db, dev_hz, lo_hz; int dual, mp; } sc[4] = {
                        { 25.0, 2600000.0,       0.0, 0, 0 },
                        { 22.0, 4000000.0, 1500000.0, 0, 0 },
                        { 16.0, 2600000.0,  200000.0, 1, 1 },
                        {  6.0, 2600000.0,  150000.0, 1, 0 }
                    };
                    uint64_t rng = 0x20261210cafebabeULL;
                    for (int s = 0; s < 4; s++) {
                        double amp = 2400.0;
                        double sig_n = amp / sqrt(2.0 * pow(10.0, sc[s].cn_db / 10.0));
                        double phi = 0.0;
                        for (uint32_t i = 0u; i < ns15; i++) {
                            double inst_f = sc[s].lo_hz + (double)(cvbs21[i] - 0.20f) * sc[s].dev_hz;
                            phi += two_pi * inst_f / fs15;
                            double ga = 1.0, gb = sc[s].dual ? 1.0 : 0.0, dph = 1.15;
                            if (sc[s].mp) {
                                double t = (double)i / fs15;
                                ga = 0.08 + 0.92 * fabs(sin(two_pi * 180.0 * t));
                                gb = 0.08 + 0.92 * fabs(cos(two_pi * 180.0 * t));
                                dph = two_pi * 4000.0 * t;
                            }
                            /* Fast Box-Muller Gaussian pairs */
                            double u1, u2, u3, u4;
                            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                            u1 = ((double)(rng >> 11) + 1.0) * (1.0 / 9007199254740993.0);
                            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                            u2 = ((double)(rng >> 11)) * (1.0 / 9007199254740992.0);
                            double n0 = sqrt(-2.0 * log(u1)) * cos(two_pi * u2) * sig_n;
                            double n1 = sqrt(-2.0 * log(u1)) * sin(two_pi * u2) * sig_n;
                            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                            u3 = ((double)(rng >> 11) + 1.0) * (1.0 / 9007199254740993.0);
                            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                            u4 = ((double)(rng >> 11)) * (1.0 / 9007199254740992.0);
                            double n2 = sqrt(-2.0 * log(u3)) * cos(two_pi * u4) * sig_n;
                            double n3 = sqrt(-2.0 * log(u3)) * sin(two_pi * u4) * sig_n;
                            double vi_a = amp * ga * cos(phi) + n0, vq_a = amp * ga * sin(phi) + n1;
                            double vi_b = sc[s].dual ? (amp * gb * cos(phi + dph) + n2) : 0.0;
                            double vq_b = sc[s].dual ? (amp * gb * sin(phi + dph) + n3) : 0.0;
                            ia21[2u * i] = (int16_t)(vi_a > 32700 ? 32700 : (vi_a < -32700 ? -32700 : vi_a));
                            ia21[2u * i + 1u] = (int16_t)(vq_a > 32700 ? 32700 : (vq_a < -32700 ? -32700 : vq_a));
                            ib21[2u * i] = (int16_t)(vi_b > 32700 ? 32700 : (vi_b < -32700 ? -32700 : vi_b));
                            ib21[2u * i + 1u] = (int16_t)(vq_b > 32700 ? 32700 : (vq_b < -32700 ? -32700 : vq_b));
                        }

                        /* Pipeline A (NEW CP): exact s2_cp_hook.c 15.36M [1,1]/2 IF + 360-MRC + CLZ LUT64 + Click */
                        {
                            uint32_t ma_e = 0u;
                            for (uint32_t k = 0u; k < 256u; k++)
                                ma_e += (uint32_t)(abs(ia21[2u * k]) + abs(ia21[2u * k + 1u]));
                            uint32_t ma = ma_e >> 9;
                            if (ma > 2048u) ma = 2048u;
                            uint32_t cthr = (ma >= 24u) ? ((ma * ma) >> 5) : 0u;
                            int32_t rpa_i = 0, rpa_q = 0, rpb_i = 0, rpb_q = 0;
                            int32_t pza_i = 1, pza_q = 0, pzb_i = 1, pzb_q = 0;
                            uint8_t pang = 0u;
                            for (uint32_t i = 0u; i < ns15; i++) {
                                int32_t ai = ia21[2u * i] >> 1, aq = ia21[2u * i + 1u] >> 1;
                                int32_t bi = ib21[2u * i] >> 1, bq = ib21[2u * i + 1u] >> 1;
                                int32_t fa_i = (ai + rpa_i) >> 1, fa_q = (aq + rpa_q) >> 1;
                                int32_t fb_i = (bi + rpb_i) >> 1, fb_q = (bq + rpb_q) >> 1;
                                rpa_i = ai; rpa_q = aq; rpb_i = bi; rpb_q = bq;
                                int32_t dx = fa_i * pza_i + fa_q * pza_q + fb_i * pzb_i + fb_q * pzb_q;
                                int32_t dy = fa_q * pza_i - fa_i * pza_q + fb_q * pzb_i - fb_i * pzb_q;
                                pza_i = fa_i; pza_q = fa_q; pzb_i = fb_i; pzb_q = fb_q;
                                uint32_t ax = (uint32_t)(dx ^ (dx >> 31));
                                uint32_t ay = (uint32_t)(dy ^ (dy >> 31));
                                uint32_t m = ax | ay;
                                uint8_t y;
                                if (m < cthr) {
                                    y = pang;
                                } else {
                                    uint32_t sh = 27u - (uint32_t)__builtin_clz(m | 16u);
                                    uint32_t idx = ((uint32_t)(dx >> sh) & 63u) | (((uint32_t)(dy >> sh) & 63u) << 6);
                                    y = (uint8_t)cp_lut64[idx];
                                }
                                pang = y;
                                out_cp[i] = (int8_t)y;
                            }
                        }

                        /* Pipeline B (OLD AP): exact 10.24M 6-bit AGC phase LUT + 3:2 midpoint + 4-quad block MRC */
                        uint32_t ap_len = 0u;
                        {
                            uint8_t pph = 0u;
                            uint32_t n12 = (ns15 - 12u) / 12u;
                            uint32_t blk = 0u;
                            int mode = 0;
                            uint32_t agc = 20u;
                            for (uint32_t g = 0u; g < n12; g++) {
                                if ((g % 320u) == 0u) {
                                    uint32_t ea = 0u, eb = 0u; int32_t cre = 0, cim = 0;
                                    for (uint32_t j = 0u; j < 4u; j++) {
                                        uint32_t k = g * 12u + j * 120u;
                                        if (k >= ns15) break;
                                        int32_t ai = ia21[2u * k] >> 1, aq = ia21[2u * k + 1u] >> 1;
                                        int32_t bi = ib21[2u * k] >> 1, bq = ib21[2u * k + 1u] >> 1;
                                        ea += (uint32_t)(ai * ai + aq * aq) >> 6;
                                        eb += (uint32_t)(bi * bi + bq * bq) >> 6;
                                        cre += (ai * bi + aq * bq) >> 6;
                                        cim += (ai * bq - aq * bi) >> 6;
                                    }
                                    if (!sc[s].dual || ea >= (eb << 1)) mode = 0;
                                    else if (eb >= (ea << 1)) mode = 1;
                                    else if (abs(cre) >= abs(cim)) mode = (cre >= 0) ? 2 : 3;
                                    else mode = (cim >= 0) ? 4 : 5;
                                    uint32_t ez = (mode == 0) ? ea : ((mode == 1) ? eb : ((ea + eb) >> 1));
                                    uint32_t rz = (uint32_t)sqrt((double)(ez ? ez : 1u));
                                    agc = ((mode >= 2) ? 6400u : 5632u) / (rz ? rz : 1u);
                                    if (agc < 1u) agc = 1u; else if (agc > 28672u) agc = 28672u;
                                    blk++;
                                }
                                (void)blk;
                                int32_t zi[12], zq[12];
                                for (int k = 0; k < 12; k++) {
                                    uint32_t idx = g * 12u + (uint32_t)k;
                                    int32_t ai = ia21[2u * idx], aq = ia21[2u * idx + 1u];
                                    int32_t bi = ib21[2u * idx], bq = ib21[2u * idx + 1u];
                                    if (mode == 0)      { zi[k] = ai; zq[k] = aq; }
                                    else if (mode == 1) { zi[k] = bi; zq[k] = bq; }
                                    else if (mode == 2) { zi[k] = (ai + bi) >> 1; zq[k] = (aq + bq) >> 1; }
                                    else if (mode == 3) { zi[k] = (ai - bi) >> 1; zq[k] = (aq - bq) >> 1; }
                                    else if (mode == 4) { zi[k] = (ai + bq) >> 1; zq[k] = (aq - bi) >> 1; }
                                    else                { zi[k] = (ai - bq) >> 1; zq[k] = (aq + bi) >> 1; }
                                }
                                int32_t si[8] = {
                                    zi[0], (zi[1] + zi[2]) >> 1, zi[3], (zi[4] + zi[5]) >> 1,
                                    zi[6], (zi[7] + zi[8]) >> 1, zi[9], (zi[10] + zi[11]) >> 1
                                };
                                int32_t sq[8] = {
                                    zq[0], (zq[1] + zq[2]) >> 1, zq[3], (zq[4] + zq[5]) >> 1,
                                    zq[6], (zq[7] + zq[8]) >> 1, zq[9], (zq[10] + zq[11]) >> 1
                                };
                                for (int o = 0; o < 8; o++) {
                                    int32_t xi = ((si[o] >> 1) * (int32_t)agc) >> 10;
                                    int32_t xq = ((sq[o] >> 1) * (int32_t)agc) >> 10;
                                    if (xi > 31) xi = 31; else if (xi < -32) xi = -32;
                                    if (xq > 31) xq = 31; else if (xq < -32) xq = -32;
                                    uint8_t ph_o = (uint8_t)ap_lut64[((uint32_t)xi & 63u) | (((uint32_t)xq & 63u) << 6)];
                                    out_ap[ap_len++] = (int8_t)(ph_o - pph);
                                    pph = ph_o;
                                }
                            }
                        }

                        /* Decode both through real fm_cvbs_demod.c and measure white-bar flat noise SD */
                        for (int who = 0; who < 2; who++) {
                            memset(d21, 0, sizeof(*d21));
                            fm_cvbs_init(d21, who ? 15360000u : 10240000u, 1);
                            fm_cvbs_set_video_mode(d21, CVBS_VMODE_QUALITY);
                            uint32_t off = who ? 12000u : 8000u;
                            uint32_t len = who ? 315392u : 212992u;
                            if (who && off + len > ns15) len = ns15 - off;
                            if (!who && off + len > ap_len) len = ap_len - off;
                            int ok_d = fm_cvbs_decode_field_tbc_i8(d21, (who ? out_cp : out_ap) + off, len);
                            double sum = 0.0, sum2 = 0.0; int n = 0;
                            /* White bar (x=16..64), plus Yellow bar (x=96..144) on Hot VTX where peak
                             * Y+chroma hits >5.12 MHz (10.24M Nyquist wrap vs 15.36M clean headroom!) */
                            int x0 = (s == 1) ? 96 : 16;
                            int x1 = (s == 1) ? 144 : 64;
                            for (int y = 60; y < 220; y++) {
                                for (int x = x0; x < x1; x++) {
                                    uint32_t px = d21->fb[y * 640 + x];
                                    double l = (double)((px >> 16) & 0xffu);
                                    sum += l; sum2 += l * l; n++;
                                }
                            }
                            double mu = n ? (sum / n) : 0.0;
                            double var = n ? (sum2 / n - mu * mu) : 0.0;
                            double sd = var > 0.0 ? sqrt(var) : 0.0;
                            if (s == 0) { if (who) { sd_clean_cp = sd; if (!ok_d || !d21->color_locked) t21_ok = 0; } else sd_clean_ap = sd; }
                            if (s == 1) { if (who) { sd_hot_cp   = sd; if (!ok_d || !d21->color_locked) t21_ok = 0; } else sd_hot_ap   = sd; }
                            if (s == 2) { if (who) { sd_mp_cp    = sd; mp_clr_cp = d21->color_locked; if (!ok_d) t21_ok = 0; } else sd_mp_ap = sd; }
                            if (s == 3 && who) { fr_ok_cp = ok_d; fr_lines_cp = (int)d21->hsync_count; }
                        }
                    }
                } else {
                    t21_ok = 0;
                }
                free(cvbs21); free(ia21); free(ib21); free(out_cp); free(out_ap); free(d21);

                printf("TEST21 CP 15.36M DSP vs AP 10.24M:   cleanSD(%.2f->%.2f) hotVTX_SD(%.2f->%.2f) mpathSD(%.2f->%.2f clr=%d) fringe6dB(ok=%d lines=%d)\n",
                       sd_clean_ap, sd_clean_cp, sd_hot_ap, sd_hot_cp, sd_mp_ap, sd_mp_cp, mp_clr_cp, fr_ok_cp, fr_lines_cp);
                if (!t21_ok || sd_clean_cp >= sd_clean_ap || sd_hot_cp >= sd_hot_ap * 0.65 ||
                    !mp_clr_cp || sd_mp_cp >= sd_mp_ap * 0.75 || !fr_ok_cp || fr_lines_cp < 200) {
                    fprintf(stderr, "FAIL TEST21 (CP 15.36 MSPS DSP offload quality verification)\n");
                    failures++;
                }
            }

            free(bb_rap);
            free(bb_p4);
            free(bb_p6);
            free(bb_i);
        }

        free(paused_bb);
        free(ph);
        free(iq);
    }

    /* TEST22: native-resolution rows for the presenter scaler (SHM v3, adapted from HaloG3N). */
    {
        fm_cvbs_demod_t *td = (fm_cvbs_demod_t *)calloc(1, sizeof(fm_cvbs_demod_t));
        uint32_t *one  = (uint32_t *)malloc(640u * 576u * 4u);
        uint32_t *stg  = (uint32_t *)malloc(640u * 576u * 4u);
        uint32_t *junk = (uint32_t *)malloc(640u * 576u * 4u);
        int t22_ok = 1, t22_cases = 0;
        fm_cvbs_init(td, 10240000u, 1);
        for (int std = 0; std < 2; std++) {
            td->out_h = std ? 288 : 240;
            for (int i = 0; i < td->out_h * 640; i++)
                td->fb[i] = 0xff000000u | ((uint32_t)(i * 2654435761u) >> 8);
            for (int mode = 0; mode < 4; mode++) {
                for (int par = 0; par < 2; par++) {
                    for (int il = 0; il < 2; il++) {
                        td->deinterlace_mode = (cvbs_deint_t)(mode == 3 ? CVBS_DEINT_ELA : mode);
                        td->video_mode = (mode == 3) ? CVBS_VMODE_RAW_CLR : CVBS_VMODE_QUALITY;
                        if (mode == 3) td->deinterlace_mode = CVBS_DEINT_BOB;
                        td->field_parity = par;
                        td->interlaced_score = il ? 6 : 0;
                        int rows = 0, fh = 0;
                        unsigned fmt = 0u;
                        fm_cvbs_native_geometry(td, &rows, &fh, &fmt);
                        int full = (td->deinterlace_mode == CVBS_DEINT_ELA);
                        if (fh != 2 * td->out_h) t22_ok = 0;
                        if (full ? (rows != 2 * td->out_h || (fmt & FM_NATIVE_FIELD))
                                 : (rows != td->out_h || !(fmt & FM_NATIVE_FIELD))) t22_ok = 0;
                        if (!full && ((fmt & FM_NATIVE_PARITY) != 0u) != (il && par)) t22_ok = 0;
                        if (((fmt & FM_NATIVE_NEAREST) != 0u) != (mode == 3)) t22_ok = 0;
                        memset(one, 0x5a, 640u * 576u * 4u);
                        memset(stg, 0xa5, 640u * 576u * 4u);
                        fm_cvbs_render_native_rows(td, one, 640, 0, rows);
                        int done = 0, strip_h = td->out_h / 4;
                        for (int k = 0; k < 3; k++) {
                            int ready = fm_cvbs_native_rows_ready(td, (k + 1) * strip_h - 2);
                            if (ready < done || ready > rows) t22_ok = 0;
                            memcpy(junk, td->fb, (size_t)td->out_h * 640u * 4u);
                            int dec = (k + 1) * strip_h - 2;
                            for (int i = dec * 640; i < td->out_h * 640; i++) td->fb[i] ^= 0x00ffffffu;
                            fm_cvbs_render_native_rows(td, stg, 640, done, ready);
                            memcpy(td->fb, junk, (size_t)td->out_h * 640u * 4u);
                            done = ready;
                        }
                        if (fm_cvbs_native_rows_ready(td, td->out_h) != rows) t22_ok = 0;
                        fm_cvbs_render_native_rows(td, stg, 640, done, rows);
                        if (memcmp(one, stg, (size_t)rows * 640u * 4u) != 0) t22_ok = 0;
                        int cp = (full && il) ? (par & 1) : 0;
                        for (int fy = 0; fy < rows; fy++) {
                            int src = full ? ((fy & 1) == cp ? fy >> 1 : -1) : fy;
                            if (src >= 0 && memcmp(&one[fy * 640], &td->fb[src * 640], 640u * 4u) != 0) t22_ok = 0;
                        }
                        t22_cases++;
                    }
                }
            }
        }
        printf("TEST22 NATIVE ROWS + STAGED == ONE-SHOT: cases=%d ok=%d\n", t22_cases, t22_ok);
        if (!t22_ok || t22_cases != 32) {
            fprintf(stderr, "FAIL TEST22 (native-resolution rows / staged rendering)\n");
            failures++;
        }
        free(junk);
        free(stg);
        free(one);
        free(td);
    }

    /* TEST23: grey horizontal bands on RF blip (adapted from HaloG3N). */
    {
        uint32_t n15 = 0u;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 12, 25.0f, 0.0f, 2.2e6f, 0, &n15);
        uint32_t g3 = n15 / 3u, n10 = g3 * 2u;
        int8_t *fm = (int8_t *)malloc(n10);
        int t23_grey[3] = { 999, 999, 999 };
        const int blip_n[3] = { 10, 20, 40 };
        if (iq && fm) {
            int16_t pi = 1, pq = 0;
            for (uint32_t g = 0u; g < g3; g++) {
                uint32_t k = g * 3u;
                int16_t i0 = iq[2u * k], q0 = iq[2u * k + 1u];
                int16_t im = (int16_t)(((int32_t)iq[2u * (k + 1u)] + iq[2u * (k + 2u)]) >> 1);
                int16_t qm = (int16_t)(((int32_t)iq[2u * (k + 1u) + 1u] + iq[2u * (k + 2u) + 1u]) >> 1);
                fm[2u * g] = odji_fm_s8_phase(pi, pq, i0, q0);
                fm[2u * g + 1u] = odji_fm_s8_phase(i0, q0, im, qm);
                pi = im; pq = qm;
            }
            const double Ln10 = 10240000.0 / 15734.265734265734;
            for (int bi = 0; bi < 3; bi++) {
                fm_cvbs_demod_t *d = (fm_cvbs_demod_t *)calloc(1, sizeof *d);
                fm_cvbs_init(d, 10240000u, 1);
                fm_cvbs_set_video_mode(d, CVBS_VMODE_QUALITY);
                uint32_t f_off = (uint32_t)(0.35 * 262.0 * Ln10);
                if (d && fm_cvbs_decode_field_tbc_i8(d, fm + f_off, 180224u)) {
                    double v_abs = (double)f_off + d->tbc_vsync_off;
                    const double L = d->tbc_L_exact;
                    int clean_sat = 0, clean_n = 0, grey = 0, rows = 0;
                    uint32_t rs = 99u;
                    for (int fi = 0; fi < 8; fi++) {
                        for (int st = 0; st < 4; st++) {
                            double ws_d = (st == 0) ? (v_abs - 10.0 * L) : (v_abs + (double)(20 + st * 60 - 3) * L);
                            double we_d = (st == 3) ? (v_abs + (double)(20 + 240 + 2.5) * L)
                                                    : (v_abs + (double)(20 + (st + 1) * 60 + 3.5) * L);
                            if (ws_d < 0.0 || we_d >= (double)n10) continue;
                            uint32_t ws = (uint32_t)ws_d, wl = (uint32_t)(we_d - ws_d);
                            int8_t *buf = (int8_t *)malloc(wl);
                            memcpy(buf, fm + ws, wl);
                            int blip = (fi >= 4 && st == 1);
                            if (blip) {
                                uint32_t b0 = (uint32_t)(20.0 * L), b1 = (uint32_t)((20.0 + blip_n[bi]) * L);
                                for (uint32_t k = b0; k < b1 && k < wl; k++) {
                                    rs = rs * 1664525u + 1013904223u;
                                    buf[k] = (int8_t)(rs >> 24);
                                }
                            }
                            double vr = v_abs - (double)ws;
                            int rc = fm_cvbs_decode_strip_tbc_i8(d, buf, wl, st, 4, &vr);
                            free(buf);
                            if (rc == 1) v_abs = (double)ws + vr;
                            if (fi == 3 && st == 3) {
                                for (int y = 70; y < 120; y++) {
                                    int s = 0, n = 0;
                                    for (int x = 40; x < 600; x += 3, n++) {
                                        uint32_t p = d->fb[y * 640 + x];
                                        int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
                                        int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
                                        int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
                                        s += mx - mn;
                                    }
                                    clean_sat += s / n; clean_n++;
                                }
                            }
                            if (blip && rc == 1 && clean_n) {
                                for (int y = 60; y < 120; y++) {
                                    int s = 0, n = 0;
                                    for (int x = 40; x < 600; x += 3, n++) {
                                        uint32_t p = d->fb[y * 640 + x];
                                        int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
                                        int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
                                        int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
                                        s += mx - mn;
                                    }
                                    rows++;
                                    if ((s / n) * 100 < (clean_sat / clean_n) * 30) grey++;
                                }
                            }
                        }
                        v_abs += 262.0 * L;
                    }
                    t23_grey[bi] = rows ? (grey * 100 / rows) : 999;
                }
                free(d);
            }
        }
        free(iq);
        free(fm);
        printf("TEST23 GREY-BAND RF BLIP (10.24M):   grey rows of the blip strip: 10ln=%d%% 20ln=%d%% 40ln=%d%%\n",
               t23_grey[0], t23_grey[1], t23_grey[2]);
        if (t23_grey[0] > 5 || t23_grey[1] > 25 || t23_grey[2] > 75) {
            fprintf(stderr, "FAIL TEST23 (RF blip must not grey the whole strip)\n");
            failures++;
        }
    }

    /* TEST24: motion-compensated gap concealment (adapted from HaloG3N). */
    {
        fm_cvbs_demod_t *d = (fm_cvbs_demod_t *)calloc(1, sizeof *d);
        static uint32_t truth[640 * 240];
        int t24_ok = d != NULL;
        double ps_min = 999.0, gain_min = 999.0;
        int blk_rows = 0;
        char mv[64] = "";
        for (int cs = 0; cs < 2 && t24_ok; cs++) {
            const int p0 = cs, p1 = cs ^ 1;
            fm_cvbs_init(d, 10240000u, 1);
            d->out_h = 240;
            t24_field(d->fb, 240, 0, p0, 0, 240);
            for (int y = 0; y < 240; y++) d->row_ok[y] = 1u;
            fm_cvbs_field_end(d, 1);
            t24_field(d->fb, 240, 1, p1, 0, 60);
            t24_field(d->fb, 240, 1, p1, 180, 240);
            for (int y = 0; y < 240; y++) d->row_ok[y] = (y < 60 || y >= 180) ? 1u : 0u;
            t24_field(truth, 240, 1, p1, 0, 240);
            int n = fm_cvbs_conceal_field(d);
            double se = 0.0, se0 = 0.0;
            long cnt = 0;
            for (int y = 60; y < 180; y++) {
                long rs = 0;
                for (int x = 0; x < 640; x++) rs += (d->fb[y * 640 + x] >> 8) & 255u;
                if (rs < 10L * 640L) blk_rows++;
                for (int x = 40; x < 600; x++) {
                    double a = (double)((d->fb[y * 640 + x] >> 8) & 255u);
                    double b = (double)((truth[y * 640 + x] >> 8) & 255u);
                    double z = t24_scene((double)x, (double)(2 * y + p0));
                    se += (a - b) * (a - b);
                    se0 += (z - b) * (z - b);
                    cnt++;
                }
            }
            double ps  = 10.0 * log10(255.0 * 255.0 / (se / (double)cnt + 1e-9));
            double ps0 = 10.0 * log10(255.0 * 255.0 / (se0 / (double)cnt + 1e-9));
            if (ps < ps_min) ps_min = ps;
            if (ps - ps0 < gain_min) gain_min = ps - ps0;
            snprintf(mv + strlen(mv), sizeof mv - strlen(mv), "%s%d,%d", cs ? " " : "", d->cc_dx, d->cc_dy2);
            if (n != 120 || d->cc_dx != 3 || d->cc_dy2 != (p0 == 0 ? 1 : 3)) t24_ok = 0;
        }
        if (ps_min < 30.0 || gain_min < 6.0 || blk_rows) t24_ok = 0;
        printf("TEST24 GAP CONCEALMENT (MOTION):     mv(dx,dy2)=%s psnr_min=%.1fdB gain_min=%+.1fdB black_rows=%d ok=%d\n",
               mv, ps_min, gain_min, blk_rows, t24_ok);
        if (!t24_ok) {
            fprintf(stderr, "FAIL TEST24 (gap concealment)\n");
            failures++;
        }
        free(d);
    }

    /* TEST25: strip loop through radio gaps + blanking-line guard (adapted from HaloG3N). */
    {
        uint32_t n15 = 0u;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 12, 25.0f, 0.0f, 2.2e6f, 0, &n15);
        uint32_t g3 = n15 / 3u, n10 = g3 * 2u;
        int8_t *fm = (int8_t *)malloc(n10);
        fm_cvbs_demod_t *d = (fm_cvbs_demod_t *)calloc(1, sizeof *d);
        static uint32_t clean[640 * 288];
        int presented = 0, fields = 0, black = 0, par_flip = 0, vbi_r0 = -1, have_clean = 0;
        uint32_t cc_f = 0u;
        if (iq && fm && d) {
            int16_t pi = 1, pq = 0;
            for (uint32_t g = 0u; g < g3; g++) {
                uint32_t k = g * 3u;
                int16_t i0 = iq[2u * k], q0 = iq[2u * k + 1u];
                int16_t im = (int16_t)(((int32_t)iq[2u * (k + 1u)] + iq[2u * (k + 2u)]) >> 1);
                int16_t qm = (int16_t)(((int32_t)iq[2u * (k + 1u) + 1u] + iq[2u * (k + 2u) + 1u]) >> 1);
                fm[2u * g] = odji_fm_s8_phase(pi, pq, i0, q0);
                fm[2u * g + 1u] = odji_fm_s8_phase(i0, q0, im, qm);
                pi = im; pq = qm;
            }
            const double Ln10 = 10240000.0 / 15734.265734265734;
            fm_cvbs_init(d, 10240000u, 1);
            fm_cvbs_set_video_mode(d, CVBS_VMODE_QUALITY);
            uint32_t f_off = (uint32_t)(0.35 * 262.0 * Ln10);
            if (fm_cvbs_decode_field_tbc_i8(d, fm + f_off, 180224u)) {
                double v_abs = (double)f_off + d->tbc_vsync_off;
                const double L = d->tbc_L_exact;
                int last_par = -1;
                for (int fi = 0; fi < 10; fi++) {
                    for (int st = 0; st < 4; st++) {
                        int lost = (fi == 4 && st == 1) || (fi == 5 && (st == 1 || st == 2)) ||
                                   (fi == 6 && st == 0) || (fi == 9 && st == 3);
                        double ws_d = (st == 0) ? (v_abs - 10.0 * L) : (v_abs + (double)(20 + st * 60 - 3) * L);
                        double we_d = (st == 3) ? (v_abs + (double)(20 + 240 + 2.5) * L)
                                                : (v_abs + (double)(20 + (st + 1) * 60 + 3.5) * L);
                        if (lost && st == 0) fm_cvbs_notify_skipped_strip0(d); /* as the daemon does */
                        if (lost || ws_d < 0.0 || we_d >= (double)n10) continue;
                        uint32_t ws = (uint32_t)ws_d, wl = (uint32_t)(we_d - ws_d);
                        int8_t *buf = (int8_t *)malloc(wl);
                        memcpy(buf, fm + ws, wl);
                        if (fi == 8 && st == 2 && vbi_r0 >= 0) {
                            uint32_t li = (uint32_t)(L + 0.5);
                            for (int r = vbi_r0; r < vbi_r0 + 12; r++) {
                                double dst = v_abs + (double)(20 + r) * L - (double)ws;
                                double src = v_abs + 14.0 * L;
                                if (dst < 0.0 || dst + li >= (double)wl || src < 0.0) continue;
                                memcpy(buf + (uint32_t)dst, fm + (uint32_t)src, li);
                            }
                        }
                        double vr = v_abs - (double)ws;
                        int rc = fm_cvbs_decode_strip_tbc_i8(d, buf, wl, st, 4, &vr);
                        free(buf);
                        if (rc == 1) v_abs = (double)ws + vr;
                    }
                    fields++;
                    int pres = fm_cvbs_rows_ok(d) >= 24;
                    fm_cvbs_field_finish(d);
                    if (pres) {
                        presented++;
                        fm_cvbs_conceal_field(d);
                        if (fi >= 4) {
                            int hh = d->out_h > 288 ? 288 : d->out_h;
                            for (int y = 0; y < hh; y++) {
                                long cs = 0, ps = 0;
                                for (int x = 40; x < 600; x += 2) {
                                    cs += (d->fb[y * 640 + x] >> 8) & 255u;
                                    ps += (clean[y * 640 + x] >> 8) & 255u;
                                }
                                if (cs < 8L * 280L && ps > 40L * 280L) black++;
                            }
                        }
                        if (fi == 3) {
                            memcpy(clean, d->fb, sizeof clean);
                            have_clean = 1;
                            int best = -1; long bmin = 0;
                            for (int r0 = 124; r0 + 12 <= 176; r0++) {
                                long mn = 1L << 30;
                                for (int y = r0; y < r0 + 12; y++) {
                                    long s = 0;
                                    for (int x = 8; x < 632; x += 4) s += (clean[y * 640 + x] >> 8) & 255u;
                                    if (s < mn) mn = s;
                                }
                                if (mn > bmin) { bmin = mn; best = r0; }
                            }
                            if (bmin > 60L * 156L) vbi_r0 = best;
                        }
                    }
                    if (d->field_parity_valid) {
                        if (last_par >= 0 && fi >= 5 && d->interlaced_score < 2 && d->field_parity != last_par) par_flip++;
                        last_par = d->field_parity;
                    }
                    fm_cvbs_field_end(d, pres);
                    v_abs += 262.0 * L;
                }
                cc_f = d->cc_fields;
            }
        }
        int t25_ok = (fields == 10 && presented == 10 && black == 0 && have_clean && vbi_r0 >= 0 &&
                      d && d->cc_black >= 6u && cc_f >= 4u && par_flip == 0);
        printf("TEST25 GAP STRIP LOOP (PRESENT ALL): presented=%d/%d concealed=%u black_rows=%d vbi(r0=%d caught=%u) par_flip=%d ok=%d\n",
               presented, fields, cc_f, black, vbi_r0, d ? d->cc_black : 0u, par_flip, t25_ok);
        if (!t25_ok) {
            fprintf(stderr, "FAIL TEST25 (gap strip loop)\n");
            failures++;
        }
        if (d) { /* F02: a skipped strip 0 advances parity exactly once per field */
            d->field_parity = 1; d->field_parity_valid = 1; d->interlaced_score = 4; d->strip0_seen = 0;
            fm_cvbs_notify_skipped_strip0(d);
            fm_cvbs_field_finish(d);
            if (d->field_parity != 0) {
                fprintf(stderr, "FAIL TEST25 (skipped strip 0 double parity flip)\n");
                failures++;
            }
        }
        free(d);
        free(iq);
        free(fm);
    }

    if (ppm_out) {
        save_quad_ppm(ppm_out, ref_img, out_25db, out_10db, out_768m);
        printf("Wrote 4-panel visual verification PPM: %s\n", ppm_out);
    }

    if (failures == 0) {
        printf("fm_cvbs_demod host test: ALL PASS\n");
        return 0;
    }
    return 1;
}
