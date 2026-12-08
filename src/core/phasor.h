/*
 * GridTrip: one cycle sliding DFT phasor estimator.
 *
 * Each call to gt_dft_push() takes one sample and updates the fundamental
 * (h1) and second harmonic (h2) phasors with an exact recursive update:
 *
 *   S_k += (x_new - x_old) * exp(-j 2 pi k m / N)
 *
 * where m is the slot of the circular buffer that x_new overwrites (x_old
 * was written to the same slot exactly N samples earlier). Because the
 * twiddle is indexed by the slot rather than by "position in the window",
 * the phasor of a steady sinusoid does not rotate: its angle is referenced
 * to the instant slot 0 was written. Once per cycle the sums are recomputed
 * from the buffer (resync) so float rounding can not accumulate.
 *
 * Scaling: phasors are RMS scaled. For x[n] = A cos(2 pi n / N + phi)
 * the fundamental is (A / sqrt 2) * exp(j phi).
 *
 * A full cycle DFT rejects constant DC and all integer harmonics exactly.
 * A decaying DC offset (fault inception) is not constant inside the window,
 * so it leaks into every bin; see tests/test_phasor.c for the measured bound.
 *
 * No allocation, no globals. Work per sample: O(1), except one sample per
 * cycle that does the O(N) resync.
 */
#ifndef GT_PHASOR_H
#define GT_PHASOR_H

#include <stdint.h>

#ifndef GT_F0_HZ
#define GT_F0_HZ        50.0        /* nominal frequency */
#define GT_SPC          80          /* samples per cycle (IEC 61850-9-2LE protection) */
#define GT_FS_HZ        4000.0      /* GT_F0_HZ * GT_SPC */
#define GT_TS_NS        250000LL    /* sample period in ns */
#endif

typedef struct { float re, im; } gt_phasor_t;

typedef struct {
    /* private */
    float buf[GT_SPC]; int idx; int filled;
    float h1_re, h1_im, h2_re, h2_im; int since_resync;
    float cos_t[GT_SPC];            /* cos(2 pi m / N), filled by gt_dft_init */
    float sin_t[GT_SPC];            /* sin(2 pi m / N) */
} gt_dft_t;

void        gt_dft_init(gt_dft_t *d);
void        gt_dft_push(gt_dft_t *d, float x);      /* one sample */
int         gt_dft_ready(const gt_dft_t *d);         /* 1 after one full cycle */
gt_phasor_t gt_dft_h1(const gt_dft_t *d);            /* fundamental, RMS scaled */
gt_phasor_t gt_dft_h2(const gt_dft_t *d);            /* 2nd harmonic, RMS scaled */
float       gt_mag(gt_phasor_t p);
float       gt_arg(gt_phasor_t p);                   /* angle in radians */

#endif
