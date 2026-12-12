/*
 * gt_scenarios --coord: runs the coordination suite (tests/scenarios/gt_coord_suite.h)
 * closed loop, grid -> R1 and R2 -> Q1 and Q2 -> grid. Included by gt_scenarios.c
 * (one translation unit); uses its iec_s(), band() and seed_of().
 *
 * 1. Label, from physics and the grading rule, never from the relay code:
 *    the feeder model alone (no relays, breakers closed, no noise) gives the
 *    steady state fault current at CT1 (I1) and CT2 (I2). The side of Q2 the
 *    fault is on decides which breaker must clear it (the one nearest the
 *    fault on the source side). The currents are put in the +-10 % pickup
 *    bands of each relay's own settings (band(), as in the main suite):
 *      fault beyond Q2, NORMAL       TRIP_R2_ONLY  if R2 sees it (I2 in a trip band)
 *      fault beyond Q2, Q2_JAMMED or R2_OUT
 *                                    R1_BACKUP     if R1 sees it (I1 in a trip band)
 *      fault before Q2               TRIP_R1_ONLY  if R1 sees it
 *      not seen by the relay that must clear it: NO_TRIP; inside a +-10 %
 *      band of a pickup that decides the outcome: AMBIGUOUS (not judged).
 *    The grading rule adds, for every R1_BACKUP case with R2 in service
 *    (Q2_JAMMED): R1 must operate at least GT_COORD_MARGIN_NS after R2.
 *    The margin the IEC curves predict (independent formula, iec_s) is
 *    printed next to the measured one.
 * 2. Run with CT noise seeded from the case id; R2's 50BF (off in the graded
 *    settings) would open Q1.
 * 3. Judge from events and the final state:
 *      TRIP_R2_ONLY  R2 tripped, R1 never did, Q2 open and Q1 closed at the
 *                    end, CT2 dead, CT1 carrying the tap load (within 10 % of
 *                    the model's own tap current with Q2 open)
 *      TRIP_R1_ONLY  R1 tripped, R2 never did, Q1 open, CT1 dead
 *      R1_BACKUP     R1 tripped after R2 (or with R2 out), Q1 open, CT1 dead;
 *                    with Q2 jammed the measured margin R1 - R2 >= 0.3 s
 *    Operate time = trip command minus fault inception, model clock.
 */
#ifndef GT_COORD_RUN_H
#define GT_COORD_RUN_H

#include "coord.h"
#include "../tests/scenarios/gt_coord_suite.h"

typedef enum { CX_R2_ONLY, CX_R1_ONLY, CX_R1_BACKUP, CX_NO_TRIP, CX_AMBIGUOUS, CX_COUNT } cx_t;
static const char *const cx_names[CX_COUNT] = { "TRIP_R2_ONLY", "TRIP_R1_ONLY", "R1_BACKUP", "NO_TRIP", "AMBIGUOUS" };

typedef struct {
    cx_t   expect;
    int    section;            /* 1 before Q2, 2 beyond */
    int    el1, el2;           /* expected element of R1 / R2 where clear: 50, 51, 0 = not judged */
    double i1, i2;             /* steady state fault current at CT1, CT2 (max phase) */
    double t1_s, t2_s;         /* IEC/high set operate time predicted from the settings, -1 n/a */
    double pred_margin_s;      /* t1 - t2 for faults beyond Q2, -1 n/a */
    double i_tap;              /* steady tap current with Q2 open, no fault */
    int64_t dur_ns;
    char   note[160];
} clabel_t;

typedef struct {
    int64_t t_fault, r1_trip, r2_trip, q1_open, q2_open;
    int    r1_trips, r2_trips, r1_el, r2_el, r1_bf, r1_50_picked;
    int    q1_end, q2_end;
    double ct1_end, ct2_end;
    char   outcome[24];
    int    pass;
    char   why[200];
} cresult_t;

