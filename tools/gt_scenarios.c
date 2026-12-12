/*
 * gt_scenarios: runs the GridTrip scenario suite, closed loop grid -> relay -> grid.
 *
 *   gt_scenarios [--coord] [--out FILE] [--only ID] [--list]
 *
 * --coord runs the two relay coordination suite instead (gt_coord_run.h).
 *
 * For each scenario (tests/scenarios/gt_suite.h):
 *  1. Label. The expected outcome comes from physics and design intent, not from
 *     the relay code. The feeder model is run alone (no relay, breakers closed,
 *     no noise) and its own network solution gives the steady state symmetrical
 *     fault current at the CT. That current is placed in a band against the
 *     default pickups of gt_settings_default(): above 1.1 x pickup50 -> 50,
 *     between 1.1 x pickup51 and 0.9 x pickup50 -> 51, below 0.9 x pickup51 ->
 *     not seen by phase overcurrent. Anything within +-10 % of a pickup is
 *     AMBIGUOUS and reported separately instead of guessed. Inrush cases are
 *     labelled from an independent one cycle DFT of the model current (computed
 *     here, not by the relay's phasor code). The band then maps to a label by
 *     design intent: jammed breaker -> BF_UPSTREAM, 79 off -> TRIP_50/TRIP_51,
 *     temporary -> RECLOSE_OK, permanent -> LOCKOUT, inrush with the block on ->
 *     INRUSH_BLOCKED, load below pickup -> NO_TRIP.
 *  2. Run. Each sample: gt_grid_step -> gt_relay_step -> gt_grid_cmd, with the
 *     default CT noise (seeded from the scenario id, so runs are repeatable).
 *  3. Judge. The observed outcome is derived from the relay's events and the
 *     final state of the breakers and currents, then compared with the label.
 *
 * Output: one JSON object per line per scenario, then one summary line.
 * All *_ns times are on the model clock (absolute, -1 if it never happened);
 * op_ms is trip command minus fault inception.
 * POSIX/C11 only, so the same file builds for QNX.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "grid.h"
#include "relay.h"
#include "../tests/scenarios/gt_suite.h"

#define MARGIN 0.10
#define PI_D 3.14159265358979323846
#define EV_CAP 32
#define MAX_ELS 8

typedef struct {
    gt_expect_t expect;
    int    el;            /* expected first trip element: 50, 51, 0 */
    double i_fault_a;     /* steady max phase RMS at the CT with the (last) fault on, -1 if none */
    double t51_iec_s;     /* IEC curve operate time at i_fault_a, informative, -1 if n/a */
    double inr_fund_max;  /* inrush cases: max fundamental RMS seen, -1 if n/a */
    double inr_h2_min;    /* inrush cases: min |I2|/|I1| while fundamental >= 0.9 x pickup51 */
    int64_t dur_ns;
    char   note[160];
} label_t;

typedef struct {
    int64_t t_fault, trip_cmd, brk_open, cleared, reclose;
    int    trips, els[MAX_ELS], n_els;
    int    lockout, bf, reclaim_ok, inrush_blocks;
    int    own_closed_end, up_closed_end;
    double final_rms;
    char   outcome[24];
    int    pass;          /* 1 pass, 0 fail, -1 not judged (AMBIGUOUS) */
    char   why[200];
} result_t;

/* ---------------------------------------------------------------- helpers */

/* IEC 60255-151 standard curves, written here independently of relay.c. */
static double iec_s(gt_curve_t c, double tms, double m)
{
    double k, a;
    switch (c) {
    case GT_CURVE_SI:  k = 0.14;  a = 0.02; break;
    case GT_CURVE_VI:  k = 13.5;  a = 1.0;  break;
    case GT_CURVE_EI:  k = 80.0;  a = 2.0;  break;
    case GT_CURVE_LTI: k = 120.0; a = 1.0;  break;
    default: return INFINITY;
    }
    if (!(m > 1.0)) return INFINITY;
    return tms * k / (pow(m, a) - 1.0);
}

static uint32_t seed_of(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h ? h : 1u;
}

static void settings_for(const gt_scn_t *x, gt_settings_t *s)
{
    gt_settings_default(s);
    if (x->no79) s->en79 = 0;
    if (x->no_inrush) s->en_inrush = 0;
}

static double load_amps(double mva, double kv) { return mva * 1e6 / (sqrt(3.0) * kv * 1e3); }

