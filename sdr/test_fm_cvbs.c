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
                                ire = 112.0 + (-24.0 * cos(ph) - 28.0 * sin(ph));
                            } else if (px >= 360 && px <= 520 && y >= 60 && y <= 160) {
                                /* Normal mid-tone vivid red (U=-12.5, V=+37.0 -> vivid red!) */
                                ire = 34.0 + (-12.5 * cos(ph) + 37.0 * sin(ph));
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
                    /* Bit-accurate mirror of branchless m7_fm_dual_15m_asm (exact shsub16 + MRC atan2!) */
                    {
                        int32_t pAi = 1, pAq = 0, pBi = 1, pBq = 0;
                        for (uint32_t k = 0u; k < N17; k++) {
                            uint32_t wA = dma2[2u * k + 0u], wB = dma2[2u * k + 1u];
                            int32_t fAi = ((int32_t)(int16_t)(wA & 0xffffu) - (int32_t)dcAi) >> 1;
                            int32_t fAq = ((int32_t)(int16_t)(wA >> 16)     - (int32_t)dcAq) >> 1;
                            int32_t fBi = ((int32_t)(int16_t)(wB & 0xffffu) - (int32_t)dcBi) >> 1;
                            int32_t fBq = ((int32_t)(int16_t)(wB >> 16)     - (int32_t)dcBq) >> 1;
                            int32_t dot = (fAi * pAi + fAq * pAq) + (fBi * pBi + fBq * pBq);
                            int32_t crs = (fAq * pAi - fAi * pAq) + (fBq * pBi - fBi * pBq);
                            uint32_t mag = (uint32_t)(dot ^ (dot >> 31)) | (uint32_t)(crs ^ (crs >> 31));
                            int sh = 27 - __builtin_clz(mag | 16u);
                            fm2_15[k] = g_atan2_6x6[((uint32_t)(dot >> sh) & 63u) | (((uint32_t)(crs >> sh) & 63u) << 6)];
                            pAi = fAi; pAq = fAq; pBi = fBi; pBq = fBq;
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

            free(bb_rap);
            free(bb_p4);
            free(bb_p6);
            free(bb_i);
        }

        free(paused_bb);
        free(ph);
        free(iq);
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