static void coord_cfg(gt_grid_cfg_t *c, int quiet)
{
    gt_grid_cfg_sectionalised(c);
    if (quiet) c->noise_a = 0.0;
}

/* steady state currents at CT1 and CT2 once the fault is on (grid alone) */
static void coord_fault_currents(gt_grid_t *g, const gt_fault_t *f, double *i1, double *i2)
{
    gt_grid_cfg_t c;
    coord_cfg(&c, 1);
    gt_grid_init(g, &c, 1);
    gt_grid_apply_fault(g, GT_T_EVENT_NS, f);
    for (int64_t n = 0; n < 4000 && !gt_grid_fault_active(g); n++) {
        float ia[3];
        gt_grid_step(g, GT_T_EVENT_NS + n * GT_TS_NS, ia, NULL, NULL);
    }
    double r1[3], r2[3];
    gt_grid_steady_rms(g, r1);
    gt_grid_steady_rms_q2(g, r2);
    *i1 = fmax(r1[0], fmax(r1[1], r1[2]));
    *i2 = fmax(r2[0], fmax(r2[1], r2[2]));
}

/* steady tap current with Q2 open and no fault (what CT1 must carry after Q2 clears) */
static double coord_tap_current(gt_grid_t *g)
{
    gt_grid_cfg_t c;
    coord_cfg(&c, 1);
    gt_grid_init(g, &c, 1);
    gt_grid_cmd_q2(g, 0, 1, 0);
    for (int64_t n = 0; n < 2000; n++) {
        float ia[3];
        gt_grid_step(g, n * GT_TS_NS, ia, NULL, NULL);
    }
    double r[3];
    gt_grid_steady_rms(g, r);
    return fmax(r[0], fmax(r[1], r[2]));
}

/* operate time a relay's settings give at current i (curve or high set), INFINITY if not seen */
static double coord_op_s(const gt_settings_t *s, double i)
{
    if (s->en50 && i > s->pickup50_a) return s->delay50_ns * 1e-9;
    if (s->en51) return iec_s(s->curve, s->tms, i / s->pickup51_a);
    return INFINITY;
}

/* Seen by a relay? 1 yes (el = 50 or 51, 0 when the current sits within 10 %
 * of the 50 pickup so only the element is uncertain), 0 below the 51 band,
 * -1 within 10 % of the 51 pickup (the outcome itself is uncertain). */
static int coord_seen(const gt_settings_t *s, double i, int *el, char *why, size_t wl)
{
    int b = band(s, i, why, wl);
    *el = b > 0 ? b : 0;
    if (b > 0) return 1;
    if (b == 0) return 0;
    if (s->en51 && i > (1.0 + MARGIN) * s->pickup51_a) return 1;   /* 50 or 51, either trips */
    return -1;
}

