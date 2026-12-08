/*
 * Unit tests: protection elements (src/core/relay.c).
 *
 * A small bench drives the relay with synthetic phase currents and a
 * breaker with mechanical delays: the relay's trip command opens it after
 * open_delay, its close command closes it after close_delay. When the
 * breaker is open no current flows, and a temporary fault disappears.
 * Expected values come from the IEC formula and the settings, never from
 * the relay's own output.
 */
#include "relay.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

#define PI       3.14159265358979323846
#define MS       1000000LL
#define SEC      1000000000LL
#define TS       GT_TS_NS
#define CYCLE_NS (GT_TS_NS * GT_SPC)
#define LOG_CAP  2048
/* with the inrush block on, 50 waits for one clean DFT window (relay.h) */
#define T50_MAX_MS ((double)(GT_SPC + GT_DIST_MARGIN + 1) * GT_TS_NS / 1e6)

/* ------------------------------------------------------------------ bench */

typedef enum { W_SINE, W_INRUSH } wave_t;

typedef struct {
    gt_relay_t *r;
    int64_t t;

    double load_a;          /* RMS with no fault */
    double fault_a;         /* RMS while the fault is on */
    int    fault_on, permanent;
    int64_t fault_t;        /* inception time */
    double h2_frac;         /* added second harmonic, fraction of the fundamental */
    double angle;           /* phase A angle at t = 0, radians */
    double dc_tau;          /* > 0: fully offset fault current with this time constant */
    wave_t wave;
    double inrush_peak, inrush_tau;

    int    brk, upstream_open;
    int    jam;             /* breaker ignores open commands */
    int    lying_aux;       /* breaker reports open but keeps conducting */
    int    reported_open;
    int64_t open_delay, close_delay, open_at, close_at;

    gt_status_t st;
    gt_event_t log[LOG_CAP];
    int    nlog;
} bench_t;

static bench_t *bench_new(const gt_settings_t *s)
{
    bench_t *b = calloc(1, sizeof *b);
    b->r = malloc(gt_relay_size());
    gt_relay_init(b->r, s);
    b->load_a = 200.0;
    b->brk = 1;
    b->open_delay = 40 * MS;
    b->close_delay = 60 * MS;
    b->open_at = b->close_at = -1;
    return b;
}

static void bench_free(bench_t *b)
{
    free(b->r);
    free(b);
}

static void fault_start(bench_t *b, double amps, int permanent)
{
    b->fault_a = amps;
    b->fault_on = 1;
    b->permanent = permanent;
    b->fault_t = b->t;
}

static double phase_current(const bench_t *b, int p)
{
    int conducting = (b->brk || b->lying_aux) && !b->upstream_open;
    if (!conducting)
        return 0.0;
    double ts = (double)b->t * 1e-9;
    double th = 2.0 * PI * GT_F0_HZ * ts + b->angle - p * 2.0 * PI / 3.0;
    if (b->wave == W_INRUSH) {
        /* unipolar half wave pulses, alternating polarity per phase, decaying */
        double sgn = (p == 1) ? -1.0 : 1.0;
        double v = sgn * sin(th);
        return v > 0.0 ? sgn * b->inrush_peak * v * exp(-ts / b->inrush_tau) : 0.0;
    }
    double a = b->fault_on ? b->fault_a : b->load_a;
    double x = sqrt(2.0) * a * (sin(th) + b->h2_frac * sin(2.0 * th + 0.5));
    if (b->fault_on && b->dc_tau > 0.0) {
        double t0 = (double)b->fault_t * 1e-9;
        double th0 = 2.0 * PI * GT_F0_HZ * t0 + b->angle - p * 2.0 * PI / 3.0;
        x -= sqrt(2.0) * a * sin(th0) * exp(-(ts - t0) / b->dc_tau);
    }
    return x;
}

static void bench_step(bench_t *b)
{
    float i[3];
    for (int p = 0; p < 3; p++)
        i[p] = (float)phase_current(b, p);
    int reported = b->lying_aux ? !b->reported_open : b->brk;
    gt_event_t ev[16];
    int n = gt_relay_step(b->r, b->t, i, reported, &b->st, ev, 16);
    for (int k = 0; k < n && b->nlog < LOG_CAP; k++)
        b->log[b->nlog++] = ev[k];

    if (b->st.cmd.trip && b->brk && !b->jam && b->open_at < 0 && !b->reported_open)
        b->open_at = b->t + b->open_delay;
    if (b->st.cmd.close && !b->brk && b->close_at < 0)
        b->close_at = b->t + b->close_delay;
    if (b->st.cmd.bf_trip)
        b->upstream_open = 1;

    b->t += TS;
    if (b->open_at >= 0 && b->t >= b->open_at) {
        b->open_at = -1;
        if (b->lying_aux) {
            b->reported_open = 1;
        } else {
            b->brk = 0;
            if (b->fault_on && !b->permanent)
                b->fault_on = 0;
        }
    }
    if (b->close_at >= 0 && b->t >= b->close_at) {
        b->close_at = -1;
        b->brk = 1;
    }
}

static void run_for(bench_t *b, int64_t dur)
{
    int64_t end = b->t + dur;
    while (b->t < end)
        bench_step(b);
}

/* Run until the first event of this type at or after t_from, at most dur. */
static const gt_event_t *run_until(bench_t *b, gt_event_type_t type, int64_t dur)
{
    int64_t end = b->t + dur;
    int from = b->nlog;
    while (b->t < end) {
        bench_step(b);
        for (int k = from; k < b->nlog; k++)
            if (b->log[k].type == type)
                return &b->log[k];
        from = b->nlog;
    }
    return NULL;
}

static int count_ev(const bench_t *b, gt_event_type_t type)
{
    int n = 0;
    for (int k = 0; k < b->nlog; k++)
        n += b->log[k].type == type;
    return n;
}

/* k-th (0 based) event of a type, or NULL */
static const gt_event_t *nth_ev(const bench_t *b, gt_event_type_t type, int nth)
{
    for (int k = 0; k < b->nlog; k++)
        if (b->log[k].type == type && nth-- == 0)
            return &b->log[k];
    return NULL;
}

