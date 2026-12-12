/*
 * GridTrip coordination suite: definitions only (runner: tools/gt_scenarios --coord).
 *
 * Feeder: gt_grid_cfg_sectionalised() (Q2 at 5 km, tap load before it).
 * Relays: R1 at Q1 and R2 at Q2 with the graded settings of src/core/coord.h.
 *
 * A case is one fault plus a variant:
 *   NORMAL     both relays and breakers healthy
 *   Q2_JAMMED  Q2's mechanism ignores open commands (R2 trips, nothing opens)
 *   R2_OUT     R2 out of service (never stepped, never trips)
 * Every fault beyond Q2 runs in all three variants; faults before Q2 run
 * NORMAL only. No case carries an expected outcome: the runner derives it
 * from the feeder's steady state currents at CT1 and CT2, the side of Q2 the
 * fault is on, the pickups and the grading rule (see gt_scenarios.c).
 *
 * Header only, deterministic, POSIX/C11.
 */
#ifndef GT_COORD_SUITE_H
#define GT_COORD_SUITE_H

#include <stdio.h>
#include <string.h>

#include "grid.h"

typedef enum { GT_CV_NORMAL, GT_CV_Q2_JAMMED, GT_CV_R2_OUT, GT_CV_COUNT } gt_cvar_t;
static const char *const gt_cvar_names[GT_CV_COUNT] = { "NORMAL", "Q2_JAMMED", "R2_OUT" };

#define GT_CSCN_MAX 320

typedef struct {
    char id[48];
    char desc[160];
    gt_fault_t f;
    gt_cvar_t var;
    int pair;          /* index of the NORMAL case with the same fault, -1 for NORMAL itself */
} gt_cscn_t;

static gt_cscn_t *gt_cscn_add(gt_cscn_t *s, int *n, int cap, gt_fault_type_t ft, double loc, double rf,
                              double ang, gt_cvar_t v, int pair)
{
    static const char *const ftn[] = { "NONE", "3PH", "AG", "BG", "CG", "AB", "BC", "CA" };
    if (*n >= cap) return NULL;
    gt_cscn_t *x = &s[(*n)++];
    memset(x, 0, sizeof(*x));
    x->f.type = ft; x->f.location = loc; x->f.r_fault_ohm = rf; x->f.inception_deg = ang; x->f.permanent = 1;
    x->var = v;
    x->pair = pair;
    snprintf(x->id, sizeof x->id, "co-%s-l%03d-r%02d-a%03d%s", ftn[ft], (int)(loc * 100 + 0.5), (int)rf, (int)ang,
             v == GT_CV_Q2_JAMMED ? "-jam" : v == GT_CV_R2_OUT ? "-r2out" : "");
    snprintf(x->desc, sizeof x->desc, "Permanent %s fault at %.1f km (%.0f%% of the line), Rf %.0f ohm, inception %.0f deg%s",
             ftn[ft], loc * 10.0, loc * 100.0, rf, ang,
             v == GT_CV_Q2_JAMMED ? ", Q2 jammed" : v == GT_CV_R2_OUT ? ", R2 out of service" : "");
    return x;
}

/* Builds the coordination suite into s (capacity cap). Returns the number of cases. */
static int gt_coord_suite_build(gt_cscn_t *s, int cap)
{
    static const gt_fault_type_t types[7] = { GT_FT_3PH, GT_FT_AG, GT_FT_BG, GT_FT_CG, GT_FT_AB, GT_FT_BC, GT_FT_CA };
    static const double rfs[2] = { 0.0, 5.0 };
    int n = 0, k = 0;

    /* A. Faults beyond Q2 (Q2 at 0.5): every type, 5 places, 2 resistances, three variants. */
    {
        static const double locs[5] = { 0.5, 0.6, 0.75, 0.9, 1.0 };
        for (int t = 0; t < 7; t++)
            for (int l = 0; l < 5; l++)
                for (int r = 0; r < 2; r++, k++) {
                    double ang = 45.0 * (k % 8);
                    int p = n;
                    if (!gt_cscn_add(s, &n, cap, types[t], locs[l], rfs[r], ang, GT_CV_NORMAL, -1)) return n;
                    if (!gt_cscn_add(s, &n, cap, types[t], locs[l], rfs[r], ang, GT_CV_Q2_JAMMED, p)) return n;
                    if (!gt_cscn_add(s, &n, cap, types[t], locs[l], rfs[r], ang, GT_CV_R2_OUT, p)) return n;
                }
    }
    /* B. Faults before Q2: every type, 4 places, 2 resistances. */
    {
        static const double locs[4] = { 0.0, 0.15, 0.3, 0.45 };
        for (int t = 0; t < 7; t++)
            for (int l = 0; l < 4; l++)
                for (int r = 0; r < 2; r++, k++)
                    if (!gt_cscn_add(s, &n, cap, types[t], locs[l], rfs[r], 45.0 * (k % 8), GT_CV_NORMAL, -1)) return n;
    }
    /* C. Overreach check: bolted 3PH right at Q2 (the largest current R1 sees
     *    for a fault it must not trip on), every inception angle, so the full
     *    DC offset is tried against R1's high set. */
    for (int a = 0; a < 12; a++)
        if (!gt_cscn_add(s, &n, cap, GT_FT_3PH, 0.5, 0.0, 30.0 * a + 1.0, GT_CV_NORMAL, -1)) return n;
    /* D. Just before Q2: the nearest fault R2 must not trip for. */
    for (int t = 0; t < 7; t++)
        if (!gt_cscn_add(s, &n, cap, types[t], 0.49, 0.0, 0.0, GT_CV_NORMAL, -1)) return n;
    return n;
}

#endif