static void coord_classify(gt_grid_t *g, const gt_cscn_t *x, double i_tap, clabel_t *L)
{
    gt_settings_t s1, s2;
    gt_coord_settings_r1(&s1);
    gt_coord_settings_r2(&s2);
    gt_grid_cfg_t c;
    coord_cfg(&c, 1);
    memset(L, 0, sizeof(*L));
    L->t1_s = L->t2_s = L->pred_margin_s = -1;
    L->i_tap = i_tap;
    L->section = x->f.location >= c.sect_location ? 2 : 1;
    coord_fault_currents(g, &x->f, &L->i1, &L->i2);
    char w1[120] = "", w2[120] = "";
    int e1, e2;
    int b1 = coord_seen(&s1, L->i1, &e1, w1, sizeof w1), b2 = coord_seen(&s2, L->i2, &e2, w2, sizeof w2);
    double t1 = coord_op_s(&s1, L->i1), t2 = coord_op_s(&s2, L->i2);
    if (isfinite(t1)) L->t1_s = t1;
    if (isfinite(t2)) L->t2_s = t2;

    if (L->section == 2) {
        if (isfinite(t1) && isfinite(t2)) L->pred_margin_s = t1 - t2;
        if (x->var == GT_CV_NORMAL) {
            if (b2 < 0) { L->expect = CX_AMBIGUOUS; snprintf(L->note, sizeof L->note, "R2: %s", w2); }
            else if (b2 == 0) { L->expect = CX_NO_TRIP; snprintf(L->note, sizeof L->note, "%.0f A at CT2 is below R2's 51 pickup", L->i2); }
            else if (L->i1 >= (1.0 - MARGIN) * s1.pickup50_a && L->i1 <= (1.0 + MARGIN) * s1.pickup50_a) {
                L->expect = CX_AMBIGUOUS; snprintf(L->note, sizeof L->note, "R1: %s", w1);
            } else {
                L->expect = CX_R2_ONLY; L->el2 = e2;
                snprintf(L->note, sizeof L->note, "fault beyond Q2: R2 clears it, R1 must not trip%s", e2 ? "" : " (R2 element not judged: near its 50 pickup)");
            }
        } else {
            if (b1 < 0) { L->expect = CX_AMBIGUOUS; snprintf(L->note, sizeof L->note, "R1: %s", w1); }
            else if (b1 == 0) { L->expect = CX_NO_TRIP; snprintf(L->note, sizeof L->note, "%.0f A at CT1 is below R1's 51 pickup: no backup reach", L->i1); }
            else if (x->var == GT_CV_Q2_JAMMED && b2 <= 0) { L->expect = CX_AMBIGUOUS; snprintf(L->note, sizeof L->note, "R2 does not clearly see it: %s", w2[0] ? w2 : "below pickup"); }
            else {
                L->expect = CX_R1_BACKUP; L->el1 = e1;
                snprintf(L->note, sizeof L->note, x->var == GT_CV_Q2_JAMMED ? "Q2 jammed: R1 backs up at least 0.3 s after R2" :
                                                                            "R2 out of service: R1 backs up on its own curve");
            }
        }
    } else {
        if (b1 < 0) { L->expect = CX_AMBIGUOUS; snprintf(L->note, sizeof L->note, "R1: %s", w1); }
        else if (b1 == 0) { L->expect = CX_NO_TRIP; snprintf(L->note, sizeof L->note, "%.0f A at CT1 is below R1's 51 pickup", L->i1); }
        else if (b2 != 0) { L->expect = CX_AMBIGUOUS; snprintf(L->note, sizeof L->note, "CT2 carries %.0f A for a fault before Q2", L->i2); }
        else { L->expect = CX_R1_ONLY; L->el1 = e1; snprintf(L->note, sizeof L->note, "fault before Q2: only R1 sees fault current%s", e1 ? "" : " (element not judged: near the 50 pickup)"); }
    }
    /* long enough for R1 to have tripped if it was going to */
    double t = isfinite(t1) ? t1 : 0.0;
    if (isfinite(t2) && t2 > t) t = t2;
    double d = 1.5 * t + 1.0;
    if (d > 30.0) d = 30.0;
    L->dur_ns = GT_T_EVENT_NS + (int64_t)(d * 1e9);
}