static double ms_between(int64_t a, int64_t b) { return (double)(b - a) / 1e6; }

/* ------------------------------------------------------------------ tests */

static void test_iec_formula(void)
{
    /* t = TMS * k / (M^a - 1), values at M = 10, TMS = 1 */
    CHECK(fabs(gt_iec_time_s(GT_CURVE_SI, 1.0, 10.0) - 0.14 / (pow(10.0, 0.02) - 1.0)) < 1e-12, "SI formula");
    CHECK(fabs(gt_iec_time_s(GT_CURVE_SI, 1.0, 10.0) - 2.9706) < 1e-3, "SI at 10x is 2.971 s");
    CHECK(fabs(gt_iec_time_s(GT_CURVE_VI, 1.0, 10.0) - 1.5) < 1e-12, "VI at 10x is 1.5 s");
    CHECK(fabs(gt_iec_time_s(GT_CURVE_EI, 1.0, 10.0) - 80.0 / 99.0) < 1e-12, "EI at 10x is 0.808 s");
    CHECK(fabs(gt_iec_time_s(GT_CURVE_LTI, 1.0, 10.0) - 120.0 / 9.0) < 1e-12, "LTI at 10x is 13.33 s");
    CHECK(fabs(gt_iec_time_s(GT_CURVE_VI, 0.1, 2.0) - 1.35) < 1e-12, "TMS scales linearly");
    CHECK(isinf(gt_iec_time_s(GT_CURVE_SI, 0.1, 1.0)), "M = 1 never operates");
    CHECK(isinf(gt_iec_time_s(GT_CURVE_EI, 0.1, 0.5)), "M < 1 never operates");
}

static void test_settings_validate(void)
{
    gt_settings_t d, s;
    char why[128];
    gt_settings_default(&d);
    CHECK(gt_settings_validate(&d, why, sizeof why) == 0, "defaults rejected: %s", why);

#define REJECT(field_change, label) do {                                        \
        s = d; field_change;                                                    \
        why[0] = '\0';                                                          \
        int rc_ = gt_settings_validate(&s, why, sizeof why);                    \
        CHECK(rc_ != 0, "accepted bad settings: %s", label);                    \
        CHECK(why[0] != '\0', "no reason given for: %s", label);                \
    } while (0)

    REJECT(s.pickup50_a = 0.0f, "50 pickup 0");
    REJECT(s.pickup50_a = -5.0f, "50 pickup negative");
    REJECT(s.pickup50_a = NAN, "50 pickup NaN");
    REJECT(s.delay50_ns = -1, "50 delay negative");
    REJECT(s.pickup51_a = INFINITY, "51 pickup infinite");
    REJECT(s.curve = (gt_curve_t)7, "unknown curve");
    REJECT(s.tms = 0.0f, "TMS 0");
    REJECT(s.tms = 50.0f, "TMS 50");
    REJECT(s.h2_ratio = 0.0f, "inrush ratio 0");
    REJECT(s.h2_ratio = 1.5f, "inrush ratio 1.5");
    REJECT(s.bf_current_a = 0.0f, "BF current 0");
    REJECT(s.bf_time_ns = 0, "BF time 0");
    REJECT(s.shots = 5, "5 shots");
    REJECT(s.shots = -1, "negative shots");
    REJECT(s.dead_ns[1] = 0, "dead time 0 on a used shot");
    REJECT(s.reclaim_ns = 0, "reclaim 0");
    REJECT((s.en50 = 0, s.en51 = 0), "no overcurrent element");
    CHECK(gt_settings_validate(NULL, why, sizeof why) != 0, "NULL settings accepted");

    /* unused fields of disabled elements are not checked */
    s = d; s.en51 = 0; s.tms = 0.0f;
    CHECK(gt_settings_validate(&s, NULL, 0) == 0, "51 off with TMS 0 should be valid");
    s = d; s.shots = 1; s.dead_ns[1] = 0;
    CHECK(gt_settings_validate(&s, NULL, 0) == 0, "dead time of an unused shot is not checked");

    /* init with bad settings falls back to defaults; apply rejects and keeps the old */
    gt_relay_t *r = malloc(gt_relay_size());
    s = d; s.pickup50_a = -1.0f;
    gt_relay_init(r, &s);
    CHECK(gt_relay_settings(r)->pickup50_a == 3000.0f, "bad init settings did not fall back to defaults");
    s = d; s.pickup51_a = 600.0f;
    CHECK(gt_relay_apply_settings(r, &s) == 0, "valid live change rejected");
    CHECK(gt_relay_settings(r)->pickup51_a == 600.0f, "live change not applied");
    s.tms = -1.0f;
    CHECK(gt_relay_apply_settings(r, &s) != 0, "bad live change accepted");
    CHECK(gt_relay_settings(r)->tms == d.tms, "rejected change modified settings");
    free(r);
#undef REJECT
}

static void test_defaults_documented(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    CHECK(s.en50 && s.pickup50_a == 3000.0f && s.delay50_ns == 0, "50 defaults");
    CHECK(s.en51 && s.pickup51_a == 400.0f && s.curve == GT_CURVE_SI && fabsf(s.tms - 0.1f) < 1e-6f, "51 defaults");
    CHECK(s.en_inrush && fabsf(s.h2_ratio - 0.15f) < 1e-6f, "inrush defaults");
    CHECK(s.en50bf && s.bf_current_a == 120.0f && s.bf_time_ns == 150 * MS, "50BF defaults");
    CHECK(s.en79 && s.shots == 2 && s.dead_ns[0] == 500 * MS && s.dead_ns[1] == 5 * SEC
          && s.reclaim_ns == 10 * SEC, "79 defaults");
}

/*
 * 50: a large fault trips fast at any inception angle. By default 50 is a
 * high set stage exempt from the inrush block, so it trips in a few ms
 * with the block on; with inrush_blocks_50 set it waits for one clean
 * DFT window (about one cycle).
 */