/* Load the feeder ends the scenario with. */
static double final_load_mva(const gt_scn_t *x, const gt_grid_cfg_t *c)
{
    double m = c->load_mva;
    for (int i = 0; i < x->n_act; i++)
        if (x->act[i].kind == GT_ACT_LOAD) m = x->act[i].load_mva;
    return m;
}

static void apply_action(gt_grid_t *g, const gt_action_t *a, int64_t t)
{
    switch (a->kind) {
    case GT_ACT_FAULT:  gt_grid_apply_fault(g, t, &a->f); break;
    case GT_ACT_INRUSH: gt_grid_energise_transformer(g, t, a->peak_a, a->tau_s, a->h2); break;
    case GT_ACT_LOAD:   gt_grid_set_load(g, a->load_mva); break;
    case GT_ACT_JAM:    gt_grid_jam_breaker(g, 1); break;
    }
}

/* ------------------------------------------------------- labelling (physics) */

/* Steady state current at the CT once fault action k has incepted (actions before it
 * applied in time order, grid only, breakers closed, no noise). */
static double steady_fault_current(gt_grid_t *g, const gt_scn_t *x, int k)
{
    gt_grid_cfg_t c;
    gt_grid_cfg_default(&c);
    c.noise_a = 0.0;
    gt_grid_init(g, &c, 1);
    int done[GT_SCN_MAX_ACT] = {0};
    int64_t before = -1;
    for (int64_t n = 0; n < 400000; n++) {          /* bounded: 100 s */
        int64_t t = n * GT_TS_NS;
        for (int i = 0; i <= k; i++)
            if (!done[i] && x->act[i].t_ns <= t && x->act[i].kind != GT_ACT_INRUSH) {
                apply_action(g, &x->act[i], t);
                done[i] = 1;
                if (i == k) before = gt_grid_fault_inception_ns(g);
            }
        float ia[3];
        gt_grid_step(g, t, ia, NULL, NULL);
        if (done[k] && gt_grid_fault_inception_ns(g) != before && gt_grid_fault_active(g)) break;
    }
    double r[3];
    gt_grid_steady_rms(g, r);
    return fmax(r[0], fmax(r[1], r[2]));
}

/* Steady state current at the CT after all load actions, no fault. */
static double steady_load_current(gt_grid_t *g, const gt_scn_t *x)
{
    gt_grid_cfg_t c;
    gt_grid_cfg_default(&c);
    c.noise_a = 0.0;
    gt_grid_init(g, &c, 1);
    gt_grid_set_load(g, final_load_mva(x, &c));
    double r[3];
    gt_grid_steady_rms(g, r);
    return fmax(r[0], fmax(r[1], r[2]));
}

/* Independent one cycle DFT of the model current for inrush cases (grid only). */
static void inrush_profile(gt_grid_t *g, const gt_scn_t *x, double p51, int64_t dur,
                           double *fund_max, double *h2_min)
{
    gt_grid_cfg_t c;
    gt_grid_cfg_default(&c);
    c.noise_a = 0.0;
    gt_grid_init(g, &c, 1);
    static double cs1[GT_SPC], sn1[GT_SPC], cs2[GT_SPC], sn2[GT_SPC];
    for (int k = 0; k < GT_SPC; k++) {
        double a = 2.0 * PI_D * k / GT_SPC;
        cs1[k] = cos(a); sn1[k] = sin(a); cs2[k] = cos(2 * a); sn2[k] = sin(2 * a);
    }
    float ring[3][GT_SPC];
    int done[GT_SCN_MAX_ACT] = {0};
    *fund_max = 0.0;
    *h2_min = INFINITY;
    for (int64_t n = 0; n * GT_TS_NS <= dur; n++) {
        int64_t t = n * GT_TS_NS;
        for (int i = 0; i < x->n_act; i++)
            if (!done[i] && x->act[i].t_ns <= t) { apply_action(g, &x->act[i], t); done[i] = 1; }
        float ia[3];
        gt_grid_step(g, t, ia, NULL, NULL);
        int slot = (int)(n % GT_SPC);
        for (int p = 0; p < 3; p++) ring[p][slot] = ia[p];
        if (n < GT_SPC) continue;
        for (int p = 0; p < 3; p++) {
            double r1 = 0, i1 = 0, r2 = 0, i2 = 0;
            for (int k = 0; k < GT_SPC; k++) {
                double v = ring[p][(slot + 1 + k) % GT_SPC];
                r1 += v * cs1[k]; i1 += v * sn1[k]; r2 += v * cs2[k]; i2 += v * sn2[k];
            }
            double f1 = sqrt(2.0) / GT_SPC * hypot(r1, i1), f2 = sqrt(2.0) / GT_SPC * hypot(r2, i2);
            if (f1 > *fund_max) *fund_max = f1;
            if (f1 >= (1.0 - MARGIN) * p51 && f2 / f1 < *h2_min) *h2_min = f2 / f1;
        }
    }
}

