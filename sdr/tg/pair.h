// SPDX-License-Identifier: AGPL-3.0-or-later
/* Two antennas into one phase stream (IQP_FMT_PH8X2 frames: each antenna's phase byte). b is turned onto a by their mean
 * phase difference, and each is weighed by its phase noise (the variance of its second difference: the picture moves the
 * phase smoothly, noise does not). Simulated, this does as well as maximal ratio combining on full I/Q (2026-12-09). */
#ifndef ANALOG_PAIR_H
#define ANALOG_PAIR_H
#include <stdint.h>

typedef struct {
    float cr, ci;               /* mean of e^{j (a - b)}, smoothed over frames */
    float va, vb;               /* each one's second-difference variance, smoothed */
    int have, lo, hi;           /* the antennas the sums belong to */
} pair_t;

void pair_reset(pair_t *p);
/* pl: the frame's payload (prelude, then n samples), lo: the antenna in the header's fmt; phase bytes into ph */
void pair_phase(pair_t *p, const uint8_t *pl, int n, int lo, const uint8_t *lut, uint8_t *ph);
#endif