static void test_50_fast(void)
{
    static const char *const names[5] = {
        "defaults (inrush on, 50 exempt)", "inrush block off", "defaults, full DC offset",
        "inrush_blocks_50 set", "inrush_blocks_50 set, full DC offset" };
    for (int variant = 0; variant < 5; variant++) {
        double worst = 0.0, best = 1e9;
        double limit = variant >= 3 ? T50_MAX_MS : 5.0;
        for (int deg = 0; deg < 360; deg += 15) {
            gt_settings_t s;
            gt_settings_default(&s);
            if (variant == 1) s.en_inrush = 0;
            if (variant >= 3) s.inrush_blocks_50 = 1;
            bench_t *b = bench_new(&s);
            b->angle = deg * PI / 180.0;
            if (variant == 2 || variant == 4) b->dc_tau = 0.030;    /* X/R about 9.4, fully offset */
            run_for(b, 300 * MS + (int64_t)(deg) * 13 * TS);
            fault_start(b, 5.0 * s.pickup50_a, 1);
            const gt_event_t *e = run_until(b, GT_EV_TRIP, 200 * MS);
            CHECK(e != NULL, "50: no trip on 10 kA fault (variant %d, %d deg)", variant, deg);
            if (e) {
                double dt = ms_between(b->fault_t, e->t_ns);
                if (dt > worst) worst = dt;
                if (dt < best) best = dt;
                CHECK(e->element == GT_EL_50, "50: tripped by element %s", gt_element_name(e->element));
                CHECK(count_ev(b, GT_EV_INRUSH_BLOCK) == 0, "50: fault inception raised an inrush block event");
                CHECK(dt <= limit, "50: trip took %.2f ms, limit %.2f (variant %d, %d deg)", dt, limit, variant, deg);
            }
            bench_free(b);
        }
        printf("  50 at 5 x pickup, %s: trip %.2f to %.2f ms after inception\n", names[variant], best, worst);
    }
}

/* 50 with a definite time delay */
static void test_50_definite_time(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    s.delay50_ns = 100 * MS;
    bench_t *b = bench_new(&s);
    run_for(b, 300 * MS);
    fault_start(b, 6000.0, 1);
    const gt_event_t *e = run_until(b, GT_EV_TRIP, 500 * MS);
    CHECK(e && e->element == GT_EL_50, "50 DT: no 50 trip");
    if (e) {
        double dt = ms_between(b->fault_t, e->t_ns);
        printf("  50 definite time 100 ms: trip %.2f ms after inception\n", dt);
        CHECK(dt >= 100.0 && dt <= 100.0 + T50_MAX_MS, "50 DT: trip at %.2f ms, want 100..121 ms", dt);
    }
    bench_free(b);
}

/*
 * 51: operate time follows IEC 60255-151.
 * Element alone (inrush off): within 2 % + one cycle (the DFT window fill).
 * Defaults (inrush on): the element starts timing one clean window later,
 * so within 2 % + one cycle + the disturbance margin.
 */
static void test_51_curves(void)
{
    const gt_curve_t curves[4] = { GT_CURVE_SI, GT_CURVE_VI, GT_CURVE_EI, GT_CURVE_LTI };
    const double mult[4] = { 2.0, 5.0, 10.0, 20.0 };
    const float tms = 0.1f, pickup = 400.0f;
    for (int inrush = 0; inrush < 2; inrush++) {
        double worst_extra = 0.0;
        double allow_s = inrush ? T50_MAX_MS * 1e-3 : (double)CYCLE_NS * 1e-9;
        printf("  51 operate times, pickup %.0f A, TMS %.2f, inrush block %s (measured / IEC formula):\n",
               pickup, tms, inrush ? "on" : "off");
        for (int c = 0; c < 4; c++) {
            printf("    %-3s", gt_curve_name(curves[c]));
            for (int m = 0; m < 4; m++) {
                gt_settings_t s;
                gt_settings_default(&s);
                s.en50 = 0; s.en79 = 0; s.en_inrush = inrush;
                s.curve = curves[c]; s.tms = tms; s.pickup51_a = pickup;
                bench_t *b = bench_new(&s);
                b->load_a = 100.0;
                run_for(b, 200 * MS);
                fault_start(b, mult[m] * pickup, 1);
                double want = gt_iec_time_s(curves[c], tms, mult[m]);
                const gt_event_t *e = run_until(b, GT_EV_TRIP, (int64_t)((want * 1.2 + 1.0) * 1e9));
                CHECK(e != NULL, "51 %s at %.0fx: no trip", gt_curve_name(curves[c]), mult[m]);
                if (e) {
                    double got = (double)(e->t_ns - b->fault_t) * 1e-9;
                    printf("  %5.0fx %.3f/%.3f s", mult[m], got, want);
                    if (got - want > worst_extra) worst_extra = got - want;
                    CHECK(e->element == GT_EL_51, "51 trip by element %s", gt_element_name(e->element));
                    CHECK(got >= want * 0.98 && got - want <= 0.02 * want + allow_s,
                          "51 %s at %.0fx (inrush %d): %.4f s, IEC %.4f s", gt_curve_name(curves[c]), mult[m],
                          inrush, got, want);
                }
                bench_free(b);
            }
            printf("\n");
        }
        printf("    worst delay beyond the curve: %.2f ms (allowed 2 %% + %.2f ms)\n", worst_extra * 1e3, allow_s * 1e3);
    }
}

/* No trip and no pickup below the pickup current. */
static void test_no_trip_below_pickup(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    bench_t *b = bench_new(&s);
    b->load_a = 0.98 * s.pickup51_a;
    run_for(b, 30 * SEC);
    CHECK(count_ev(b, GT_EV_TRIP) == 0, "tripped at 98 %% of 51 pickup");
    CHECK(count_ev(b, GT_EV_PICKUP) == 0, "picked up at 98 %% of 51 pickup");
    CHECK(!b->st.cmd.trip && b->st.picked51 == 0, "status shows pickup below setting");
    CHECK(fabsf(b->st.ia_rms - (float)b->load_a) < 0.001f * (float)b->load_a,
          "status RMS %.2f, want %.2f", b->st.ia_rms, b->load_a);
    bench_free(b);

    /* just below the 50 pickup with 51 off: no trip either */
    gt_settings_default(&s);
    s.en51 = 0;
    b = bench_new(&s);
    run_for(b, 200 * MS);
    fault_start(b, 0.98 * s.pickup50_a, 1);
    run_for(b, 5 * SEC);
    CHECK(count_ev(b, GT_EV_TRIP) == 0, "50 tripped at 98 %% of pickup");
    bench_free(b);
}

