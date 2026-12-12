/* Host test of s2_tg_radio's path (tinkerglass cleaner + our discriminator) with a synthetic 4-antenna FM signal:
 * the ring must carry the instantaneous frequency (128 = pi rad/sample) with the sign of our CP stream, and a lost
 * stretch must become a 0x7f/0x80 hole run.  cc -O2 -I. test_tg_clean.c mrc4.c iqlp.c pair.c offset.c -lm
 * SPDX-License-Identifier: AGPL-3.0-or-later (includes tg_radio_main.c) */
#define TG_NO_MAIN
#include "tg_radio_main.c"
#include <assert.h>

/* radio.c / load.c are device-only */
int radio_open(void) { return -1; }
int radio_tune(int m) { (void)m; return -1; }
int radio_start(int a, uint32_t f) { (void)a; (void)f; return -1; }
void radio_gain(int db) { (void)db; }
radio_frame_t *radio_next(int t) { (void)t; return NULL; }
void radio_done(void) {}
void radio_stats(radio_stats_t *s) { memset(s, 0, sizeof *s); }
void radio_stop(void) {}
void radio_close(void) {}
int radio_load(const char *h, const volatile int *st) { (void)h; (void)st; return -1; }
int radio_stock(int w) { (void)w; return -1; }
uint64_t now_us(void) { return 0; }

static double gauss(void) { double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0); return sqrt(-2 * log(u)) * cos(2 * M_PI * v); }

int main(void)
{
    unlink("/tmp/test-tg-ring.bin");
    assert(shm_open_ring("/tmp/test-tg-ring.bin", 5800) == 0);
    g_mrc4_dc = 3;
    static radio_frame_t fr;
    const int N = 3966, FRAMES = 60;
    const double amp[4] = { 40, 28, 12, 6 }, off[4] = { 0.3, 2.1, -1.4, 0.9 };
    static double want[60 * 3966];
    double ph = 0;
    for (int f = 0, k = 0; f < FRAMES; f++) {
        fr.u.h.magic = IQP_MAGIC; fr.u.h.fmt = IQP_FMT_IQ8X4; fr.u.h.n = N; fr.u.h.lost = 0; fr.u.h.peak = 40;
        int8_t *s = (int8_t *)(fr.u.bytes + sizeof fr.u.h);
        for (int i = 0; i < N; i++, k++) {
            const double dph = 0.35 * M_PI * sin(2 * M_PI * k / 1537.0);   /* ~10 kHz at 15.36 MS/s, +-0.35 pi */
            ph += dph;
            want[k] = dph * 128 / M_PI;
            for (int a = 0; a < 4; a++) {
                s[8 * i + 2 * a]     = (int8_t)lrint(amp[a] * cos(ph + off[a]) + 3 * gauss());
                s[8 * i + 2 * a + 1] = (int8_t)lrint(amp[a] * sin(ph + off[a]) + 3 * gauss());
            }
        }
        clean(&fr);
    }
    const uint64_t wr = S->wr;
    printf("ring %llu bytes for %d samples, ant share %u/%u/%u/%u %%\n", (unsigned long long)wr, FRAMES * N,
           S->ant_pct[0], S->ant_pct[1], S->ant_pct[2], S->ant_pct[3]);
    assert(wr >= (uint64_t)(FRAMES * N - 64) && wr <= (uint64_t)(FRAMES * N));
    /* align (the cleaner's filter delays) and compare after the first 20 frames (offset learning, filter fill) */
    double best = 1e9; int lag = 0;
    for (int L = -40; L <= 40; L++) {
        double e = 0; int m = 0;
        for (uint64_t i = 20 * N; i + 64 < wr && i >= 40; i++) { const double d = (int8_t)R[i] - want[(int64_t)i + 1 + L]; e += d * d; m++; }
        if (e / m < best) { best = e / m; lag = L; }
    }
    printf("rms error %.2f codes at lag %d\n", sqrt(best), lag);
    assert(sqrt(best) < 6.0);                        /* +-45 codes of swing: sign and scale right */
    for (uint64_t i = 0; i < wr; i++) assert((int8_t)R[i] != -128);
    /* a lost stretch: a hole run of >= 256 markers, then the stream again */
    const uint64_t w0 = S->wr;
    fr.u.h.lost = 6000; clean(&fr);
    int run = 0;
    for (uint64_t i = w0; i < S->wr; i++) { if (R[i] == 0x7f || R[i] == 0x80) run++; else break; }
    printf("hole run %d\n", run);
    assert(run >= 256 && S->lost_total == 6000);
    /* the best pair (IQP_FMT_PH8X2): antenna 2 strong, 0 weak and 1.7 rad turned; the pair combined like four */
    {
        const uint64_t p0 = S->wr;
        static radio_frame_t pf;
        const int M = 8182, PF = 20;
        static double pw[20 * 8182];
        double q = 0;
        for (int f = 0, k = 0; f < PF; f++) {
            pf.u.h.magic = IQP_MAGIC; pf.u.h.fmt = (uint8_t)(IQP_FMT_PH8X2 | 0u << 4); pf.u.h.n = (uint16_t)M; pf.u.h.lost = 0;
            uint8_t *pl = pf.u.bytes + sizeof pf.u.h;
            pl[0] = 2; pl[1] = 0; pl[2] = IQP_PH8X2_PAIR; pl[3] = 0;
            for (int i = 0; i < M; i++, k++) {
                const double dph = 0.3 * M_PI * sin(2 * M_PI * k / 1537.0);
                q += dph; pw[k] = dph * 128 / M_PI;
                pl[IQP_PH8X2_PRELUDE + 2 * i]     = (uint8_t)lrint((q + 0.15 * gauss()) * 128 / M_PI);
                pl[IQP_PH8X2_PRELUDE + 2 * i + 1] = (uint8_t)lrint((q - 1.7 + 0.03 * gauss()) * 128 / M_PI);
            }
            clean(&pf);
        }
        const uint64_t got = S->wr - p0;
        double e = 0; int m = 0;
        for (uint64_t i = 4 * (uint64_t)M; i + 1 < got; i++) { const double d = (int8_t)R[(p0 + i) & (TG_RING - 1u)] - pw[i + 1]; e += d * d; m++; }
        printf("pair: %llu bytes for %d samples, rms error %.2f codes\n", (unsigned long long)got, PF * M, sqrt(e / m));
        assert(got >= (uint64_t)(PF * M - 64) && sqrt(e / m) < 6.0);
    }
    puts("test_tg_clean: PASS");
    return 0;
}