static void coord_run(gt_grid_t *g, gt_relay_t *r1, gt_relay_t *r2, const gt_cscn_t *x, const clabel_t *L, cresult_t *R)
{
    gt_settings_t s1, s2;
    gt_coord_settings_r1(&s1);
    gt_coord_settings_r2(&s2);
    gt_grid_cfg_t c;
    coord_cfg(&c, 0);
    gt_grid_init(g, &c, seed_of(x->id));
    gt_relay_init(r1, &s1);
    gt_relay_init(r2, &s2);
    if (x->var == GT_CV_Q2_JAMMED) gt_grid_jam_q2(g, 1);
    gt_grid_apply_fault(g, GT_T_EVENT_NS, &x->f);
    int r2_on = x->var != GT_CV_R2_OUT;

    memset(R, 0, sizeof(*R));
    R->t_fault = R->r1_trip = R->r2_trip = R->q1_open = R->q2_open = -1;
    float last1[GT_SPC][3], last2[GT_SPC][3];
    memset(last1, 0, sizeof last1);
    memset(last2, 0, sizeof last2);
    gt_event_t ev[EV_CAP];
    gt_status_t st1, st2;
    memset(&st2, 0, sizeof st2);
    for (int64_t n = 0; n * GT_TS_NS <= L->dur_ns; n++) {
        int64_t t = n * GT_TS_NS;
        float i1[3], i2[3];
        int q1, up, q2;
        gt_grid_step(g, t, i1, &q1, &up);
        gt_grid_q2_sample(g, i2, &q2);
        if (R->t_fault < 0) R->t_fault = gt_grid_fault_inception_ns(g);
        int ne = gt_relay_step(r1, t, i1, q1, &st1, ev, EV_CAP);
        for (int k = 0; k < ne; k++) {
            if (ev[k].type == GT_EV_TRIP) {
                R->r1_trips++;
                if (R->r1_trip < 0) { R->r1_trip = ev[k].t_ns; R->r1_el = el_num(ev[k].element); }
            }
            if (ev[k].type == GT_EV_BREAKER_OPEN && R->q1_open < 0) R->q1_open = ev[k].t_ns;
            if (ev[k].type == GT_EV_BF_TRIP) R->r1_bf = 1;
        }
        if (st1.picked50) R->r1_50_picked = 1;
        if (r2_on) {
            ne = gt_relay_step(r2, t, i2, q2, &st2, ev, EV_CAP);
            for (int k = 0; k < ne; k++) {
                if (ev[k].type == GT_EV_TRIP) {
                    R->r2_trips++;
                    if (R->r2_trip < 0) { R->r2_trip = ev[k].t_ns; R->r2_el = el_num(ev[k].element); }
                }
                if (ev[k].type == GT_EV_BREAKER_OPEN && R->q2_open < 0) R->q2_open = ev[k].t_ns;
            }
        }
        gt_grid_cmd(g, t, st1.cmd.trip || (r2_on && st2.cmd.bf_trip), st1.cmd.close, st1.cmd.bf_trip);
        if (r2_on) gt_grid_cmd_q2(g, t, st2.cmd.trip, st2.cmd.close);
        memcpy(last1[n % GT_SPC], i1, sizeof i1);
        memcpy(last2[n % GT_SPC], i2, sizeof i2);
        R->q1_end = q1; R->q2_end = q2;
    }
    for (int p = 0; p < 3; p++) {
        double a1 = 0.0, a2 = 0.0;
        for (int k = 0; k < GT_SPC; k++) { a1 += (double)last1[k][p] * last1[k][p]; a2 += (double)last2[k][p] * last2[k][p]; }
        R->ct1_end = fmax(R->ct1_end, sqrt(a1 / GT_SPC));
        R->ct2_end = fmax(R->ct2_end, sqrt(a2 / GT_SPC));
    }

    /* observed outcome, from what happened */
    int t1 = R->r1_trip >= 0, t2 = R->r2_trip >= 0;
    if (t1 && t2) snprintf(R->outcome, sizeof R->outcome, R->r1_trip > R->r2_trip ? "R1_BACKUP" : "R1_FIRST");
    else if (t1 && !r2_on) snprintf(R->outcome, sizeof R->outcome, "R1_BACKUP");
    else if (t1) snprintf(R->outcome, sizeof R->outcome, "TRIP_R1_ONLY");
    else if (t2) snprintf(R->outcome, sizeof R->outcome, "TRIP_R2_ONLY");
    else snprintf(R->outcome, sizeof R->outcome, "NO_TRIP");

    if (L->expect == CX_AMBIGUOUS) { R->pass = -1; return; }
    R->pass = 1;
    const char *exp = cx_names[L->expect];
#define CFAIL(cond, ...) do { if (R->pass && (cond)) { R->pass = 0; snprintf(R->why, sizeof R->why, __VA_ARGS__); } } while (0)
    CFAIL(strcmp(R->outcome, exp) != 0, "expected %s, got %s", exp, R->outcome);
    switch (L->expect) {
    case CX_R2_ONLY:
        if (L->el2) CFAIL(R->r2_el != L->el2, "R2 tripped on %d, expected %d", R->r2_el, L->el2);
        CFAIL(R->q2_end, "Q2 closed at the end");
        CFAIL(!R->q1_end, "Q1 open at the end");
        CFAIL(R->ct2_end > 5.0, "CT2 still %.1f A at the end", R->ct2_end);
        CFAIL(fabs(R->ct1_end - L->i_tap) > 0.1 * L->i_tap, "CT1 %.1f A at the end, the tap load alone draws %.1f A", R->ct1_end, L->i_tap);
        break;
    case CX_R1_ONLY:
        if (L->el1) CFAIL(R->r1_el != L->el1, "R1 tripped on %d, expected %d", R->r1_el, L->el1);
        CFAIL(R->q1_end, "Q1 closed at the end");
        CFAIL(R->ct1_end > 5.0, "CT1 still %.1f A at the end", R->ct1_end);
        break;
    case CX_R1_BACKUP:
        CFAIL(R->q1_end, "Q1 closed at the end");
        CFAIL(R->ct1_end > 5.0, "CT1 still %.1f A at the end", R->ct1_end);
        if (L->el1) CFAIL(R->r1_el != L->el1, "R1 tripped on %d, expected %d", R->r1_el, L->el1);
        if (x->var == GT_CV_Q2_JAMMED)
            CFAIL(R->r1_trip - R->r2_trip < GT_COORD_MARGIN_NS, "grading margin %.1f ms, below %.0f ms",
                  (R->r1_trip - R->r2_trip) * 1e-6, GT_COORD_MARGIN_NS * 1e-6);
        break;
    case CX_NO_TRIP:
        CFAIL(t1 || t2, "a relay tripped");
        break;
    default: break;
    }
#undef CFAIL
}