/* Load steps (up and down, any angle) raise no inrush block and no trip. */
static void test_load_steps_quiet(void)
{
    const double steps[3][2] = { { 350.0, 30.0 }, { 30.0, 380.0 }, { 0.0, 390.0 } };
    int events = 0;
    for (int k = 0; k < 3; k++) {
        for (int deg = 0; deg < 360; deg += 30) {
            gt_settings_t s;
            gt_settings_default(&s);
            bench_t *b = bench_new(&s);
            b->load_a = steps[k][0];
            b->angle = deg * PI / 180.0;
            run_for(b, 300 * MS);
            b->load_a = steps[k][1];
            run_for(b, 2 * SEC);
            events += count_ev(b, GT_EV_INRUSH_BLOCK) + count_ev(b, GT_EV_TRIP) + count_ev(b, GT_EV_PICKUP);
            bench_free(b);
        }
    }
    CHECK(events == 0, "load steps raised %d block, pickup or trip events", events);
}

/* 51 resets instantaneously: an interrupted overcurrent starts timing again. */
static void test_51_reset(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    s.en50 = 0; s.en79 = 0;
    double want = gt_iec_time_s(GT_CURVE_SI, s.tms, 5.0);
    bench_t *b = bench_new(&s);
    run_for(b, 200 * MS);
    fault_start(b, 5.0 * s.pickup51_a, 1);
    run_for(b, (int64_t)(0.7 * want * 1e9));
    CHECK(count_ev(b, GT_EV_TRIP) == 0, "51 tripped too early");
    b->fault_on = 0;
    run_for(b, 100 * MS);
    CHECK(count_ev(b, GT_EV_DROPOUT) >= 1, "51 did not drop out");
    fault_start(b, 5.0 * s.pickup51_a, 1);
    const gt_event_t *e = run_until(b, GT_EV_TRIP, 2 * SEC);
    CHECK(e != NULL, "51 no trip after reset");
    if (e) {
        double got = (double)(e->t_ns - b->fault_t) * 1e-9;
        printf("  51 reset: second application tripped after %.3f s (full curve %.3f s)\n", got, want);
        CHECK(fabs(got - want) <= 0.02 * want + 0.020, "51 did not restart timing: %.3f s", got);
    }
    bench_free(b);
}

/*
 * Inrush: 25 % second harmonic blocks; the same fundamental without it trips.
 * Covers the 51 range and the 50 range, current rising from a 200 A load and
 * from zero (energising), and several inception angles: while the DFT window
 * is in transition the measured ratio swings, and the block must hold.
 * The 50 range cases set inrush_blocks_50 (by default 50 is exempt).
 */
static void test_inrush_block(void)
{
    const double amps[2] = { 1000.0, 4500.0 };          /* 51 range, 50 range */
    const double loads[2] = { 200.0, 0.0 };
    int cases = 0;
    for (int a = 0; a < 2; a++) {
        for (int l = 0; l < 2; l++) {
            for (int deg = 0; deg < 180; deg += 20) {
                for (int with_h2 = 0; with_h2 < 2; with_h2++) {
                    gt_settings_t s;
                    gt_settings_default(&s);
                    s.en79 = 0;
                    s.inrush_blocks_50 = (a == 1);
                    bench_t *b = bench_new(&s);
                    b->load_a = loads[l];
                    b->angle = deg * PI / 180.0;
                    run_for(b, 200 * MS);
                    b->h2_frac = with_h2 ? 0.25 : 0.0;
                    fault_start(b, amps[a], 1);
                    run_for(b, 3 * SEC);
                    int trips = count_ev(b, GT_EV_TRIP);
                    int blocks = count_ev(b, GT_EV_INRUSH_BLOCK);
                    cases++;
                    if (with_h2) {
                        CHECK(trips == 0, "%.0f A with 25 %% h2 tripped (load %.0f A, %d deg)", amps[a], loads[l], deg);
                        CHECK(b->st.blocked == 7u, "%.0f A with 25 %% h2: blocked mask %u", amps[a], b->st.blocked);
                        CHECK(blocks >= 3, "%.0f A with 25 %% h2: %d block events", amps[a], blocks);
                    } else {
                        const gt_event_t *e = nth_ev(b, GT_EV_TRIP, 0);
                        CHECK(e != NULL, "%.0f A without h2 did not trip", amps[a]);
                        if (e) {
                            double dt = ms_between(b->fault_t, e->t_ns);
                            gt_element_t want_el = a == 0 ? GT_EL_51 : GT_EL_50;
                            CHECK(e->element == want_el, "%.0f A tripped by %s", amps[a], gt_element_name(e->element));
                            if (a == 0) {
                                double want = gt_iec_time_s(GT_CURVE_SI, s.tms, amps[a] / s.pickup51_a) * 1e3;
                                CHECK(fabs(dt - want) <= 0.02 * want + 20.0, "51 time %.1f ms want %.1f", dt, want);
                            } else {
                                CHECK(dt <= T50_MAX_MS, "50 time %.2f ms", dt);
                            }
                        }
                    }
                    bench_free(b);
                }
            }
        }
    }
    printf("  inrush: %d cases, 25 %% second harmonic blocked, pure fundamental tripped\n", cases);

    /* default: 50 is a high set stage and is not blocked, so a 4500 A
     * "inrush" above the 50 pickup trips 50 at once (by design) */
    {
        gt_settings_t s;
        gt_settings_default(&s);
        s.en79 = 0;
        bench_t *b = bench_new(&s);
        run_for(b, 200 * MS);
        b->h2_frac = 0.25;
        fault_start(b, 4500.0, 1);
        const gt_event_t *e = run_until(b, GT_EV_TRIP, 1 * SEC);
        CHECK(e && e->element == GT_EL_50 && ms_between(b->fault_t, e->t_ns) <= (double)CYCLE_NS / 1e6,
              "50 exempt from inrush block did not trip within one cycle");
        bench_free(b);
    }

    /* Transformer inrush shaped current: unipolar half waves, decaying.
     * Fundamental about peak / (2 sqrt 2) = 1768 A at the start, well above 51 pickup. */
    for (int en = 0; en < 2; en++) {
        gt_settings_t s;
        gt_settings_default(&s);
        s.en79 = 0;
        s.en_inrush = en;
        bench_t *b = bench_new(&s);
        b->wave = W_INRUSH;
        b->inrush_peak = 5000.0;
        b->inrush_tau = 1.0;
        run_for(b, 3 * SEC);
        int trips = count_ev(b, GT_EV_TRIP);
        if (en) {
            CHECK(trips == 0, "inrush shaped current tripped with blocking on");
            /* afterwards a real fault must still trip: the block is not stuck */
            b->wave = W_SINE;
            run_for(b, 500 * MS);
            CHECK(b->st.blocked == 0u, "block stuck after inrush: mask %u", b->st.blocked);
            fault_start(b, 1000.0, 1);
            const gt_event_t *e = run_until(b, GT_EV_TRIP, 2 * SEC);
            CHECK(e && e->element == GT_EL_51, "fault after inrush did not trip 51");
        } else {
            CHECK(trips == 1, "inrush shaped current with blocking off: %d trips, want 1", trips);
        }
        bench_free(b);
    }
}

