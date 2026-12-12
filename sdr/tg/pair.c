// SPDX-License-Identifier: AGPL-3.0-or-later
#include "pair.h"
#include "iq_pack.h"
#include <math.h>
#include <string.h>

#define SUM_K   0.25f           /* the sums by a quarter a frame (0.53 ms): fades at flight speed are slower */
#define LEVEL   40.0f           /* the combined sample's size for the phase table, as PHASE8 aims; it takes |I|, |Q| < 64 */

static float g_cos[256], g_sin[256];

void pair_reset(pair_t *p) { memset(p, 0, sizeof *p); }

void pair_phase(pair_t *p, const uint8_t *pl, int n, int lo, const uint8_t *lut, uint8_t *ph)
{
    const uint8_t *s = pl + IQP_PH8X2_PRELUDE;
    const int hi = pl[0], pair = (pl[2] & IQP_PH8X2_PAIR) != 0;
    if (!pair) {                                        /* one antenna: its phase as it is */
        for (int k = 0; k < n; k++) ph[k] = s[2 * k];
        p->have = 0;
        return;
    }
    if (!g_cos[0]) for (int i = 0; i < 256; i++) { g_cos[i] = cosf((float)i * (float)M_PI / 128.0f); g_sin[i] = sinf((float)i * (float)M_PI / 128.0f); }
    if (!p->have || lo != p->lo || hi != p->hi) { pair_reset(p); p->lo = lo; p->hi = hi; }
    /* this frame's mean phase difference and each antenna's second-difference variance (every other sample) */
    float cr = 0, ci = 0, sa = 0, sb = 0;
    int m = 0;
    for (int k = 2; k < n; k += 2) {
        const uint8_t a = s[2 * k], b = s[2 * k + 1], d = (uint8_t)(a - b);
        cr += g_cos[d]; ci += g_sin[d];
        const int da = (int8_t)(uint8_t)(a - 2 * s[2 * k - 2] + s[2 * k - 4]), db = (int8_t)(uint8_t)(b - 2 * s[2 * k - 1] + s[2 * k - 3]);
        sa += (float)(da * da); sb += (float)(db * db); m++;
    }
    if (m) { sa /= (float)m; sb /= (float)m; }
    if (p->have) {
        p->cr += SUM_K * (cr - p->cr); p->ci += SUM_K * (ci - p->ci); p->va += SUM_K * (sa - p->va); p->vb += SUM_K * (sb - p->vb);
    } else { p->cr = cr; p->ci = ci; p->va = sa; p->vb = sb; p->have = 1; }
    const uint8_t rot = (uint8_t)lrintf(atan2f(p->ci, p->cr) * 128.0f / (float)M_PI);
    float wa = 1.0f / (p->va + 0.5f), wb = 1.0f / (p->vb + 0.5f);
    const float g = LEVEL / (wa + wb);                  /* |z| about LEVEL when both agree */
    wa *= g; wb *= g;
    for (int k = 0; k < n; k++) {
        const uint8_t a = s[2 * k], b = (uint8_t)(s[2 * k + 1] + rot);
        float zi = wa * g_cos[a] + wb * g_cos[b], zq = wa * g_sin[a] + wb * g_sin[b];
        const float big = fmaxf(fabsf(zi), fabsf(zq));
        if (big > 63.0f) { const float r = 63.0f / big; zi *= r; zq *= r; }
        const int32_t ii = (int32_t)lrintf(zi), qq = (int32_t)lrintf(zq);
        ph[k] = (uint8_t)iqp_phase_byte(((uint32_t)ii & 0xffffu) | ((uint32_t)qq << 16), 0u, lut);
    }
}