/* Band of a steady current against the pickups: 50, 51, 0 (below), -1 ambiguous. */
static int band(const gt_settings_t *s, double i, char *why, size_t wl)
{
    if (s->en50 && i > (1.0 + MARGIN) * s->pickup50_a) {
        if (s->delay50_ns <= 0 || !s->en51) return 50;
        double t50 = s->delay50_ns * 1e-9, t51 = iec_s(s->curve, s->tms, i / s->pickup51_a);
        if (t50 < (1.0 - MARGIN) * t51) return 50;
        if (t51 < (1.0 - MARGIN) * t50) return 51;
        snprintf(why, wl, "50 delay and 51 curve time within 10%% at %.0f A", i);
        return -1;
    }
    if (s->en50 && i >= (1.0 - MARGIN) * s->pickup50_a) {
        snprintf(why, wl, "%.0f A is within 10%% of the 50 pickup %.0f A", i, s->pickup50_a);
        return -1;
    }
    if (s->en51 && i > (1.0 + MARGIN) * s->pickup51_a) return 51;
    if (s->en51 && i >= (1.0 - MARGIN) * s->pickup51_a) {
        snprintf(why, wl, "%.0f A is within 10%% of the 51 pickup %.0f A", i, s->pickup51_a);
        return -1;
    }
    if (!s->en51 && s->en50 && i < (1.0 - MARGIN) * s->pickup50_a) return 0;
    return 0;
}

static double op_time_s(const gt_settings_t *s, int el, double i)
{
    if (el == 51) return 1.5 * iec_s(s->curve, s->tms, i / s->pickup51_a) + 0.2;
    if (el == 50) return s->delay50_ns * 1e-9 + 0.2;
    return 0.0;
}