/*
 * Inrush events: the block is reported only once the phase current reaches
 * the lowest pickup it acts on; below that it is held silently. Nothing is
 * evaluated while the own breaker is open.
 */
static void test_inrush_event_gating(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    s.en79 = 0;
    bench_t *b = bench_new(&s);
    b->load_a = 0.0;
    run_for(b, 200 * MS);
    b->h2_frac = 0.30;
    fault_start(b, 0.75 * s.pickup51_a, 1);           /* 300 A: above half pickup, below pickup */
    run_for(b, 1 * SEC);
    CHECK(b->st.blocked == 7u, "300 A with 30 %% h2: blocked mask %u, want 7", b->st.blocked);
    CHECK(count_ev(b, GT_EV_INRUSH_BLOCK) == 0, "block below pickup was reported");
    b->fault_a = 1.5 * s.pickup51_a;                  /* rises above pickup: now reported, once per phase */
    run_for(b, 1 * SEC);
    CHECK(count_ev(b, GT_EV_INRUSH_BLOCK) == 3, "%d block events above pickup, want 3", count_ev(b, GT_EV_INRUSH_BLOCK));
    CHECK(count_ev(b, GT_EV_TRIP) == 0, "tripped during inrush");
    run_for(b, 1 * SEC);
    CHECK(count_ev(b, GT_EV_INRUSH_BLOCK) == 3, "block reported again while held");
    /* own breaker opened by hand: nothing to block */
    b->open_at = b->t;
    run_for(b, 200 * MS);
    CHECK(!b->brk && b->st.blocked == 0u, "block kept with the breaker open: mask %u", b->st.blocked);
    bench_free(b);
}

/* Trip stays latched until the breaker reports open, even if current goes away. */
static void test_trip_latch(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    s.en50bf = 0; s.en79 = 0;
    bench_t *b = bench_new(&s);
    b->open_delay = 300 * MS;
    run_for(b, 200 * MS);
    fault_start(b, 10000.0, 1);
    const gt_event_t *e = run_until(b, GT_EV_TRIP, 100 * MS);
    CHECK(e != NULL, "latch: no trip");
    int64_t t_trip = e ? e->t_ns : b->t;
    int held = 1, n = 0;
    while (b->brk && n < 4000) {
        if (b->t - t_trip > 100 * MS)
            b->upstream_open = 1;          /* current disappears, breaker still closed */
        if (!b->st.cmd.trip)
            held = 0;
        bench_step(b);
        n++;
    }
    CHECK(held, "trip command dropped before the breaker opened");
    CHECK(!b->brk, "breaker never opened");
    bench_step(b);                         /* relay sees breaker_closed == 0 */
    CHECK(!b->st.cmd.trip, "trip command still set after the breaker opened");
    CHECK(count_ev(b, GT_EV_TRIP) == 1, "trip reported %d times", count_ev(b, GT_EV_TRIP));
    CHECK(count_ev(b, GT_EV_BREAKER_OPEN) == 1, "breaker open not reported");
    bench_free(b);
}

/* 50BF: fires when the breaker never opens, and not when it opens. */
static void test_breaker_failure(void)
{
    gt_settings_t s;
    gt_settings_default(&s);

    /* jammed breaker */
    bench_t *b = bench_new(&s);
    b->jam = 1;
    run_for(b, 200 * MS);
    fault_start(b, 10000.0, 1);
    run_for(b, 2 * SEC);
    const gt_event_t *tr = nth_ev(b, GT_EV_TRIP, 0);
    const gt_event_t *bf = nth_ev(b, GT_EV_BF_TRIP, 0);
    CHECK(tr && bf, "jammed breaker: trip %p bf %p", (const void *)tr, (const void *)bf);
    if (tr && bf) {
        double dt = ms_between(tr->t_ns, bf->t_ns);
        printf("  50BF: upstream trip %.2f ms after own trip (setting 150 ms)\n", dt);
        CHECK(dt >= 150.0 && dt <= 150.25, "BF after %.2f ms", dt);
        CHECK(bf->element == GT_EL_BF, "BF event element %d", bf->element);
    }
    CHECK(b->st.cmd.bf_trip, "BF command not latched");
    CHECK(b->st.cmd.trip, "own trip should stay latched while the breaker is closed");
    CHECK(b->st.ar_state == GT_79_LOCKOUT, "BF did not lock out 79");
    CHECK(count_ev(b, GT_EV_RECLOSE) == 0, "reclosed after BF");
    CHECK(count_ev(b, GT_EV_FAULT_CLEARED) == 1, "upstream clearing not reported as fault cleared");
    gt_relay_reset_lockout(b->r, b->t);
    bench_step(b);
    CHECK(!b->st.cmd.bf_trip && b->st.ar_state == GT_79_READY, "reset did not clear BF and lockout");
    CHECK(count_ev(b, GT_EV_RESET) == 1, "reset not reported");
    bench_free(b);

    /* breaker reports open but keeps conducting: BF is current based */
    b = bench_new(&s);
    b->lying_aux = 1;
    run_for(b, 200 * MS);
    fault_start(b, 10000.0, 1);
    run_for(b, 1 * SEC);
    CHECK(count_ev(b, GT_EV_BF_TRIP) == 1, "BF missed when the breaker status lies");
    bench_free(b);

    /* healthy breaker: no BF on temporary or permanent faults */
    for (int perm = 0; perm < 2; perm++) {
        b = bench_new(&s);
        run_for(b, 200 * MS);
        fault_start(b, 10000.0, perm);
        run_for(b, 20 * SEC);
        CHECK(count_ev(b, GT_EV_BF_TRIP) == 0, "BF with a healthy breaker (permanent %d)", perm);
        CHECK(!b->st.cmd.bf_trip, "BF command with a healthy breaker");
        bench_free(b);
    }
}

