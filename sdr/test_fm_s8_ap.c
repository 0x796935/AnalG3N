/* Host accuracy test for the AP FM-S8 integer phase discriminator. */
#include <stdio.h>
#include <stdint.h>
#include <math.h>
#include <stdlib.h>
#include "fm_s8_ap.h"

static uint32_t rng = 0x12345678u;
static uint32_t xr(void)
{
    uint32_t x = rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    rng = x;
    return x;
}

int main(void)
{
    double max_err = 0.0;
    int max_r = 0, max_ref = 0;
    for (int n = 0; n < 500000; n++) {
        double a = ((double)(xr() % 2000000u) / 1000000.0 - 1.0) * M_PI;
        double b = ((double)(xr() % 2000000u) / 1000000.0 - 1.0) * M_PI;
        int16_t i0 = (int16_t)(cos(a) * 12000.0);
        int16_t q0 = (int16_t)(sin(a) * 12000.0);
        int16_t i1 = (int16_t)(cos(b) * 12000.0);
        int16_t q1 = (int16_t)(sin(b) * 12000.0);
        double ref = atan2((double)q1 * i0 - (double)i1 * q0,
                           (double)i1 * i0 + (double)q1 * q0) * 127.0 / M_PI;
        int got = odji_fm_s8_phase(i0, q0, i1, q1);
        double err = fabs((double)got - ref);
        if (err > max_err) { max_err = err; max_r = got; max_ref = (int)lround(ref); }
    }
    printf("FM-S8 phase LUT: max error %.3f codes (got %d, ref %d)\n", max_err, max_r, max_ref);
    if (max_err > 2.5) {
        printf("FAIL: phase LUT error too high\n");
        return 1;
    }
    /* Symmetry: reversing the pair negates the phase. */
    for (int n = 0; n < 10000; n++) {
        int16_t i0 = (int16_t)(xr() % 20000u) - 10000;
        int16_t q0 = (int16_t)(xr() % 20000u) - 10000;
        int16_t i1 = (int16_t)(xr() % 20000u) - 10000;
        int16_t q1 = (int16_t)(xr() % 20000u) - 10000;
        int a = odji_fm_s8_phase(i0, q0, i1, q1);
        int b = odji_fm_s8_phase(i1, q1, i0, q0);
        if (abs(a + b) > 1) {
            printf("FAIL: antisymmetry %d %d\n", a, b);
            return 1;
        }
    }
    printf("FM-S8 phase antisymmetry: PASS\n");
    printf("FM-S8 AP host test: ALL PASS\n");
    return 0;
}