static void coord_emit(FILE *f, const gt_cscn_t *x, const clabel_t *L, const cresult_t *R, double margin_vs_normal)
{
    fputs("{\"id\":", f); json_str(f, x->id);
    fputs(",\"description\":", f); json_str(f, x->desc);
    fputs(",\"variant\":", f); json_str(f, gt_cvar_names[x->var]);
    fprintf(f, ",\"section\":%d", L->section);
    fputs(",\"expect\":", f); json_str(f, cx_names[L->expect]);
    fputs(",\"outcome\":", f); json_str(f, R->outcome);
    fprintf(f, ",\"pass\":%s", R->pass < 0 ? "null" : (R->pass ? "true" : "false"));
    fprintf(f, ",\"i1_fault_a\":%.1f,\"i2_fault_a\":%.1f", L->i1, L->i2);
    double op1 = R->r1_trip >= 0 ? (R->r1_trip - R->t_fault) * 1e-6 : -1, op2 = R->r2_trip >= 0 ? (R->r2_trip - R->t_fault) * 1e-6 : -1;
    fputs(",\"r1_op_ms\":", f); json_num(f, op1, "%.2f");
    fputs(",\"r2_op_ms\":", f); json_num(f, op2, "%.2f");
    if (L->el1) fprintf(f, ",\"expect_r1_element\":\"%d\"", L->el1); else fputs(",\"expect_r1_element\":null", f);
    if (L->el2) fprintf(f, ",\"expect_r2_element\":\"%d\"", L->el2); else fputs(",\"expect_r2_element\":null", f);
    if (R->r1_el) fprintf(f, ",\"r1_element\":\"%d\"", R->r1_el); else fputs(",\"r1_element\":null", f);
    if (R->r2_el) fprintf(f, ",\"r2_element\":\"%d\"", R->r2_el); else fputs(",\"r2_element\":null", f);
    fputs(",\"margin_ms\":", f);
    if (op1 >= 0 && op2 >= 0) fprintf(f, "%.2f", op1 - op2); else fputs("null", f);
    fputs(",\"margin_vs_normal_ms\":", f);
    if (isfinite(margin_vs_normal)) fprintf(f, "%.2f", margin_vs_normal); else fputs("null", f);
    fputs(",\"predicted_margin_ms\":", f); json_num(f, L->pred_margin_s >= 0 ? L->pred_margin_s * 1e3 : -1, "%.1f");
    fputs(",\"t1_iec_ms\":", f); json_num(f, L->t1_s >= 0 ? L->t1_s * 1e3 : -1, "%.1f");
    fputs(",\"t2_iec_ms\":", f); json_num(f, L->t2_s >= 0 ? L->t2_s * 1e3 : -1, "%.1f");
    fprintf(f, ",\"r1_50_picked\":%s,\"r1_bf\":%s,\"q1_closed_end\":%d,\"q2_closed_end\":%d,\"ct1_end_a\":%.1f,\"ct2_end_a\":%.1f,\"tap_a\":%.1f",
            R->r1_50_picked ? "true" : "false", R->r1_bf ? "true" : "false", R->q1_end, R->q2_end, R->ct1_end, R->ct2_end, L->i_tap);
    fputs(",\"note\":", f); json_str(f, L->note);
    fputs(",\"why\":", f); json_str(f, R->why);
    fputs("}\n", f);
}