/* 79, temporary fault: trip, dead time, reclose, reclaim, back to ready. */
static void test_79_temporary(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    bench_t *b = bench_new(&s);
    run_for(b, 500 * MS);
    fault_start(b, 10000.0, 0);
    run_for(b, 15 * SEC);

    const gt_event_t *tr = nth_ev(b, GT_EV_TRIP, 0), *op = nth_ev(b, GT_EV_BREAKER_OPEN, 0),
                     *cl = nth_ev(b, GT_EV_FAULT_CLEARED, 0), *rc = nth_ev(b, GT_EV_RECLOSE, 0),
                     *bc = nth_ev(b, GT_EV_BREAKER_CLOSED, 0), *ok = nth_ev(b, GT_EV_RECLAIM_OK, 0);
    CHECK(tr && op && cl && rc && bc && ok, "temporary fault: missing event in the reclose sequence");
    if (tr && op && cl && rc && bc && ok) {
        CHECK(tr->t_ns < op->t_ns && op->t_ns <= cl->t_ns && cl->t_ns < rc->t_ns && rc->t_ns < bc->t_ns
              && bc->t_ns < ok->t_ns, "events out of order");
        double dead = ms_between(cl->t_ns, rc->t_ns);
        double reclaim = ms_between(bc->t_ns, ok->t_ns);
        printf("  79 temporary: trip %.1f ms, open %.1f ms, cleared %.1f ms, reclose %.1f ms, "
               "closed %.1f ms, reclaim ok %.1f ms (from inception)\n",
               ms_between(b->fault_t, tr->t_ns), ms_between(b->fault_t, op->t_ns),
               ms_between(b->fault_t, cl->t_ns), ms_between(b->fault_t, rc->t_ns),
               ms_between(b->fault_t, bc->t_ns), ms_between(b->fault_t, ok->t_ns));
        CHECK(fabs(dead - 500.0) <= 0.25, "dead time %.2f ms want 500", dead);
        CHECK(fabs(reclaim - 10000.0) <= 0.25, "reclaim %.2f ms want 10000", reclaim);
    }
    CHECK(count_ev(b, GT_EV_TRIP) == 1 && count_ev(b, GT_EV_RECLOSE) == 1, "one trip and one reclose");
    CHECK(count_ev(b, GT_EV_LOCKOUT) == 0, "locked out on a temporary fault");
    CHECK(b->st.ar_state == GT_79_READY && b->st.shot == 0, "79 state %s shot %d",
          gt_79_state_name(b->st.ar_state), b->st.shot);
    CHECK(b->brk && fabsf(b->st.ia_rms - 200.0f) < 1.0f, "load not restored");

    /* shot counter was reset by reclaim: a permanent fault now gets every shot */
    fault_start(b, 10000.0, 1);
    run_for(b, 30 * SEC);
    CHECK(count_ev(b, GT_EV_TRIP) == 4, "after reclaim: %d trips, want 1 + 3", count_ev(b, GT_EV_TRIP));
    CHECK(count_ev(b, GT_EV_RECLOSE) == 3, "after reclaim: %d recloses, want 1 + 2", count_ev(b, GT_EV_RECLOSE));
    CHECK(b->st.ar_state == GT_79_LOCKOUT, "after reclaim: no lockout");
    bench_free(b);

    /* a 51 trip recloses too */
    b = bench_new(&s);
    run_for(b, 200 * MS);
    fault_start(b, 1000.0, 0);
    run_for(b, 3 * SEC);
    const gt_event_t *t51 = nth_ev(b, GT_EV_TRIP, 0);
    CHECK(t51 && t51->element == GT_EL_51 && count_ev(b, GT_EV_RECLOSE) == 1, "51 trip did not reclose");
    bench_free(b);
}

