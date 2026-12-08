/* Unit tests: one cycle sliding DFT (src/core/phasor.c). */
#include "phasor.h"

#include <math.h>
#include <stdio.h>

static int g_run, g_fail;

#define CHECK(cond, ...) do {                                        \
        g_run++;                                                     \
        if (!(cond)) {                                               \
            g_fail++;                                                \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);              \
            printf(__VA_ARGS__);                                     \
            printf("\n");                                            \
        }                                                            \
    } while (0)

#define PI 3.14159265358979323846
#define N  GT_SPC

static double rel_err(double got, double want) { return fabs(got - want) / fabs(want); }

/* angle difference wrapped to [-pi, pi] */
static double ang_diff(double a, double b)
{
    double d = fmod(a - b, 2.0 * PI);
    if (d > PI) d -= 2.0 * PI;
    if (d < -PI) d += 2.0 * PI;
    return d;
}

static void test_ready(void)
{
    gt_dft_t d;
    gt_dft_init(&d);
    for (int n = 0; n < N - 1; n++)
        gt_dft_push(&d, 1.0f);
    CHECK(!gt_dft_ready(&d), "ready before one full cycle");
    gt_dft_push(&d, 1.0f);
    CHECK(gt_dft_ready(&d), "not ready after one full cycle");
}

/* x = A cos(2 pi n / N + phi): fundamental must be A/sqrt2 at angle phi, every sample. */
static void test_pure_sine(void)
{
    const double amps[] = { 1.0, 230.0, 12000.0 };
    const double phis[] = { 0.0, 0.7, -2.1, 3.0 };
    double worst_mag = 0.0, worst_ang = 0.0;
    for (int ia = 0; ia < 3; ia++) {
        for (int ip = 0; ip < 4; ip++) {
            gt_dft_t d;
            gt_dft_init(&d);
            double A = amps[ia], phi = phis[ip];
            for (int n = 0; n < 50 * N; n++) {
                gt_dft_push(&d, (float)(A * cos(2.0 * PI * n / N + phi)));
                if (!gt_dft_ready(&d))
                    continue;
                gt_phasor_t p = gt_dft_h1(&d);
                double e = rel_err(gt_mag(p), A / sqrt(2.0));
                double a = fabs(ang_diff(gt_arg(p), phi));
                if (e > worst_mag) worst_mag = e;
                if (a > worst_ang) worst_ang = a;
                double h2 = gt_mag(gt_dft_h2(&d));
                if (h2 > 1e-4 * A) {
                    CHECK(0, "pure sine leaks into h2: %g of %g", h2, A);
                    break;
                }
            }
        }
    }
    printf("  pure sine: worst magnitude error %.5f %%, worst angle error %.5f deg\n",
           100.0 * worst_mag, worst_ang * 180.0 / PI);
    CHECK(worst_mag < 0.001, "pure sine magnitude error %.5f %% >= 0.1 %%", 100.0 * worst_mag);
    CHECK(worst_ang < 0.1 * PI / 180.0, "pure sine angle error %.4f deg", worst_ang * 180.0 / PI);
}

/* Constant DC and 3rd harmonic are rejected; 2nd harmonic is measured. */
static void test_harmonics(void)
{
    gt_dft_t d;
    gt_dft_init(&d);
    const double A1 = 1000.0, A2 = 250.0, A3 = 300.0, DC = 400.0, phi2 = 1.1;
    for (int n = 0; n < 20 * N; n++) {
        double th = 2.0 * PI * n / N;
        gt_dft_push(&d, (float)(DC + A1 * cos(th + 0.3) + A2 * cos(2.0 * th + phi2) + A3 * cos(3.0 * th)));
    }
    gt_phasor_t h1 = gt_dft_h1(&d), h2 = gt_dft_h2(&d);
    double e1 = rel_err(gt_mag(h1), A1 / sqrt(2.0));
    double e2 = rel_err(gt_mag(h2), A2 / sqrt(2.0));
    printf("  harmonics: h1 error %.5f %%, h2 error %.5f %%, h2 angle %.4f rad (want %.4f)\n",
           100.0 * e1, 100.0 * e2, gt_arg(h2), phi2);
    CHECK(e1 < 0.001, "h1 with DC, h2, h3 present: error %.5f %%", 100.0 * e1);
    CHECK(e2 < 0.001, "h2 error %.5f %%", 100.0 * e2);
    CHECK(fabs(ang_diff(gt_arg(h2), phi2)) < 0.002, "h2 angle %.4f want %.4f", gt_arg(h2), phi2);

    /* 25 % second harmonic gives ratio 0.25 */
    gt_dft_init(&d);
    for (int n = 0; n < 3 * N; n++) {
        double th = 2.0 * PI * n / N;
        gt_dft_push(&d, (float)(800.0 * sin(th) + 200.0 * sin(2.0 * th + 0.4)));
    }
    double ratio = gt_mag(gt_dft_h2(&d)) / gt_mag(gt_dft_h1(&d));
    CHECK(fabs(ratio - 0.25) < 0.25 * 0.001, "h2/h1 ratio %.6f want 0.25", ratio);
}