static void classify(gt_grid_t *g, const gt_scn_t *x, label_t *L)
{
    gt_settings_t s;
    settings_for(x, &s);
    gt_grid_cfg_t c;
    gt_grid_cfg_default(&c);
    memset(L, 0, sizeof(*L));
    L->i_fault_a = -1; L->t51_iec_s = -1; L->inr_fund_max = -1; L->inr_h2_min = -1;

    int last_fault = -1, jam = 0, has_inrush = 0, n_faults = 0, last_perm = 1;
    int64_t t_last = 0;
    double tau = 0.0;
    for (int i = 0; i < x->n_act; i++) {
        const gt_action_t *a = &x->act[i];
        if (a->t_ns > t_last) t_last = a->t_ns;
        if (a->kind == GT_ACT_FAULT) { last_fault = i; n_faults++; last_perm = a->f.permanent; }
        if (a->kind == GT_ACT_JAM) jam = 1;
        if (a->kind == GT_ACT_INRUSH) { has_inrush = 1; if (a->tau_s > tau) tau = a->tau_s; }
    }
    double dead_sum = 0.0;
    for (int k = 0; k < s.shots && k < GT_79_MAX_SHOTS; k++) dead_sum += s.dead_ns[k] * 1e-9;
    double t_close = c.brk_close_ns * 1e-9, t_open = c.brk_open_ns * 1e-9;

    if (n_faults > 0) {
        /* every fault must be clearly inside a band; the label follows the last one */
        int b = 0;
        for (int i = 0; i < x->n_act; i++) {
            if (x->act[i].kind != GT_ACT_FAULT) continue;
            double I = steady_fault_current(g, x, i);
            char why[120] = "";
            int bi = band(&s, I, why, sizeof why);
            if (i == last_fault) { b = bi; L->i_fault_a = I; }
            if (bi < 0) { b = -1; snprintf(L->note, sizeof L->note, "%s", why); break; }
            if (x->fixed_expect >= 0 && bi == 0) {
                b = -1;
                snprintf(L->note, sizeof L->note, "hand label needs a trip but %.0f A is below the 51 pickup", I);
                break;
            }
        }
        if (L->i_fault_a > 0 && s.en51) {
            double t = iec_s(s.curve, s.tms, L->i_fault_a / s.pickup51_a);
            L->t51_iec_s = isfinite(t) ? t : -1;
        }
        if (b < 0) {
            L->expect = GT_X_AMBIGUOUS;
        } else if (x->fixed_expect >= 0) {
            L->expect = (gt_expect_t)x->fixed_expect;
            /* outcome is hand written; the element follows the physics band of
             * the last fault unless the scenario pins it */
            L->el = x->fixed_el ? x->fixed_el : b;
            snprintf(L->note, sizeof L->note, "hand written outcome, element from the fault band");
        } else if (b == 0) {
            L->expect = GT_X_NO_TRIP;
            snprintf(L->note, sizeof L->note, "%.0f A is below the 51 pickup: not visible to phase overcurrent by design", L->i_fault_a);
        } else {
            L->el = b;
            if (jam && s.en50bf) L->expect = GT_X_BF_UPSTREAM;
            else if (!s.en79) L->expect = b == 50 ? GT_X_TRIP_50 : GT_X_TRIP_51;
            else L->expect = last_perm ? GT_X_LOCKOUT : GT_X_RECLOSE_OK;
        }
        double top = op_time_s(&s, L->el ? L->el : 51, L->i_fault_a > 0 ? L->i_fault_a : s.pickup51_a * 1.1);
        if (!isfinite(top) || top > 30.0) top = 30.0;
        double d;
        switch (L->expect) {
        case GT_X_NO_TRIP:     d = 3.0; break;
        case GT_X_TRIP_50: case GT_X_TRIP_51: d = top + 1.0; break;
        case GT_X_RECLOSE_OK:  d = n_faults * (top + t_open + 0.3) + dead_sum + t_close + s.reclaim_ns * 1e-9 + 1.0; break;
        case GT_X_BF_UPSTREAM: d = top + s.bf_time_ns * 1e-9 + t_open + 1.0; break;
        case GT_X_LOCKOUT:     d = (s.shots + 1) * (top + t_open + t_close + 0.3) + dead_sum + 1.0; break;
        default:               /* AMBIGUOUS: long enough to see any of the outcomes play out */
                               d = (s.shots + 1) * (top + t_open + t_close + 0.3) + dead_sum + s.reclaim_ns * 1e-9 + s.bf_time_ns * 1e-9 + 1.0; break;
        }
        L->dur_ns = t_last + (int64_t)(d * 1e9);
        return;
    }

    if (has_inrush) {
        int64_t dur = t_last + (int64_t)(fmax(3.0, 6.0 * tau) * 1e9);
        inrush_profile(g, x, s.pickup51_a, dur, &L->inr_fund_max, &L->inr_h2_min);
        double fm = L->inr_fund_max, hm = L->inr_h2_min;
        L->dur_ns = dur;
        if (fm < (1.0 - MARGIN) * s.pickup51_a) {
            L->expect = GT_X_NO_TRIP;
            snprintf(L->note, sizeof L->note, "inrush fundamental peaks at %.0f A, below the 51 pickup", fm);
        } else if (s.en_inrush) {
            if (hm >= (1.0 + MARGIN) * s.h2_ratio) {
                L->expect = GT_X_INRUSH_BLOCKED;
                snprintf(L->note, sizeof L->note, "fundamental up to %.0f A, 2nd harmonic never below %.0f%%", fm, hm * 100);
            } else {
                L->expect = GT_X_AMBIGUOUS;
                snprintf(L->note, sizeof L->note, "2nd harmonic falls to %.1f%% while above pickup (setting %.0f%%)", hm * 100, s.h2_ratio * 100);
            }
        } else if (s.en50 && fm > (1.0 + MARGIN) * s.pickup50_a && !s.en79) {
            L->expect = GT_X_TRIP_50; L->el = 50;
            snprintf(L->note, sizeof L->note, "block off: inrush fundamental %.0f A exceeds the 50 pickup", fm);
        } else {
            L->expect = GT_X_AMBIGUOUS;
            snprintf(L->note, sizeof L->note, "block off and inrush fundamental %.0f A not clearly above the 50 pickup", fm);
        }
        return;
    }

    /* load steps only */
    double I = steady_load_current(g, x);
    char why[120] = "";
    int b = band(&s, I, why, sizeof why);
    L->i_fault_a = -1;
    L->dur_ns = t_last + 3000000000LL;
    if (b == 0) {
        L->expect = GT_X_NO_TRIP;
        snprintf(L->note, sizeof L->note, "load current %.0f A stays below the 51 pickup", I);
    } else {
        L->expect = GT_X_AMBIGUOUS;
        snprintf(L->note, sizeof L->note, "load current %.0f A is not clearly below pickup", I);
    }
}

