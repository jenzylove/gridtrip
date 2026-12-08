/* GridTrip: one cycle sliding DFT. See phasor.h for the method. */
#include "phasor.h"

#include <math.h>

#define GT_PI 3.14159265358979323846

void gt_dft_init(gt_dft_t *d)
{
    for (int m = 0; m < GT_SPC; m++) {
        double th = 2.0 * GT_PI * (double)m / (double)GT_SPC;
        d->buf[m] = 0.0f;
        d->cos_t[m] = (float)cos(th);
        d->sin_t[m] = (float)sin(th);
    }
    d->idx = 0;
    d->filled = 0;
    d->h1_re = d->h1_im = d->h2_re = d->h2_im = 0.0f;
    d->since_resync = 0;
}

/* Recompute both sums from the buffer in double precision. */
static void dft_resync(gt_dft_t *d)
{
    double r1 = 0.0, i1 = 0.0, r2 = 0.0, i2 = 0.0;
    for (int m = 0; m < GT_SPC; m++) {
        int m2 = (2 * m) % GT_SPC;
        double x = d->buf[m];
        r1 += x * d->cos_t[m];
        i1 -= x * d->sin_t[m];
        r2 += x * d->cos_t[m2];
        i2 -= x * d->sin_t[m2];
    }
    d->h1_re = (float)r1; d->h1_im = (float)i1;
    d->h2_re = (float)r2; d->h2_im = (float)i2;
}

void gt_dft_push(gt_dft_t *d, float x)
{
    int m = d->idx;
    float diff = x - d->buf[m];
    d->buf[m] = x;

    if (++d->since_resync >= GT_SPC) {
        dft_resync(d);
        d->since_resync = 0;
    } else {
        int m2 = (2 * m) % GT_SPC;
        d->h1_re += diff * d->cos_t[m];
        d->h1_im -= diff * d->sin_t[m];
        d->h2_re += diff * d->cos_t[m2];
        d->h2_im -= diff * d->sin_t[m2];
    }

    d->idx = (m + 1 == GT_SPC) ? 0 : m + 1;
    if (d->filled < GT_SPC)
        d->filled++;
}

int gt_dft_ready(const gt_dft_t *d)
{
    return d->filled >= GT_SPC;
}

/* sqrt(2) / N turns a raw DFT sum into an RMS phasor. */
#define GT_DFT_SCALE ((float)(1.41421356237309504880 / (double)GT_SPC))

gt_phasor_t gt_dft_h1(const gt_dft_t *d)
{
    gt_phasor_t p = { d->h1_re * GT_DFT_SCALE, d->h1_im * GT_DFT_SCALE };
    return p;
}

gt_phasor_t gt_dft_h2(const gt_dft_t *d)
{
    gt_phasor_t p = { d->h2_re * GT_DFT_SCALE, d->h2_im * GT_DFT_SCALE };
    return p;
}

float gt_mag(gt_phasor_t p)
{
    return sqrtf(p.re * p.re + p.im * p.im);
}

float gt_arg(gt_phasor_t p)
{
    return atan2f(p.im, p.re);
}
