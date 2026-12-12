/* test_race.c: host test of sv_race.h (cc -O2 test_race.c -lm && ./a.out) */
#include <stdio.h>
#include <assert.h>
#include "sv_race.h"
int main(void)
{
    int h, v;
    const double pix = 237.6;
    /* NTSC camera, a few ppm either side of nominal */
    for (double off = -40e-6; off <= 40e-6; off += 1e-6) {
        double T = 1e6 / (60000.0 / 1001.0) * (1 + off);
        double ppm = rc_pick_hv(T, pix, rc_in_row_us(240, 0), &h, &v);
        assert(ppm >= 0 && ppm < 7.0);
        assert(v >= RC_V_MIN && v <= RC_V_MAX && h > 2100);
        assert(fabs(rc_period_us(h, v, pix) / T - 1) < 7e-6);
        assert(fabs(rc_row_us(h, pix) - rc_in_row_us(240, 0)) * RC_ROWS < 2000);
    }
    rc_pick_hv(1e6 / (60000.0 / 1001.0), pix, rc_in_row_us(240, 0), &h, &v);
    printf("NTSC: h=%d v=%d row %.3f us (in %.3f) period %.3f\n", h, v, rc_row_us(h, pix), rc_in_row_us(240, 0),
           rc_period_us(h, v, pix));
    for (double off = -40e-6; off <= 40e-6; off += 1e-6) {
        double T = 20000.0 * (1 + off);
        double ppm = rc_pick_hv(T, pix, rc_in_row_us(288, 1), &h, &v);
        assert(ppm >= 0 && ppm < 7.0 && fabs(rc_row_us(h, pix) - rc_in_row_us(288, 1)) * RC_ROWS < 3000);
    }
    rc_pick_hv(20000.0, pix, rc_in_row_us(288, 1), &h, &v);
    printf("PAL:  h=%d v=%d row %.3f us (in %.3f) period %.3f\n", h, v, rc_row_us(h, pix), rc_in_row_us(288, 1),
           rc_period_us(h, v, pix));
    /* wrap, kth, fit */
    assert(fabs(rc_wrap(16000, 16683) - (16000 - 16683)) < 1e-9 && fabs(rc_wrap(-100, 16683) + 100) < 1e-9);
    double a[5] = { 5, 1, 4, 2, 3 };
    assert(rc_kth(a, 5, 2) == 3);
    double x[4] = { 0, 1, 2, 3 }, y[4] = { 1, 3, 5, 7 }, s, c;
    assert(rc_fit(x, y, 4, &s, &c) == 0 && fabs(s - 2) < 1e-9 && fabs(c - 1) < 1e-9);
    assert(fabs(rc_anchor(1000, 0, 1000, 14) - (2000 - 16 * 14)) < 1e-9);
    printf("race host test: PASS\n");
    return 0;
}