/* ------------------------------------------------------------ closed loop */

static int el_num(gt_element_t e)
{
    switch (e) {
    case GT_EL_50: return 50;
    case GT_EL_51: return 51;
    case GT_EL_BF: return 1;
    case GT_EL_79: return 79;
    default: return 0;
    }
}

static void run(gt_grid_t *g, gt_relay_t *r, const gt_scn_t *x, const label_t *L, result_t *R)
{
    gt_settings_t s;
    settings_for(x, &s);
    gt_grid_cfg_t c;
    gt_grid_cfg_default(&c);
    gt_grid_init(g, &c, seed_of(x->id));
    gt_relay_init(r, &s);

    memset(R, 0, sizeof(*R));
    R->t_fault = R->trip_cmd = R->brk_open = R->cleared = R->reclose = -1;
    int done[GT_SCN_MAX_ACT] = {0};
    float last[GT_SPC][3];
    memset(last, 0, sizeof last);
    gt_event_t ev[EV_CAP];
    gt_status_t st;
    int prev_trip = 0;
    int64_t n = 0;

    for (; n * GT_TS_NS <= L->dur_ns; n++) {
        int64_t t = n * GT_TS_NS;
        for (int i = 0; i < x->n_act; i++)
            if (!done[i] && x->act[i].t_ns <= t) { apply_action(g, &x->act[i], t); done[i] = 1; }
        float ia[3];
        int own, up;
        gt_grid_step(g, t, ia, &own, &up);
        if (R->t_fault < 0) R->t_fault = gt_grid_fault_inception_ns(g);
        int ne = gt_relay_step(r, t, ia, own, &st, ev, EV_CAP);
        gt_grid_cmd(g, t, st.cmd.trip, st.cmd.close, st.cmd.bf_trip);
        memcpy(last[n % GT_SPC], ia, sizeof ia);

        if (st.cmd.trip && !prev_trip && R->trip_cmd < 0) R->trip_cmd = t;
        prev_trip = st.cmd.trip;
        for (int k = 0; k < ne; k++) {
            switch (ev[k].type) {
            case GT_EV_TRIP:
                R->trips++;
                if (R->n_els < MAX_ELS) R->els[R->n_els++] = el_num(ev[k].element);
                if (R->trip_cmd < 0) R->trip_cmd = ev[k].t_ns;
                break;
            case GT_EV_BREAKER_OPEN:  if (R->brk_open < 0) R->brk_open = ev[k].t_ns; break;
            case GT_EV_FAULT_CLEARED: if (R->cleared < 0) R->cleared = ev[k].t_ns; break;
            case GT_EV_RECLOSE:       if (R->reclose < 0) R->reclose = ev[k].t_ns; break;
            case GT_EV_RECLAIM_OK:    R->reclaim_ok = 1; break;
            case GT_EV_LOCKOUT:       R->lockout = 1; break;
            case GT_EV_BF_TRIP:       R->bf = 1; break;
            case GT_EV_INRUSH_BLOCK:  R->inrush_blocks++; break;
            default: break;
            }
        }
        R->own_closed_end = own;
        R->up_closed_end = up;
    }
    double m = 0.0;
    for (int p = 0; p < 3; p++) {
        double acc = 0.0;
        for (int k = 0; k < GT_SPC; k++) acc += (double)last[k][p] * last[k][p];
        m = fmax(m, sqrt(acc / GT_SPC));
    }
    R->final_rms = m;

    /* observed outcome */
    int first_el = R->n_els ? R->els[0] : 0;
    if (R->bf) snprintf(R->outcome, sizeof R->outcome, "BF_UPSTREAM");
    else if (R->lockout) snprintf(R->outcome, sizeof R->outcome, "LOCKOUT");
    else if (R->trips && R->reclaim_ok && R->own_closed_end) snprintf(R->outcome, sizeof R->outcome, "RECLOSE_OK");
    else if (R->trips) snprintf(R->outcome, sizeof R->outcome, "TRIP_%d", first_el);
    else if (R->inrush_blocks) snprintf(R->outcome, sizeof R->outcome, "INRUSH_BLOCKED");
    else snprintf(R->outcome, sizeof R->outcome, "NO_TRIP");

    if (L->expect == GT_X_AMBIGUOUS) { R->pass = -1; return; }
    R->pass = 1;
    const char *exp = gt_expect_names[L->expect];
    double iload = load_amps(final_load_mva(x, &c), c.v_ll_kv);
#define FAILIF(cond, ...) do { if (R->pass && (cond)) { R->pass = 0; snprintf(R->why, sizeof R->why, __VA_ARGS__); } } while (0)
    FAILIF(strcmp(R->outcome, exp) != 0, "expected %s, got %s", exp, R->outcome);
    if (L->el) FAILIF(first_el != L->el, "first trip by element %d, expected %d", first_el, L->el);
    switch (L->expect) {
    case GT_X_NO_TRIP:
    case GT_X_INRUSH_BLOCKED:
        FAILIF(R->trip_cmd >= 0, "a trip was commanded");
        FAILIF(L->expect == GT_X_INRUSH_BLOCKED && R->inrush_blocks == 0, "no inrush block reported");
        break;
    case GT_X_TRIP_50:
    case GT_X_TRIP_51:
        FAILIF(R->own_closed_end, "own breaker closed at the end");
        FAILIF(R->cleared < 0, "fault cleared never reported");
        FAILIF(R->final_rms > 5.0, "current still %.1f A at the end", R->final_rms);
        break;
    case GT_X_RECLOSE_OK:
        FAILIF(fabs(R->final_rms - iload) > 0.1 * iload, "supply not restored: %.1f A at the end, load %.1f A", R->final_rms, iload);
        break;
    case GT_X_LOCKOUT:
        FAILIF(R->own_closed_end, "own breaker closed at the end");
        FAILIF(R->trips != s.shots + 1, "%d trips, expected %d (shots + 1)", R->trips, s.shots + 1);
        FAILIF(R->final_rms > 5.0, "current still %.1f A at the end", R->final_rms);
        break;
    case GT_X_BF_UPSTREAM:
        FAILIF(R->up_closed_end, "upstream breaker closed at the end");
        FAILIF(R->final_rms > 5.0, "current still %.1f A at the end", R->final_rms);
        break;
    default: break;
    }
#undef FAILIF
}