static gt_cscn_t coord_suite[GT_CSCN_MAX];
static double coord_r2_op[GT_CSCN_MAX];

static int coord_main(FILE *out, const char *only, int list)
{
    gt_grid_t *g = malloc(gt_grid_size());
    gt_relay_t *r1 = malloc(gt_relay_size()), *r2 = malloc(gt_relay_size());
    if (!g || !r1 || !r2) { fprintf(stderr, "Not enough memory.\n"); return 2; }
    int n = gt_coord_suite_build(coord_suite, GT_CSCN_MAX);
    double i_tap = coord_tap_current(g);
    int tot[CX_COUNT] = {0}, ok[CX_COUNT] = {0};
    int ran = 0, passed = 0, failed = 0, amb = 0;
    double min_margin = INFINITY, min_pred = INFINITY, min_vs_normal = INFINITY, max_r2_op = 0.0;
    char min_margin_id[48] = "", min_vs_id[48] = "";
    char misses[2048] = "";
    clock_t c0 = clock();
    for (int i = 0; i < n; i++) coord_r2_op[i] = NAN;

    for (int i = 0; i < n; i++) {
        const gt_cscn_t *x = &coord_suite[i];
        if (only && strcmp(only, x->id) != 0) continue;
        clabel_t L;
        coord_classify(g, x, i_tap, &L);
        if (list) {
            fprintf(out, "%-30s %-13s I1 %6.0f A  I2 %6.0f A  %s | %s\n", x->id, cx_names[L.expect], L.i1, L.i2, x->desc, L.note);
            tot[L.expect]++; ran++;
            continue;
        }
        cresult_t R;
        coord_run(g, r1, r2, x, &L, &R);
        if (x->var == GT_CV_NORMAL && R.r2_trip >= 0) coord_r2_op[i] = (R.r2_trip - R.t_fault) * 1e-6;
        double vs = NAN;
        if (x->var == GT_CV_R2_OUT && x->pair >= 0 && R.r1_trip >= 0 && isfinite(coord_r2_op[x->pair]))
            vs = (R.r1_trip - R.t_fault) * 1e-6 - coord_r2_op[x->pair];
        coord_emit(out, x, &L, &R, vs);
        fflush(out);
        ran++;
        tot[L.expect]++;
        if (R.pass < 0) amb++;
        else if (R.pass) { passed++; ok[L.expect]++; }
        else {
            failed++;
            fprintf(stderr, "FAIL %-30s %s\n", x->id, R.why);
            size_t ml = strlen(misses);
            if (ml + strlen(x->id) + 4 < sizeof misses) snprintf(misses + ml, sizeof misses - ml, "%s\"%s\"", ml ? "," : "", x->id);
        }
        if (R.pass >= 0 && x->var == GT_CV_Q2_JAMMED && R.r1_trip >= 0 && R.r2_trip >= 0) {
            double m = (R.r1_trip - R.r2_trip) * 1e-6;
            if (m < min_margin) { min_margin = m; snprintf(min_margin_id, sizeof min_margin_id, "%s", x->id); }
            if (L.pred_margin_s >= 0 && L.pred_margin_s * 1e3 < min_pred) min_pred = L.pred_margin_s * 1e3;
        }
        if (R.pass >= 0 && isfinite(vs) && vs < min_vs_normal) { min_vs_normal = vs; snprintf(min_vs_id, sizeof min_vs_id, "%s", x->id); }
        if (R.pass >= 0 && x->var == GT_CV_NORMAL && L.section == 2 && R.r2_trip >= 0) {
            double op = (R.r2_trip - R.t_fault) * 1e-6;
            if (op > max_r2_op) max_r2_op = op;
        }
    }
    double wall = (double)(clock() - c0) / CLOCKS_PER_SEC;
    if (only && ran == 0) { fprintf(stderr, "No coordination case has the id %s. Use --coord --list.\n", only); return 2; }
    if (!list) {
        fprintf(out, "{\"summary\":true,\"suite\":\"coordination\",\"total\":%d,\"pass\":%d,\"fail\":%d,\"ambiguous\":%d,\"cpu_s\":%.2f,"
                     "\"grading_margin_required_ms\":%.0f,", ran, passed, failed, amb, wall, GT_COORD_MARGIN_NS * 1e-6);
        fputs("\"min_margin_ms\":", out);
        if (isfinite(min_margin)) fprintf(out, "%.2f,\"min_margin_case\":\"%s\"", min_margin, min_margin_id); else fputs("null", out);
        fputs(",\"min_predicted_margin_ms\":", out);
        if (isfinite(min_pred)) fprintf(out, "%.1f", min_pred); else fputs("null", out);
        fputs(",\"min_margin_r2_out_vs_normal_ms\":", out);
        if (isfinite(min_vs_normal)) fprintf(out, "%.2f,\"min_margin_r2_out_case\":\"%s\"", min_vs_normal, min_vs_id); else fputs("null", out);
        fprintf(out, ",\"max_r2_op_ms\":%.2f,\"tap_a\":%.1f,\"misses\":[%s],\"by_label\":{", max_r2_op, i_tap, misses);
        int first = 1;
        for (int k = 0; k < CX_COUNT; k++) {
            if (!tot[k]) continue;
            fprintf(out, "%s\"%s\":{\"n\":%d,\"pass\":%d}", first ? "" : ",", cx_names[k], tot[k], k == CX_AMBIGUOUS ? 0 : ok[k]);
            first = 0;
        }
        fputs("}}\n", out);
    }
    fprintf(stderr, "coordination: %d cases: %d pass, %d fail, %d ambiguous (not judged)\n", ran, passed, failed, amb);
    for (int k = 0; k < CX_COUNT; k++)
        if (tot[k]) fprintf(stderr, "  %-13s %3d  pass %d\n", cx_names[k], tot[k], k == CX_AMBIGUOUS ? 0 : ok[k]);
    if (!list && isfinite(min_margin)) fprintf(stderr, "  minimum measured grading margin %.2f ms (%s)\n", min_margin, min_margin_id);
    free(g); free(r1); free(r2);
    return failed ? 1 : 0;
}

#endif
