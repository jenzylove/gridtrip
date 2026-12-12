/* Unit tests for the feeder model (src/core/grid.c). Plain C, no framework. */
#include "grid.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846
#define CYC GT_SPC                          /* samples per cycle */
#define MS(x) ((int64_t)((x) * 1e6))

static int n_pass, n_fail;

#define CHECK(cond, ...) do { \
    if (cond) { n_pass++; } \
    else { n_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static gt_grid_t *new_grid(gt_grid_cfg_t *c)
{
    gt_grid_t *g = malloc(gt_grid_size());
    if (!g) { fprintf(stderr, "out of memory\n"); exit(2); }
    gt_grid_init(g, c, 1);
    return g;
}

static gt_grid_cfg_t quiet_cfg(void)
{
    gt_grid_cfg_t c;
    gt_grid_cfg_default(&c);
    c.noise_a = 0.0;
    return c;
}

/* Steps the grid from sample index n0 up to (not including) n1. Records the last
 * cycle of phase currents into ring (CYC x 3) if given. */
typedef struct { gt_grid_t *g; int64_t n; float last[CYC][3]; int own, up; } run_t;

static void run_to(run_t *r, int64_t t_end_ns)
{
    while (r->n * GT_TS_NS <= t_end_ns) {
        float i[3];
        gt_grid_step(r->g, r->n * GT_TS_NS, i, &r->own, &r->up);
        memcpy(r->last[r->n % CYC], i, sizeof(i));
        r->n++;
    }
}

static double rms_last_cycle(const run_t *r, int ph)
{
    double s = 0.0;
    for (int k = 0; k < CYC; k++) s += (double)r->last[k][ph] * r->last[k][ph];
    return sqrt(s / CYC);
}

static double max_rms(const run_t *r)
{
    double m = 0.0;
    for (int p = 0; p < 3; p++) { double v = rms_last_cycle(r, p); if (v > m) m = v; }
    return m;
}

static double last_abs(const run_t *r)
{
    const float *i = r->last[(r->n - 1) % CYC];
    return fmax(fabs(i[0]), fmax(fabs(i[1]), fabs(i[2])));
}

static gt_fault_t fault(gt_fault_type_t t, double loc, double rf, double ang, int perm)
{
    gt_fault_t f = { t, loc, rf, ang, perm };
    return f;
}

static void test_load_current(void)
{
    gt_grid_cfg_t c = quiet_cfg();
    run_t r = { new_grid(&c), 0, {{0}}, 0, 0 };
    run_to(&r, MS(100));
    double expect = c.load_mva * 1e6 / (sqrt(3.0) * c.v_ll_kv * 1e3);
    for (int p = 0; p < 3; p++) {
        double i = rms_last_cycle(&r, p);
        CHECK(fabs(i - expect) / expect < 0.01, "load current phase %d %.2f A, expected %.2f A", p, i, expect);
    }
    double st[3];
    gt_grid_steady_rms(r.g, st);
    CHECK(fabs(st[0] - expect) / expect < 0.01, "steady_rms %.2f vs %.2f", st[0], expect);

    /* load step: new current follows S / (sqrt3 V) too */
    gt_grid_set_load(r.g, 2.0);
    run_to(&r, MS(400));
    double e2 = 2.0e6 / (sqrt(3.0) * c.v_ll_kv * 1e3);
    CHECK(fabs(rms_last_cycle(&r, 1) - e2) / e2 < 0.01, "load step %.2f vs %.2f", rms_last_cycle(&r, 1), e2);
    free(r.g);
}

static void test_noise_deterministic(void)
{
    gt_grid_cfg_t c;
    gt_grid_cfg_default(&c);
    gt_grid_t *a = new_grid(&c), *b = new_grid(&c);
    int same = 1;
    double var = 0.0, ideal_sum = 0.0;
    gt_grid_cfg_t q = quiet_cfg();
    gt_grid_t *z = new_grid(&q);
    for (int n = 0; n < 4000; n++) {
        float ia[3], ib[3], iz[3];
        gt_grid_step(a, n * GT_TS_NS, ia, NULL, NULL);
        gt_grid_step(b, n * GT_TS_NS, ib, NULL, NULL);
        gt_grid_step(z, n * GT_TS_NS, iz, NULL, NULL);
        if (memcmp(ia, ib, sizeof(ia)) != 0) same = 0;
        var += (double)(ia[0] - iz[0]) * (ia[0] - iz[0]);
        ideal_sum += 1.0;
    }
    double sigma = sqrt(var / ideal_sum);
    CHECK(same, "same seed must give identical samples");
    CHECK(fabs(sigma - c.noise_a) < 0.1 * c.noise_a, "noise sigma %.3f A, configured %.3f A", sigma, c.noise_a);
    free(a); free(b); free(z);
}

static void test_3ph_bus_fault(void)
{
    gt_grid_cfg_t c = quiet_cfg();
    run_t r = { new_grid(&c), 0, {{0}}, 0, 0 };
    run_to(&r, MS(50));
    gt_fault_t f = fault(GT_FT_3PH, 0.0, 0.0, 30.0, 1);
    gt_grid_apply_fault(r.g, MS(50), &f);
    run_to(&r, MS(400));                     /* > 10 time constants (32 ms) */
    double vph = c.v_ll_kv * 1e3 / sqrt(3.0);
    double ith = vph / hypot(c.src_r_ohm, c.src_x_ohm);
    for (int p = 0; p < 3; p++) {
        double i = rms_last_cycle(&r, p);
        CHECK(fabs(i - ith) / ith < 0.02, "3PH bus fault phase %d %.0f A, Thevenin %.0f A", p, i, ith);
    }
    free(r.g);
}

/* Line end faults: check unbalanced faults against symmetrical component formulas. */
static void test_unbalanced_faults(void)
{
    gt_grid_cfg_t c = quiet_cfg();
    c.load_mva = 0.0;                         /* the classic formulas assume no load */
    double vph = c.v_ll_kv * 1e3 / sqrt(3.0);
    double z1r = c.src_r_ohm + c.line_r_ohm, z1x = c.src_x_ohm + c.line_x_ohm;
    double z0r = c.src_r0_ohm + c.line_r0_ohm, z0x = c.src_x0_ohm + c.line_x0_ohm;
    double rf = 2.0;

    /* AG through Rf: I = 3 Vph / |2 Z1 + Z0 + 3 Rf| */
    {
        run_t r = { new_grid(&c), 0, {{0}}, 0, 0 };
        gt_fault_t f = fault(GT_FT_AG, 1.0, rf, 0.0, 1);
        gt_grid_apply_fault(r.g, MS(20), &f);
        run_to(&r, MS(500));
        double ex = 3.0 * vph / hypot(2 * z1r + z0r + 3 * rf, 2 * z1x + z0x);
        double ia = rms_last_cycle(&r, 0);
        CHECK(fabs(ia - ex) / ex < 0.02, "AG line end %.1f A, sequence formula %.1f A", ia, ex);
        CHECK(rms_last_cycle(&r, 1) < 1.0 && rms_last_cycle(&r, 2) < 1.0, "AG: healthy phases carry no current without load");
        free(r.g);
    }
    /* BC through Rf: I = sqrt3 Vph / |2 Z1 + Rf| */
    {
        run_t r = { new_grid(&c), 0, {{0}}, 0, 0 };
        gt_fault_t f = fault(GT_FT_BC, 1.0, rf, 0.0, 1);
        gt_grid_apply_fault(r.g, MS(20), &f);
        run_to(&r, MS(500));
        double ex = sqrt(3.0) * vph / hypot(2 * z1r + rf, 2 * z1x);
        double ib = rms_last_cycle(&r, 1), ic = rms_last_cycle(&r, 2);
        CHECK(fabs(ib - ex) / ex < 0.02 && fabs(ic - ex) / ex < 0.02, "BC line end %.1f / %.1f A, formula %.1f A", ib, ic, ex);
        free(r.g);
    }
    /* 3PH at mid line through Rf: I = Vph / |Zs + Zl/2 + Rf| */
    {
        run_t r = { new_grid(&c), 0, {{0}}, 0, 0 };
        gt_fault_t f = fault(GT_FT_3PH, 0.5, rf, 0.0, 1);
        gt_grid_apply_fault(r.g, MS(20), &f);
        run_to(&r, MS(500));
        double ex = vph / hypot(c.src_r_ohm + 0.5 * c.line_r_ohm + rf, c.src_x_ohm + 0.5 * c.line_x_ohm);
        double st[3];
        gt_grid_steady_rms(r.g, st);
        CHECK(fabs(rms_last_cycle(&r, 2) - ex) / ex < 0.02, "3PH mid line %.1f A, formula %.1f A", rms_last_cycle(&r, 2), ex);
        CHECK(fabs(st[2] - ex) / ex < 0.02, "steady_rms 3PH %.1f vs %.1f", st[2], ex);
        free(r.g);
    }
}

/* DC offset: bolted 3PH bus fault from no load, compared sample by sample with
 * i(t) = Im [sin(wt + th - phi) - sin(th - phi) e^{-t/tau}]. */
static double offset_case(double th_deg, double *max_err_pu)
{
    gt_grid_cfg_t c = quiet_cfg();
    c.load_mva = 0.0;
    gt_grid_t *g = new_grid(&c);
    double vph = c.v_ll_kv * 1e3 / sqrt(3.0);
    double w = 2 * PI * GT_F0_HZ;
    double R = c.src_r_ohm + GT_GRID_RF_MIN_OHM, X = c.src_x_ohm + w * GT_GRID_L_MIN_H;
    double im = sqrt(2.0) * vph / hypot(R, X), phi = atan2(X, R), tau = X / w / R;
    double th = th_deg * PI / 180.0;
    gt_fault_t f = fault(GT_FT_3PH, 0.0, 0.0, th_deg, 1);
    gt_grid_apply_fault(g, MS(10), &f);
    double mean = 0.0, err = 0.0;
    int k = 0;
    for (int n = 0; n < 40 * CYC; n++) {
        float i[3];
        int64_t t = n * GT_TS_NS;
        gt_grid_step(g, t, i, NULL, NULL);
        int64_t t0 = gt_grid_fault_inception_ns(g);
        if (t0 < 0 || t < t0) continue;
        double tt = (t - t0) * 1e-9;
        double ex = im * (sin(w * tt + th - phi) - sin(th - phi) * exp(-tt / tau));
        if (tt < 3.0 / GT_F0_HZ) {
            double e = fabs(i[0] - ex) / im;
            if (e > err) err = e;
        }
        if (k < CYC) { mean += i[0]; k++; }
    }
    *max_err_pu = err;
    free(g);
    return mean / CYC / im;   /* first cycle average, per unit of the symmetrical peak */
}

static void test_dc_offset(void)
{
    gt_grid_cfg_t c;
    gt_grid_cfg_default(&c);
    double err;
    double m0 = offset_case(0.0, &err);
    CHECK(err < 0.01, "0 deg inception: waveform deviates %.4f pu from the analytic solution", err);
    /* fully offset: the first cycle mean is a large fraction of the peak */
    CHECK(fabs(m0) > 0.7, "0 deg inception: first cycle mean %.3f pu, expected a large DC offset", m0);

    double phi_deg = atan2(c.src_x_ohm, c.src_r_ohm) * 180.0 / PI;
    double m1 = offset_case(phi_deg, &err);
    CHECK(err < 0.01, "%.1f deg inception: deviation %.4f pu", phi_deg, err);
    CHECK(fabs(m1) < 0.03, "inception at the impedance angle %.1f deg: first cycle mean %.3f pu, expected ~0", phi_deg, m1);
}

static void test_breaker_open(void)
{
    gt_grid_cfg_t c = quiet_cfg();
    run_t r = { new_grid(&c), 0, {{0}}, 0, 0 };
    gt_fault_t f = fault(GT_FT_3PH, 0.5, 0.0, 0.0, 1);
    gt_grid_apply_fault(r.g, MS(20), &f);
    run_to(&r, MS(100));
    int64_t tc = MS(100);
    gt_grid_cmd(r.g, tc, 1, 0, 0);
    run_to(&r, tc + (int64_t)c.brk_open_ns - MS(1));
    CHECK(r.own == 1, "breaker reports closed before its open time");
    CHECK(max_rms(&r) > 1000.0, "fault current flows until the contacts part (%.0f A)", max_rms(&r));
    run_to(&r, tc + (int64_t)c.brk_open_ns);
    CHECK(r.own == 0, "aux contact reports open at the open time");
    run_to(&r, tc + (int64_t)c.brk_open_ns + MS(10.5));    /* every pole passes a zero within half a cycle */
    CHECK(last_abs(&r) < 1.0, "current after interruption %.3f A", last_abs(&r));
    CHECK(gt_grid_fault_active(r.g), "permanent fault stays on the dead line");
    free(r.g);
}

/* Open, wait, reclose; returns RMS one second after reclose. */
static double reclose_case(int permanent, int *fault_active_after)
{
    gt_grid_cfg_t c = quiet_cfg();
    run_t r = { new_grid(&c), 0, {{0}}, 0, 0 };
    gt_fault_t f = fault(GT_FT_AG, 0.5, 0.5, 45.0, permanent);
    gt_grid_apply_fault(r.g, MS(20), &f);
    run_to(&r, MS(80));
    CHECK(max_rms(&r) > 1000.0, "AG fault current %.0f A", max_rms(&r));
    gt_grid_cmd(r.g, MS(80), 1, 0, 0);
    run_to(&r, MS(200));
    CHECK(last_abs(&r) < 1.0, "dead after open (%.3f A)", last_abs(&r));
    if (!permanent) CHECK(!gt_grid_fault_active(r.g), "temporary fault gone once the line is dead");
    gt_grid_cmd(r.g, MS(500), 0, 1, 0);
    run_to(&r, MS(500) + (int64_t)c.brk_close_ns - MS(1));
    CHECK(r.own == 0 && last_abs(&r) < 1.0, "still open before the close time");
    run_to(&r, MS(1600));
    CHECK(r.own == 1, "closed after the close time");
    *fault_active_after = gt_grid_fault_active(r.g);
    double m = max_rms(&r);
    free(r.g);
    return m;
}

static void test_temporary_and_permanent(void)
{
    gt_grid_cfg_t c;
    gt_grid_cfg_default(&c);
    double iload = c.load_mva * 1e6 / (sqrt(3.0) * c.v_ll_kv * 1e3);
    int fa;
    double it = reclose_case(0, &fa);
    CHECK(!fa, "temporary fault does not return on reclose");
    CHECK(fabs(it - iload) / iload < 0.02, "after reclose current %.1f A, load %.1f A", it, iload);
    double ip = reclose_case(1, &fa);
    CHECK(fa, "permanent fault still there after reclose");
    CHECK(ip > 5.0 * iload, "reclose onto permanent fault: %.0f A", ip);
}

static void test_jam_and_upstream(void)
{
    gt_grid_cfg_t c = quiet_cfg();
    run_t r = { new_grid(&c), 0, {{0}}, 0, 0 };
    gt_fault_t f = fault(GT_FT_3PH, 0.3, 0.0, 0.0, 0);
    gt_grid_apply_fault(r.g, MS(20), &f);
    gt_grid_jam_breaker(r.g, 1);
    run_to(&r, MS(60));
    gt_grid_cmd(r.g, MS(60), 1, 0, 0);
    run_to(&r, MS(300));
    CHECK(r.own == 1 && max_rms(&r) > 2000.0, "jammed breaker keeps carrying fault current (%.0f A)", max_rms(&r));
    gt_grid_cmd(r.g, MS(300), 0, 0, 1);
    run_to(&r, MS(300) + (int64_t)c.brk_open_ns - MS(1));
    CHECK(r.up == 1 && max_rms(&r) > 2000.0, "upstream still closed before its open time");
    run_to(&r, MS(300) + (int64_t)c.brk_open_ns + MS(11));
    CHECK(r.up == 0, "upstream reports open");
    CHECK(last_abs(&r) < 1.0, "upstream open de-energises the feeder (%.3f A)", last_abs(&r));
    CHECK(!gt_grid_fault_active(r.g), "temporary fault cleared by upstream de-energisation");
    CHECK(!gt_grid_line_energised(r.g), "line reported dead");
    free(r.g);
}

/* Inrush: second harmonic share of the injected train matches the request. */
static void test_inrush(void)
{
    gt_grid_cfg_t c = quiet_cfg();
    c.load_mva = 0.0;
    const double shares[3] = { 0.15, 0.30, 0.60 };
    for (int s = 0; s < 3; s++) {
        gt_grid_t *g = new_grid(&c);
        gt_grid_energise_transformer(g, 0, 1000.0, 100.0, shares[s]);   /* tau long: no decay within the window */
        double r1 = 0, i1 = 0, r2 = 0, i2 = 0, dc = 0, pk = 0;
        for (int n = 0; n < CYC; n++) {
            float i[3];
            gt_grid_step(g, n * GT_TS_NS, i, NULL, NULL);
            double a = 2 * PI * n / CYC;
            r1 += i[0] * cos(a); i1 += i[0] * sin(a);
            r2 += i[0] * cos(2 * a); i2 += i[0] * sin(2 * a);
            dc += i[0];
            if (i[0] > pk) pk = i[0];
        }
        double ratio = hypot(r2, i2) / hypot(r1, i1);
        CHECK(fabs(ratio - shares[s]) < 0.01, "inrush h2 share %.3f, requested %.3f", ratio, shares[s]);
        CHECK(dc > 0 && pk > 990.0, "phase A inrush is unipolar positive with the requested peak (%.1f A)", pk);
        free(g);
    }
    /* decays and stops when the line is de-energised */
    gt_grid_t *g = new_grid(&c);
    gt_grid_energise_transformer(g, 0, 1000.0, 0.1, 0.3);
    float i[3]; int own;
    double pk_late = 0;
    for (int n = 0; n < 4000; n++) {
        gt_grid_step(g, n * GT_TS_NS, i, &own, NULL);
        if (n >= 3920 && fabs(i[0]) > pk_late) pk_late = fabs(i[0]);
    }
    CHECK(pk_late < 1000.0 * exp(-0.9 / 0.1) * 1.05 && pk_late > 1000.0 * exp(-1.0 / 0.1) * 0.95,
          "inrush peak after 1 s %.3f A follows exp(-t/tau)", pk_late);
    free(g);
}

/* Bus voltage (relay VT) and operator close of the upstream breaker (runtime extensions). */
static double vrms_cycle(gt_grid_t *g, int64_t *n, int ph)
{
    double s = 0.0;
    for (int k = 0; k < CYC; k++, (*n)++) {
        float i[3], v[3];
        gt_grid_step(g, *n * GT_TS_NS, i, NULL, NULL);
        gt_grid_bus_voltage(g, v);
        s += (double)v[ph] * v[ph];
    }
    return sqrt(s / CYC);
}

static void test_bus_voltage_and_upstream_close(void)
{
    gt_grid_cfg_t c = quiet_cfg();
    double vph = c.v_ll_kv * 1e3 / sqrt(3.0);
    gt_grid_t *g = new_grid(&c);
    int64_t n = 0;
    for (int p = 0; p < 3; p++) {
        double v = vrms_cycle(g, &n, p);
        CHECK(v > 0.97 * vph && v < 1.001 * vph, "bus voltage phase %d at load %.0f V, Vph %.0f V", p, v, vph);
    }
    gt_fault_t f = fault(GT_FT_3PH, 0.0, 0.0, 90.0, 1);
    gt_grid_apply_fault(g, n * GT_TS_NS, &f);
    vrms_cycle(g, &n, 0); vrms_cycle(g, &n, 0); vrms_cycle(g, &n, 0);
    double vf = vrms_cycle(g, &n, 0);
    CHECK(vf < 0.02 * vph, "bolted fault at the bus collapses the bus voltage (%.1f V)", vf);
    free(g);

    /* AG fault at the line end: phase A depressed, B and C stay near nominal */
    g = new_grid(&c); n = 0;
    f = fault(GT_FT_AG, 1.0, 0.0, 0.0, 1);
    gt_grid_apply_fault(g, 0, &f);
    for (int k = 0; k < 6; k++) vrms_cycle(g, &n, 0);
    double va = vrms_cycle(g, &n, 0), vb = vrms_cycle(g, &n, 1);
    CHECK(va < 0.99 * vph && vb > 0.9 * vph, "AG fault: Va %.0f V depressed, Vb %.0f V healthy", va, vb);
    free(g);

    /* upstream open: dead bus; operator close restores supply after the close time */
    g = new_grid(&c); n = 0;
    run_t r = { g, 0, {{0}}, 0, 0 };
    gt_grid_cmd(g, 0, 0, 0, 1);
    run_to(&r, MS(100));
    CHECK(r.up == 0 && last_abs(&r) < 1.0, "upstream open, feeder dead (%.3f A)", last_abs(&r));
    float i[3], v[3];
    gt_grid_bus_voltage(g, v);
    CHECK(fabs(v[0]) < 0.01 * vph && fabs(v[1]) < 0.01 * vph, "dead bus voltage %.1f %.1f V", v[0], v[1]);
    gt_grid_close_upstream(g, MS(100));
    run_to(&r, MS(100) + (int64_t)c.brk_close_ns - MS(1));
    CHECK(r.up == 0 && last_abs(&r) < 1.0, "upstream still open before its close time");
    run_to(&r, MS(100) + (int64_t)c.brk_close_ns + MS(200));
    double iload = c.load_mva * 1e6 / (sqrt(3.0) * c.v_ll_kv * 1e3);
    CHECK(r.up == 1 && fabs(max_rms(&r) - iload) / iload < 0.02, "upstream closed, load current back (%.1f A)", max_rms(&r));
    (void)i;
    free(g);
}

/* ---------------- sectionalised feeder (Q2 part way along the line) ---------------- */

typedef struct { gt_grid_t *g; int64_t n; float l1[CYC][3], l2[CYC][3]; int q1, up, q2; } srun_t;

static void srun_to(srun_t *r, int64_t t_end_ns)
{
    while (r->n * GT_TS_NS <= t_end_ns) {
        float i[3], i2[3];
        gt_grid_step(r->g, r->n * GT_TS_NS, i, &r->q1, &r->up);
        gt_grid_q2_sample(r->g, i2, &r->q2);
        memcpy(r->l1[r->n % CYC], i, sizeof(i));
        memcpy(r->l2[r->n % CYC], i2, sizeof(i2));
        r->n++;
    }
}

static double srms(float l[CYC][3], int ph)
{
    double s = 0.0;
    for (int k = 0; k < CYC; k++) s += (double)l[k][ph] * l[k][ph];
    return sqrt(s / CYC);
}

static double smax(float l[CYC][3])
{
    return fmax(srms(l, 0), fmax(srms(l, 1), srms(l, 2)));
}

static gt_grid_cfg_t sect_cfg(double tap_mva, double far_mva)
{
    gt_grid_cfg_t c;
    gt_grid_cfg_sectionalised(&c);
    c.noise_a = 0.0;
    c.tap_load_mva = tap_mva;
    c.load_mva = far_mva;
    return c;
}

static srun_t new_srun(gt_grid_cfg_t *c)
{
    srun_t r;
    memset(&r, 0, sizeof r);
    r.g = new_grid(c);
    return r;
}

static void test_sect_single_unchanged(void)
{
    gt_grid_cfg_t c = quiet_cfg();
    gt_grid_t *g = new_grid(&c);
    float i2[3] = { 1, 1, 1 };
    int q2 = 1;
    float i[3];
    gt_grid_step(g, 0, i, NULL, NULL);
    gt_grid_q2_sample(g, i2, &q2);
    CHECK(!gt_grid_has_q2(g), "default config has no Q2");
    CHECK(q2 == 0 && i2[0] == 0.0f && i2[1] == 0.0f && i2[2] == 0.0f, "no Q2: CT2 reads zero, Q2 reported open");
    free(g);
}

/* Load flow: CT1 carries both loads, CT2 only the far load (each Z = V^2/S). */
static void test_sect_load(void)
{
    gt_grid_cfg_t c = sect_cfg(2.5, 2.5);
    srun_t r = new_srun(&c);
    srun_to(&r, MS(100));
    double inom = 2.5e6 / (sqrt(3.0) * c.v_ll_kv * 1e3);
    double st1[3], st2[3], stt[3];
    gt_grid_steady_rms(r.g, st1);
    gt_grid_steady_rms_q2(r.g, st2);
    gt_grid_steady_rms_tap(r.g, stt);
    for (int p = 0; p < 3; p++) {
        double i1 = srms(r.l1, p), i2 = srms(r.l2, p);
        /* 10 km of line at 5 MVA drops about 12 % at the far end: below nominal, not by more than 15 % */
        CHECK(i2 < inom && i2 > 0.85 * inom, "CT2 load current %.1f A, nominal %.1f A less the line drop", i2, inom);
        CHECK(fabs(i1 - (st2[p] + stt[p])) / i1 < 0.01, "CT1 %.1f A = tap %.1f A + far %.1f A (same power factor)", i1, stt[p], st2[p]);
        CHECK(fabs(i1 - st1[p]) / st1[p] < 0.01 && fabs(i2 - st2[p]) / st2[p] < 0.01, "waveform RMS matches the steady state");
    }
    free(r.g);
}

/* Faults on each side of Q2 (no load, so the classic formulas hold). */
static void test_sect_fault_sides(void)
{
    gt_grid_cfg_t c = sect_cfg(0.0, 0.0);
    double vph = c.v_ll_kv * 1e3 / sqrt(3.0);
    static const double locs[4] = { 0.25, 0.5, 0.75, 1.0 };
    for (int l = 0; l < 4; l++) {
        double x = locs[l];
        /* 3PH: I = Vph / |Zs + x Zline| */
        srun_t r = new_srun(&c);
        gt_fault_t f = fault(GT_FT_3PH, x, 0.0, 0.0, 1);
        gt_grid_apply_fault(r.g, MS(20), &f);
        srun_to(&r, MS(500));
        double ex = vph / hypot(c.src_r_ohm + x * c.line_r_ohm, c.src_x_ohm + x * c.line_x_ohm);
        double st2[3];
        gt_grid_steady_rms_q2(r.g, st2);
        for (int p = 0; p < 3; p++) {
            CHECK(fabs(srms(r.l1, p) - ex) / ex < 0.02, "3PH at %.2f: CT1 %.0f A, formula %.0f A", x, srms(r.l1, p), ex);
            if (x >= c.sect_location)
                CHECK(fabs(srms(r.l2, p) - ex) / ex < 0.02, "3PH beyond Q2 at %.2f: CT2 %.0f A, formula %.0f A", x, srms(r.l2, p), ex);
            else
                CHECK(srms(r.l2, p) < 1.0 && st2[p] < 1.0, "3PH before Q2 at %.2f: CT2 sees %.2f A (radial, no source beyond Q2)", x, srms(r.l2, p));
        }
        free(r.g);
        /* AG: I = 3 Vph / |2 Z1 + Z0| */
        r = new_srun(&c);
        f = fault(GT_FT_AG, x, 0.0, 90.0, 1);
        gt_grid_apply_fault(r.g, MS(20), &f);
        srun_to(&r, MS(500));
        double z1r = c.src_r_ohm + x * c.line_r_ohm, z1x = c.src_x_ohm + x * c.line_x_ohm;
        double z0r = c.src_r0_ohm + x * c.line_r0_ohm, z0x = c.src_x0_ohm + x * c.line_x0_ohm;
        ex = 3.0 * vph / hypot(2 * z1r + z0r, 2 * z1x + z0x);
        CHECK(fabs(srms(r.l1, 0) - ex) / ex < 0.02, "AG at %.2f: CT1 %.0f A, formula %.0f A", x, srms(r.l1, 0), ex);
        if (x >= c.sect_location)
            CHECK(fabs(srms(r.l2, 0) - ex) / ex < 0.02, "AG beyond Q2 at %.2f: CT2 %.0f A, formula %.0f A", x, srms(r.l2, 0), ex);
        else
            CHECK(smax(r.l2) < 1.0, "AG before Q2 at %.2f: CT2 sees %.2f A", x, smax(r.l2));
        free(r.g);
    }
}

/* With load: a fault before Q2 starves the far load, CT2 falls below its load
 * current; a fault beyond Q2 drives the same fault current through both CTs
 * (CT1 also carries the tap load). */
static void test_sect_fault_with_load(void)
{
    gt_grid_cfg_t c = sect_cfg(2.5, 2.5);
    srun_t r = new_srun(&c);
    srun_to(&r, MS(100));
    double i2_load = smax(r.l2);
    gt_fault_t f = fault(GT_FT_3PH, 0.3, 0.0, 0.0, 1);
    gt_grid_apply_fault(r.g, MS(100), &f);
    srun_to(&r, MS(500));
    CHECK(smax(r.l2) < 0.6 * i2_load, "3PH before Q2: CT2 %.1f A, below its load current %.1f A", smax(r.l2), i2_load);
    CHECK(smax(r.l1) > 3000.0, "3PH before Q2: CT1 carries the fault current (%.0f A)", smax(r.l1));
    free(r.g);

    r = new_srun(&c);
    f = fault(GT_FT_3PH, 0.75, 0.0, 0.0, 1);
    gt_grid_apply_fault(r.g, MS(100), &f);
    srun_to(&r, MS(500));
    CHECK(smax(r.l2) > 1500.0 && smax(r.l1) > smax(r.l2), "3PH beyond Q2: CT1 %.0f A >= CT2 %.0f A", smax(r.l1), smax(r.l2));
    CHECK(smax(r.l1) - smax(r.l2) < 200.0, "difference CT1 - CT2 %.0f A is the tap load only", smax(r.l1) - smax(r.l2));
    free(r.g);
}

/* Q2 opens on a fault beyond it: CT2 goes dead, CT1 is left carrying exactly
 * the tap load, which keeps its supply. A temporary fault beyond Q2 dies with
 * the section; a permanent one stays on the dead section. */
static void test_sect_q2_interrupts(void)
{
    for (int perm = 0; perm < 2; perm++) {
        gt_grid_cfg_t c = sect_cfg(2.5, 2.5);
        srun_t r = new_srun(&c);
        srun_to(&r, MS(100));
        double tap0[3];
        gt_grid_steady_rms_tap(r.g, tap0);
        gt_fault_t f = fault(GT_FT_BC, 0.8, 0.0, 30.0, perm);
        gt_grid_apply_fault(r.g, MS(100), &f);
        srun_to(&r, MS(200));
        CHECK(r.q2 == 1 && smax(r.l2) > 1000.0, "fault beyond Q2 flows through CT2 (%.0f A)", smax(r.l2));
        gt_grid_cmd_q2(r.g, MS(200), 1, 0);
        srun_to(&r, MS(239));
        CHECK(r.q2 == 1, "Q2 reports closed before its open time");
        srun_to(&r, MS(241));
        CHECK(r.q2 == 0, "Q2 aux contact reports open at the open time");
        srun_to(&r, MS(600));
        CHECK(smax(r.l2) < 1.0, "Q2 open: CT2 %.3f A", smax(r.l2));
        CHECK(r.q1 == 1 && r.up == 1, "Q1 and the upstream breaker stay closed");
        double st1[3], tap[3];
        gt_grid_steady_rms(r.g, st1);
        gt_grid_steady_rms_tap(r.g, tap);
        for (int p = 0; p < 3; p++) {
            CHECK(fabs(srms(r.l1, p) - tap[p]) / tap[p] < 0.01, "after Q2 opens CT1 %.1f A equals the tap load %.1f A", srms(r.l1, p), tap[p]);
            /* the far load is gone from the first section, so the voltage at M recovers a little */
            CHECK(tap[p] >= tap0[p] && tap[p] < 1.10 * tap0[p], "tap load keeps its supply: %.1f A before, %.1f A after", tap0[p], tap[p]);
        }
        CHECK(gt_grid_fault_active(r.g) == perm, "%s fault %s once Q2 isolates it", perm ? "permanent" : "temporary", perm ? "stays" : "is gone");
        /* reclose Q2 */
        gt_grid_cmd_q2(r.g, MS(600), 0, 1);
        srun_to(&r, MS(1000));
        if (perm) CHECK(smax(r.l2) > 1000.0, "Q2 closed onto the permanent fault: %.0f A", smax(r.l2));
        else CHECK(smax(r.l2) > 100.0 && smax(r.l2) < 140.0, "Q2 reclosed, far load back (%.1f A)", smax(r.l2));
        free(r.g);
    }
}

/* A jammed Q2 keeps feeding the fault until Q1 (the backup) opens. */
static void test_sect_q2_jammed(void)
{
    gt_grid_cfg_t c = sect_cfg(2.5, 2.5);
    srun_t r = new_srun(&c);
    gt_grid_jam_q2(r.g, 1);
    gt_fault_t f = fault(GT_FT_3PH, 0.75, 0.0, 0.0, 1);
    gt_grid_apply_fault(r.g, MS(100), &f);
    srun_to(&r, MS(150));
    gt_grid_cmd_q2(r.g, MS(150), 1, 0);
    srun_to(&r, MS(400));
    CHECK(gt_grid_q2_jammed(r.g) && r.q2 == 1 && smax(r.l2) > 1500.0, "jammed Q2 keeps carrying the fault (%.0f A)", smax(r.l2));
    gt_grid_cmd(r.g, MS(400), 1, 0, 0);
    srun_to(&r, MS(700));
    CHECK(r.q1 == 0 && smax(r.l1) < 1.0 && smax(r.l2) < 1.0, "Q1 backup clears everything: CT1 %.3f A, CT2 %.3f A", smax(r.l1), smax(r.l2));
    free(r.g);
}

/* DC offset through CT2: bolted 3PH just beyond Q2, no load, against
 * i(t) = Im [sin(wt + th - phi) - sin(th - phi) e^{-t/tau}]. */
static void test_sect_dc_offset(void)
{
    gt_grid_cfg_t c = sect_cfg(0.0, 0.0);
    gt_grid_t *g = new_grid(&c);
    double vph = c.v_ll_kv * 1e3 / sqrt(3.0), w = 2 * PI * GT_F0_HZ;
    double x = c.sect_location;
    double R = c.src_r_ohm + x * c.line_r_ohm + GT_GRID_RF_MIN_OHM;
    double X = c.src_x_ohm + x * c.line_x_ohm + w * 3 * GT_GRID_L_MIN_H;   /* b0, Q2 branch lead inductances */
    double im = sqrt(2.0) * vph / hypot(R, X), phi = atan2(X, R), tau = X / w / R;
    gt_fault_t f = fault(GT_FT_3PH, x, 0.0, 0.0, 1);
    gt_grid_apply_fault(g, MS(10), &f);
    double err = 0.0;
    for (int n = 0; n < 40 * CYC; n++) {
        float i[3], i2[3];
        int64_t t = n * GT_TS_NS;
        gt_grid_step(g, t, i, NULL, NULL);
        gt_grid_q2_sample(g, i2, NULL);
        int64_t t0 = gt_grid_fault_inception_ns(g);
        if (t0 < 0 || t < t0) continue;
        double tt = (t - t0) * 1e-9;
        double ex = im * (sin(w * tt) * cos(phi) - cos(w * tt) * sin(phi) + sin(phi) * exp(-tt / tau));
        if (tt < 3.0 / GT_F0_HZ) { double e = fabs(i2[0] - ex) / im; if (e > err) err = e; }
    }
    CHECK(err < 0.01, "CT2 DC offset waveform deviates %.4f pu from the analytic solution", err);
    free(g);
}

int main(void)
{
    test_load_current();
    test_noise_deterministic();
    test_3ph_bus_fault();
    test_unbalanced_faults();
    test_dc_offset();
    test_breaker_open();
    test_temporary_and_permanent();
    test_jam_and_upstream();
    test_inrush();
    test_bus_voltage_and_upstream_close();
    test_sect_single_unchanged();
    test_sect_load();
    test_sect_fault_sides();
    test_sect_fault_with_load();
    test_sect_q2_interrupts();
    test_sect_q2_jammed();
    test_sect_dc_offset();
    printf("test_grid: %d passed, %d failed\n", n_pass, n_fail);
    return n_fail ? 1 : 0;
}