/* ---------------------------------------------------------------- output */

static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { fputc('\\', f); fputc(ch, f); }
        else if (ch < 0x20) fprintf(f, "\\u%04x", ch);
        else fputc(ch, f);
    }
    fputc('"', f);
}

static void json_num(FILE *f, double v, const char *fmt)
{
    if (v < 0 || !isfinite(v)) fputs("null", f);
    else fprintf(f, fmt, v);
}

static void emit(FILE *f, const gt_scn_t *x, const label_t *L, const result_t *R)
{
    fputs("{\"id\":", f); json_str(f, x->id);
    fputs(",\"description\":", f); json_str(f, x->desc);
    fputs(",\"expect\":", f); json_str(f, gt_expect_names[L->expect]);
    if (L->el) fprintf(f, ",\"expect_element\":\"%d\"", L->el); else fputs(",\"expect_element\":null", f);
    fputs(",\"outcome\":", f); json_str(f, R->outcome);
    fprintf(f, ",\"pass\":%s", R->pass < 0 ? "null" : (R->pass ? "true" : "false"));
    fputs(",\"i_fault_a\":", f); json_num(f, L->i_fault_a, "%.1f");
    fprintf(f, ",\"t_fault_ns\":%lld,\"trip_cmd_ns\":%lld,\"brk_open_ns\":%lld,\"cleared_ns\":%lld,\"reclose_ns\":%lld",
            (long long)R->t_fault, (long long)R->trip_cmd, (long long)R->brk_open, (long long)R->cleared, (long long)R->reclose);
    fputs(",\"op_ms\":", f);
    json_num(f, (R->t_fault >= 0 && R->trip_cmd >= 0) ? (R->trip_cmd - R->t_fault) * 1e-6 : -1, "%.2f");
    fputs(",\"t51_iec_ms\":", f); json_num(f, L->t51_iec_s >= 0 ? L->t51_iec_s * 1e3 : -1, "%.1f");
    fprintf(f, ",\"lockout\":%s,\"bf\":%s,\"trips\":%d,\"elements\":[", R->lockout ? "true" : "false", R->bf ? "true" : "false", R->trips);
    for (int i = 0; i < R->n_els; i++) fprintf(f, "%s\"%d\"", i ? "," : "", R->els[i]);
    fprintf(f, "],\"inrush_blocks\":%d,\"final_rms_a\":%.1f", R->inrush_blocks, R->final_rms);
    if (L->inr_fund_max >= 0) {
        fputs(",\"inrush_fund_max_a\":", f); json_num(f, L->inr_fund_max, "%.1f");
        fputs(",\"inrush_h2_min\":", f); json_num(f, L->inr_h2_min, "%.3f");
    }
    fputs(",\"note\":", f); json_str(f, L->note);
    fputs(",\"why\":", f); json_str(f, R->why);
    fputs("}\n", f);
}