/*
 * Fully offset fault current: i = A (cos(th + phi) - cos(phi) e^(-t/tau)).
 * A one cycle DFT can not reject a DC that decays inside its window, so the
 * fundamental is in error while the offset lasts. Measure the error over the
 * first cycles and check it is bounded and shrinks with the offset.
 */
static void test_decaying_dc(void)
{
    const double A = 10000.0;
    const double taus[] = { 0.010, 0.030, 0.060 };   /* X/R about 3, 9.4, 19 at 50 Hz */
    for (int it = 0; it < 3; it++) {
        double tau = taus[it];
        double worst_c1 = 0.0, worst_after5tau = 0.0;
        gt_dft_t d;
        gt_dft_init(&d);
        int n_end = (int)(8.0 * tau * GT_FS_HZ) + 2 * N;
        for (int n = 0; n < n_end; n++) {
            double t = n / GT_FS_HZ;
            double th = 2.0 * PI * n / N;
            double x = A * (cos(th) - exp(-t / tau));          /* phi = 0: maximum offset */
            gt_dft_push(&d, (float)x);
            if (!gt_dft_ready(&d))
                continue;
            double e = rel_err(gt_mag(gt_dft_h1(&d)), A / sqrt(2.0));
            /* window ends inside the first three cycles after the window fills */
            if (n < 4 * N && e > worst_c1) worst_c1 = e;
            /* window starts more than 5 tau after inception */
            if (n - N + 1 > (int)(5.0 * tau * GT_FS_HZ) && e > worst_after5tau) worst_after5tau = e;
        }
        /*
         * Analytic bound: the DFT is linear, so the error is the bin 1 response
         * to the exponential alone. That response is largest for the window
         * that starts at inception: |sum r^n e^(-j 2 pi n / N)| over one cycle
         * with r = e^(-Ts/tau), i.e. |1 - r^N| / |1 - r e^(-j 2 pi / N)|.
         * Relative to A/sqrt2 the error is at most 2/N times that.
         */
        double r = exp(-1.0 / (GT_FS_HZ * tau));
        double cr = 1.0 - r * cos(2.0 * PI / N), ci = r * sin(2.0 * PI / N);
        double bound = 2.0 / N * (1.0 - pow(r, N)) / sqrt(cr * cr + ci * ci);
        printf("  decaying DC tau %2.0f ms: worst |I1| error %.2f %% in cycles 1..3 (bound %.2f %%), %.3f %% after 5 tau\n",
               tau * 1e3, 100.0 * worst_c1, 100.0 * bound, 100.0 * worst_after5tau);
        CHECK(worst_c1 <= bound, "tau %.0f ms: first cycles error %.2f %% exceeds bound %.2f %%",
              tau * 1e3, 100.0 * worst_c1, 100.0 * bound);
        CHECK(worst_after5tau < 0.01, "tau %.0f ms: error after 5 tau %.3f %%", tau * 1e3, 100.0 * worst_after5tau);
    }
}

/* After a huge signal, a small one must be exact: resync stops float residue. */
static void test_resync_no_drift(void)
{
    gt_dft_t d;
    gt_dft_init(&d);
    int n = 0;
    for (; n < 2000 * N; n++)
        gt_dft_push(&d, (float)(30000.0 * cos(2.0 * PI * n / N + 0.2) + 1234.5 * sin(0.0013 * n)));
    for (int k = 0; k < 2 * N; k++, n++)
        gt_dft_push(&d, (float)(1.0 * cos(2.0 * PI * n / N)));
    double e = rel_err(gt_mag(gt_dft_h1(&d)), 1.0 / sqrt(2.0));
    printf("  resync: 1 A signal after 2000 cycles at 30 kA, error %.5f %%\n", 100.0 * e);
    CHECK(e < 0.001, "drift after large signal: error %.5f %%", 100.0 * e);

    /* long run: one million samples, magnitude still exact */
    gt_dft_init(&d);
    for (n = 0; n < 1000000; n++)
        gt_dft_push(&d, (float)(500.0 * cos(2.0 * PI * (n % N) / N + 1.0)));
    e = rel_err(gt_mag(gt_dft_h1(&d)), 500.0 / sqrt(2.0));
    CHECK(e < 0.001, "long run error %.5f %%", 100.0 * e);
}

int main(void)
{
    printf("test_phasor\n");
    test_ready();
    test_pure_sine();
    test_harmonics();
    test_decaying_dc();
    test_resync_no_drift();
    printf("test_phasor: %d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