/* 79, permanent fault: trip, reclose, trip, reclose, trip, lockout; reset. */
static void test_79_permanent(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    bench_t *b = bench_new(&s);
    run_for(b, 500 * MS);
    fault_start(b, 10000.0, 1);
    run_for(b, 30 * SEC);

    CHECK(count_ev(b, GT_EV_TRIP) == 3, "permanent: %d trips, want 3", count_ev(b, GT_EV_TRIP));
    CHECK(count_ev(b, GT_EV_RECLOSE) == 2, "permanent: %d recloses, want 2", count_ev(b, GT_EV_RECLOSE));
    CHECK(count_ev(b, GT_EV_LOCKOUT) == 1, "permanent: %d lockouts", count_ev(b, GT_EV_LOCKOUT));
    CHECK(count_ev(b, GT_EV_RECLAIM_OK) == 0, "permanent: reclaim reported");
    const gt_event_t *c1 = nth_ev(b, GT_EV_FAULT_CLEARED, 1), *r1 = nth_ev(b, GT_EV_RECLOSE, 1);
    if (c1 && r1)
        CHECK(fabs(ms_between(c1->t_ns, r1->t_ns) - 5000.0) <= 0.25, "second dead time %.2f ms",
              ms_between(c1->t_ns, r1->t_ns));
    const gt_event_t *t3 = nth_ev(b, GT_EV_TRIP, 2), *lo = nth_ev(b, GT_EV_LOCKOUT, 0);
    CHECK(t3 && lo && t3->t_ns == lo->t_ns, "lockout not at the third trip");
    CHECK(b->st.ar_state == GT_79_LOCKOUT && !b->brk, "not locked out with the breaker open");
    if (t3)
        printf("  79 permanent: trips at %.1f, %.1f, %.1f ms; lockout at the third\n",
               ms_between(b->fault_t, nth_ev(b, GT_EV_TRIP, 0)->t_ns),
               ms_between(b->fault_t, nth_ev(b, GT_EV_TRIP, 1)->t_ns),
               ms_between(b->fault_t, t3->t_ns));

    /* lockout holds: no reclose even after the fault is gone */
    b->fault_on = 0;
    run_for(b, 60 * SEC);
    CHECK(count_ev(b, GT_EV_RECLOSE) == 2, "reclosed during lockout");

    /* operator reset, then a manual close stays in */
    gt_relay_reset_lockout(b->r, b->t);
    bench_step(b);
    CHECK(count_ev(b, GT_EV_RESET) == 1, "reset not reported");
    CHECK(b->st.ar_state == GT_79_READY && b->st.shot == 0, "reset: state %s shot %d",
          gt_79_state_name(b->st.ar_state), b->st.shot);
    b->close_at = b->t + b->close_delay;
    run_for(b, 2 * SEC);
    CHECK(b->brk && count_ev(b, GT_EV_TRIP) == 3, "manual close after reset tripped");

    /* a reset with nothing to reset reports nothing */
    gt_relay_reset_lockout(b->r, b->t);
    bench_step(b);
    CHECK(count_ev(b, GT_EV_RESET) == 1, "empty reset reported");
    bench_free(b);
}

static void test_79_variants(void)
{
    /* no shots: lockout on the first trip */
    gt_settings_t s;
    gt_settings_default(&s);
    s.shots = 0;
    bench_t *b = bench_new(&s);
    run_for(b, 200 * MS);
    fault_start(b, 10000.0, 0);
    run_for(b, 10 * SEC);
    CHECK(count_ev(b, GT_EV_LOCKOUT) == 1 && count_ev(b, GT_EV_RECLOSE) == 0, "shots 0 should lock out at once");
    bench_free(b);

    /* 79 disabled: trip, stay open, no lockout event */
    gt_settings_default(&s);
    s.en79 = 0;
    b = bench_new(&s);
    run_for(b, 200 * MS);
    fault_start(b, 10000.0, 0);
    run_for(b, 10 * SEC);
    CHECK(count_ev(b, GT_EV_TRIP) == 1 && count_ev(b, GT_EV_RECLOSE) == 0 && count_ev(b, GT_EV_LOCKOUT) == 0,
          "79 off: unexpected reclose or lockout");
    CHECK(!b->brk, "79 off: breaker closed again");
    bench_free(b);

    /* breaker fails to close after the reclose command: lockout */
    gt_settings_default(&s);
    b = bench_new(&s);
    b->close_delay = 10 * SEC;
    run_for(b, 200 * MS);
    fault_start(b, 10000.0, 0);
    run_for(b, 5 * SEC);
    const gt_event_t *rc = nth_ev(b, GT_EV_RECLOSE, 0), *lo = nth_ev(b, GT_EV_LOCKOUT, 0);
    CHECK(rc && lo, "close failure: reclose %p lockout %p", (const void *)rc, (const void *)lo);
    if (rc && lo)
        CHECK(lo->t_ns - rc->t_ns == GT_79_CLOSE_FAIL_NS, "close failure lockout after %.1f ms",
              ms_between(rc->t_ns, lo->t_ns));
    bench_free(b);

    /* close pulse lasts exactly one sample */
    gt_settings_default(&s);
    b = bench_new(&s);
    run_for(b, 200 * MS);
    fault_start(b, 10000.0, 0);
    int pulses = 0, prev = 0;
    for (int n = 0; n < 4 * 4000; n++) {
        bench_step(b);
        if (b->st.cmd.close) {
            CHECK(!prev, "close pulse longer than one sample");
            pulses++;
        }
        prev = b->st.cmd.close;
    }
    CHECK(pulses == 1, "%d close pulses, want 1", pulses);
    bench_free(b);
}

static void test_event_capacity(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    gt_relay_t *r = malloc(gt_relay_size());
    gt_relay_init(r, &s);
    float i[3] = { 0, 0, 0 };
    gt_status_t st;
    for (int n = 0; n < 200; n++) {
        double th = 2.0 * PI * n / GT_SPC;
        int closed = n < 100;            /* breaker opens: one event */
        for (int p = 0; p < 3; p++)
            i[p] = (float)(sqrt(2.0) * 100.0 * sin(th - p * 2.0 * PI / 3.0));
        int k = gt_relay_step(r, (int64_t)n * TS, i, closed, &st, NULL, 0);
        CHECK(k == 0, "events returned with no buffer");
    }
    CHECK(gt_relay_events_dropped(r) == 1, "dropped count %lu want 1", gt_relay_events_dropped(r));
    free(r);
}

/* Sample gap: n samples never reach the relay (a lost SV frame burst); the
 * stream resumes and the relay is told the window is broken. */
static void sv_gap(bench_t *b, int n, int invalidate)
{
    b->t += (int64_t)n * TS;
    if (invalidate) gt_relay_invalidate(b->r, b->t);
}