static void usage(void)
{
    fprintf(stderr, "usage: gt_scenarios [--coord] [--out FILE] [--only ID] [--list]\n");
}

#include "gt_coord_run.h"

static gt_scn_t suite[GT_SCN_MAX];

int main(int argc, char **argv)
{
    const char *out_path = NULL, *only = NULL;
    int list = 0, coord = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc) out_path = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--list")) list = 1;
        else if (!strcmp(argv[i], "--coord")) coord = 1;
        else { usage(); return 2; }
    }
    FILE *out = stdout;
    if (out_path && !(out = fopen(out_path, "w"))) {
        fprintf(stderr, "Could not open %s for writing.\n", out_path);
        return 2;
    }
    if (coord) {
        int rc = coord_main(out, only, list);
        if (out != stdout) fclose(out);
        return rc;
    }
    gt_grid_t *g = malloc(gt_grid_size());
    gt_relay_t *r = malloc(gt_relay_size());
    if (!g || !r) { fprintf(stderr, "Not enough memory.\n"); return 2; }

    int n = gt_suite_build(suite, GT_SCN_MAX);
    int tot[GT_X_COUNT] = {0}, ok[GT_X_COUNT] = {0};
    int ran = 0, passed = 0, failed = 0, amb = 0;
    clock_t c0 = clock();

    for (int i = 0; i < n; i++) {
        const gt_scn_t *x = &suite[i];
        if (only && strcmp(only, x->id) != 0) continue;
        label_t L;
        classify(g, x, &L);
        if (list) {
            fprintf(out, "%-28s %-15s %s%s%s\n", x->id, gt_expect_names[L.expect], x->desc,
                    L.note[0] ? "  | " : "", L.note);
            tot[L.expect]++;
            ran++;
            continue;
        }
        result_t R;
        run(g, r, x, &L, &R);
        emit(out, x, &L, &R);
        fflush(out);
        ran++;
        tot[L.expect]++;
        if (R.pass < 0) amb++;
        else if (R.pass) { passed++; ok[L.expect]++; }
        else {
            failed++;
            fprintf(stderr, "FAIL %-28s %s\n", x->id, R.why);
        }
    }
    double wall = (double)(clock() - c0) / CLOCKS_PER_SEC;

    if (only && ran == 0) {
        fprintf(stderr, "No scenario has the id %s. Use --list to see them.\n", only);
        return 2;
    }
    if (!list) {
        fprintf(out, "{\"summary\":true,\"total\":%d,\"pass\":%d,\"fail\":%d,\"ambiguous\":%d,\"cpu_s\":%.2f,\"by_label\":{",
                ran, passed, failed, amb, wall);
        int first = 1;
        for (int k = 0; k < GT_X_COUNT; k++) {
            if (!tot[k]) continue;
            fprintf(out, "%s\"%s\":{\"n\":%d,\"pass\":%d}", first ? "" : ",", gt_expect_names[k], tot[k],
                    k == GT_X_AMBIGUOUS ? 0 : ok[k]);
            first = 0;
        }
        fputs("}}\n", out);
    }
    fprintf(stderr, "%d scenarios: %d pass, %d fail, %d ambiguous (not judged)\n", ran, passed, failed, amb);
    for (int k = 0; k < GT_X_COUNT; k++) {
        if (!tot[k]) continue;
        if (list || k == GT_X_AMBIGUOUS) fprintf(stderr, "  %-15s %3d\n", gt_expect_names[k], tot[k]);
        else fprintf(stderr, "  %-15s %3d  pass %d\n", gt_expect_names[k], tot[k], ok[k]);
    }
    if (out != stdout) fclose(out);
    free(g);
    free(r);
    return failed ? 1 : 0;
}