/* A gap in the middle of 51 timing freezes the integrator; it does not restart it. */
static void test_hold_51_gap(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    s.en50 = 0; s.en79 = 0;
    double want = gt_iec_time_s(GT_CURVE_SI, s.tms, 5.0);
    bench_t *b = bench_new(&s);
    run_for(b, 200 * MS);
    fault_start(b, 5.0 * s.pickup51_a, 1);
    run_for(b, (int64_t)(0.5 * want * 1e9));
    sv_gap(b, 40, 1);                                   /* 10 ms lost */
    const gt_event_t *e = run_until(b, GT_EV_TRIP, 2 * SEC);
    CHECK(e != NULL, "hold: 51 did not trip after the gap");
    if (e) {
        double got = (double)(e->t_ns - b->fault_t) * 1e-9;
        double frozen = 0.010 + (double)CYCLE_NS * 1e-9;   /* gap + one window refill */
        printf("  hold: 51 with a 10 ms gap mid timing tripped after %.3f s (curve %.3f s + frozen %.3f s)\n", got, want, frozen);
        CHECK(got >= want + frozen - 0.002 && got <= want + frozen + 0.02 * want + (double)CYCLE_NS * 1e-9,
              "hold: 51 operate %.4f s, expected curve plus frozen time %.4f s", got, want + frozen);
    }
    CHECK(count_ev(b, GT_EV_DROPOUT) == 0, "hold: no dropout across the gap");
    CHECK(count_ev(b, GT_EV_PICKUP) == 3, "hold: one pickup per phase only (%d)", count_ev(b, GT_EV_PICKUP));
    CHECK(count_ev(b, GT_EV_SV_INVALID) == 1 && count_ev(b, GT_EV_SV_VALID) == 1, "hold: one SV_INVALID / SV_VALID pair");
    unsigned long holds; int64_t held;
    gt_relay_hold_stats(b->r, &holds, &held);
    CHECK(holds == 1 && held >= 10 * MS && held <= 10 * MS + CYCLE_NS + TS, "hold: 1 hold of %.1f ms", held / 1e6);
    bench_free(b);

    /* the same gap without telling the relay: the broken window is judged as it is */
    b = bench_new(&s);
    run_for(b, 200 * MS);
    fault_start(b, 5.0 * s.pickup51_a, 1);
    run_for(b, (int64_t)(0.5 * want * 1e9));
    sv_gap(b, 40, 0);
    run_until(b, GT_EV_TRIP, 2 * SEC);
    printf("  hold: the same gap unflagged gave %d 51 dropouts\n", count_ev(b, GT_EV_DROPOUT));
    bench_free(b);
}

/* A gap at rest: no element events, RMS held at the last valid value. */
static void test_hold_at_rest(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    bench_t *b = bench_new(&s);
    run_for(b, 300 * MS);
    float before = b->st.ia_rms;
    int n0 = b->nlog;
    sv_gap(b, 13, 1);
    bench_step(b);
    CHECK(!b->st.valid && b->st.ia_rms == before, "hold at rest: status invalid, RMS held (%.1f, was %.1f)", b->st.ia_rms, before);
    run_for(b, 200 * MS);
    CHECK(b->st.valid && fabs(b->st.ia_rms - 200.0) < 2.0, "hold at rest: valid again, %.1f A", b->st.ia_rms);
    int other = 0;
    for (int k = n0; k < b->nlog; k++)
        if (b->log[k].type != GT_EV_SV_INVALID && b->log[k].type != GT_EV_SV_VALID) other++;
    CHECK(other == 0, "hold at rest: %d element events", other);
    /* a second hold within a second is counted but not reported */
    sv_gap(b, 5, 1);
    run_for(b, 100 * MS);
    unsigned long holds;
    gt_relay_hold_stats(b->r, &holds, NULL);
    CHECK(holds == 2 && count_ev(b, GT_EV_SV_INVALID) == 1, "hold: rate limit, %lu holds, %d reported",
          holds, count_ev(b, GT_EV_SV_INVALID));
    bench_free(b);
}

/* 51 definite reset: a short dip keeps the timing, a long one restarts it. */
static void test_51_reset_time(void)
{
    gt_settings_t s;
    gt_settings_default(&s);
    s.en50 = 0; s.en79 = 0;
    CHECK(s.reset51_ns == 40 * MS, "default 51 reset time 40 ms");
    double want = gt_iec_time_s(GT_CURVE_SI, s.tms, 5.0);
    for (int inst = 0; inst < 2; inst++) {
        s.reset51_ns = inst ? 0 : 40 * MS;
        bench_t *b = bench_new(&s);
        run_for(b, 200 * MS);
        fault_start(b, 5.0 * s.pickup51_a, 1);
        int64_t t0 = b->fault_t;
        run_for(b, (int64_t)(0.6 * want * 1e9));
        b->fault_on = 0;
        run_for(b, 15 * MS);                             /* dip: dropout, then back */
        b->fault_on = 1;
        const gt_event_t *e = run_until(b, GT_EV_TRIP, 2 * SEC);
        CHECK(e != NULL, "51 reset time %lld ms: no trip", (long long)(s.reset51_ns / MS));
        if (e) {
            double got = (double)(e->t_ns - t0) * 1e-9;
            printf("  51 reset %2lld ms: 15 ms dip at 60%% of the curve, trip after %.3f s (curve %.3f s)\n",
                   (long long)(s.reset51_ns / MS), got, want);
            if (!inst) CHECK(got < want + 0.060, "definite reset kept the timing: %.3f s", got);
            else CHECK(got > 1.5 * want, "instantaneous reset restarted the timing: %.3f s", got);
        }
        CHECK(count_ev(b, GT_EV_DROPOUT) >= 1, "the dip dropped 51 out");
        bench_free(b);
    }
    s.reset51_ns = -1;
    CHECK(gt_settings_validate(&s, NULL, 0) != 0, "negative reset time rejected");
}

int main(void)
{
    printf("test_relay\n");
    test_iec_formula();
    test_settings_validate();
    test_defaults_documented();
    test_50_fast();
    test_50_definite_time();
    test_51_curves();
    test_no_trip_below_pickup();
    test_load_steps_quiet();
    test_51_reset();
    test_inrush_block();
    test_inrush_event_gating();
    test_trip_latch();
    test_breaker_failure();
    test_79_temporary();
    test_79_permanent();
    test_79_variants();
    test_event_capacity();
    test_hold_51_gap();
    test_hold_at_rest();
    test_51_reset_time();
    printf("test_relay: %d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
