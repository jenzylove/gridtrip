/*
 * GridTrip scenario suite: definitions only.
 *
 * A scenario is a list of timed actions on the feeder model (fault, transformer
 * energisation, load step, jammed breaker) plus two settings switches (79 off,
 * inrush block off). It carries no expected outcome for generated cases: the
 * runner (tools/gt_scenarios.c) derives the label from physics and design
 * intent, using the feeder's own steady state fault current and the relay's
 * default pickups, with a +-10 % band around each pickup reported as AMBIGUOUS.
 * Only the hand written multi event cases state their label explicitly, and the
 * runner still checks that every fault in them is clearly inside a trip band.
 *
 * Header only (static functions) so the runner builds as one translation unit
 * on the host and with qcc. Deterministic: no randomness anywhere.
 */
#ifndef GT_SUITE_H
#define GT_SUITE_H

#include <stdio.h>
#include <string.h>

#include "grid.h"

typedef enum {
    GT_X_NO_TRIP, GT_X_TRIP_50, GT_X_TRIP_51, GT_X_RECLOSE_OK, GT_X_LOCKOUT,
    GT_X_BF_UPSTREAM, GT_X_INRUSH_BLOCKED, GT_X_AMBIGUOUS, GT_X_COUNT
} gt_expect_t;

static const char *const gt_expect_names[GT_X_COUNT] = {
    "NO_TRIP", "TRIP_50", "TRIP_51", "RECLOSE_OK", "LOCKOUT", "BF_UPSTREAM", "INRUSH_BLOCKED", "AMBIGUOUS"
};

typedef enum { GT_ACT_FAULT = 1, GT_ACT_INRUSH, GT_ACT_LOAD, GT_ACT_JAM } gt_act_kind_t;

typedef struct {
    gt_act_kind_t kind;
    int64_t t_ns;
    gt_fault_t f;                      /* GT_ACT_FAULT */
    double peak_a, tau_s, h2;          /* GT_ACT_INRUSH */
    double load_mva;                   /* GT_ACT_LOAD */
} gt_action_t;

#define GT_SCN_MAX_ACT 4
#define GT_SCN_MAX     256

typedef struct {
    char id[40];
    char desc[160];
    int  no79;            /* 1: auto reclose disabled for this case */
    int  no_inrush;       /* 1: second harmonic block disabled for this case */
    int  n_act;
    gt_action_t act[GT_SCN_MAX_ACT];
    int  fixed_expect;    /* -1: derive from physics; else gt_expect_t written by hand */
    int  fixed_el;        /* with fixed_expect: expected trip element 50 or 51; 0 = from the fault current band */
} gt_scn_t;

#define GT_T_EVENT_NS 200000000LL     /* first disturbance at 0.2 s (DFT settled) */

static const char *const gt_ft_names[] = { "NONE", "3PH", "AG", "BG", "CG", "AB", "BC", "CA" };

static gt_scn_t *gt_scn_new(gt_scn_t *s, int *n, int cap)
{
    if (*n >= cap) return NULL;
    gt_scn_t *x = &s[(*n)++];
    memset(x, 0, sizeof(*x));
    x->fixed_expect = -1;
    return x;
}

static void gt_scn_fault(gt_scn_t *x, int64_t t, gt_fault_type_t ft, double loc, double rf, double ang, int perm)
{
    gt_action_t *a = &x->act[x->n_act++];
    a->kind = GT_ACT_FAULT; a->t_ns = t;
    a->f.type = ft; a->f.location = loc; a->f.r_fault_ohm = rf; a->f.inception_deg = ang; a->f.permanent = perm;
}

static void gt_scn_inrush(gt_scn_t *x, int64_t t, double peak, double tau, double h2)
{
    gt_action_t *a = &x->act[x->n_act++];
    a->kind = GT_ACT_INRUSH; a->t_ns = t; a->peak_a = peak; a->tau_s = tau; a->h2 = h2;
}

static void gt_scn_load(gt_scn_t *x, int64_t t, double mva)
{
    gt_action_t *a = &x->act[x->n_act++];
    a->kind = GT_ACT_LOAD; a->t_ns = t; a->load_mva = mva;
}

static void gt_scn_jam(gt_scn_t *x, int64_t t)
{
    gt_action_t *a = &x->act[x->n_act++];
    a->kind = GT_ACT_JAM; a->t_ns = t;
}

/* Builds the whole suite into s (capacity cap). Returns the number of scenarios. */
static int gt_suite_build(gt_scn_t *s, int cap)
{
    static const gt_fault_type_t types[7] = { GT_FT_3PH, GT_FT_AG, GT_FT_BG, GT_FT_CG, GT_FT_AB, GT_FT_BC, GT_FT_CA };
    const int64_t T = GT_T_EVENT_NS;
    int n = 0;
    gt_scn_t *x;

    /* A. Reclose sweep, 79 on: type x location x fault resistance. Inception angle
     *    cycles 0/45/90/135 deg; temporary and permanent alternate so both occur
     *    for every type and location. */
    {
        static const double locs[4] = { 0.0, 0.25, 0.5, 1.0 };
        static const double rfs[3] = { 0.0, 4.0, 12.0 };
        int k = 0;
        for (int t = 0; t < 7; t++)
            for (int l = 0; l < 4; l++)
                for (int r = 0; r < 3; r++, k++) {
                    if (!(x = gt_scn_new(s, &n, cap))) return n;
                    double ang = 45.0 * (k % 4);
                    int perm = (l + r) % 2;
                    snprintf(x->id, sizeof x->id, "ar-%s-l%03d-r%02d", gt_ft_names[types[t]], (int)(locs[l] * 100 + 0.5), (int)rfs[r]);
                    snprintf(x->desc, sizeof x->desc, "%s %s fault at %.0f%% of the line, Rf %.0f ohm, inception %.0f deg, 79 on",
                             perm ? "Permanent" : "Temporary", gt_ft_names[types[t]], locs[l] * 100, rfs[r], ang);
                    gt_scn_fault(x, T, types[t], locs[l], rfs[r], ang, perm);
                }
    }

    /* B. Trip element sweep, 79 off: type x location x low/high fault resistance. */
    {
        static const double locs[3] = { 0.1, 0.4, 0.9 };
        static const double rfs[2] = { 0.5, 15.0 };
        int k = 0;
        for (int t = 0; t < 7; t++)
            for (int l = 0; l < 3; l++)
                for (int r = 0; r < 2; r++, k++) {
                    if (!(x = gt_scn_new(s, &n, cap))) return n;
                    double ang = 30.0 * (k % 12);
                    x->no79 = 1;
                    snprintf(x->id, sizeof x->id, "trip-%s-l%03d-r%04.1f", gt_ft_names[types[t]], (int)(locs[l] * 100 + 0.5), rfs[r]);
                    snprintf(x->desc, sizeof x->desc, "Permanent %s fault at %.0f%% of the line, Rf %.0f ohm, inception %.0f deg, 79 off",
                             gt_ft_names[types[t]], locs[l] * 100, rfs[r], ang);
                    gt_scn_fault(x, T, types[t], locs[l], rfs[r], ang, 1);
                }
    }

    /* C. Inception angle sweep (DC offset), 79 off: close in 3PH and AG, 0 to 330 deg. */
    for (int t = 0; t < 2; t++)
        for (int a = 0; a < 12; a++) {
            if (!(x = gt_scn_new(s, &n, cap))) return n;
            gt_fault_type_t ft = t == 0 ? GT_FT_3PH : GT_FT_AG;
            x->no79 = 1;
            snprintf(x->id, sizeof x->id, "angle-%s-%03d", gt_ft_names[ft], a * 30);
            snprintf(x->desc, sizeof x->desc, "Bolted %s fault at 20%% of the line, inception %d deg (DC offset sweep), 79 off",
                     gt_ft_names[ft], a * 30);
            gt_scn_fault(x, T, ft, 0.2, 0.0, a * 30.0, 1);
        }

    /* D. Jammed own breaker: every fault type, near and far, permanent, 79 on. */
    {
        static const double locs[2] = { 0.2, 0.8 };
        for (int t = 0; t < 7; t++)
            for (int l = 0; l < 2; l++) {
                if (!(x = gt_scn_new(s, &n, cap))) return n;
                snprintf(x->id, sizeof x->id, "jam-%s-l%03d", gt_ft_names[types[t]], (int)(locs[l] * 100 + 0.5));
                snprintf(x->desc, sizeof x->desc, "Own breaker jammed, permanent bolted %s fault at %.0f%% of the line",
                         gt_ft_names[types[t]], locs[l] * 100);
                gt_scn_jam(x, 0);
                gt_scn_fault(x, T, types[t], locs[l], 0.0, 60.0 * t, 1);
            }
    }

    /* E. Load steps that stay below the 51 pickup. */
    {
        static const double mva[8] = { 0.5, 1.0, 2.0, 3.0, 4.0, 5.5, 6.0, 6.5 };
        for (int i = 0; i < 8; i++) {
            if (!(x = gt_scn_new(s, &n, cap))) return n;
            snprintf(x->id, sizeof x->id, "load-%03d", (int)(mva[i] * 10 + 0.5));
            snprintf(x->desc, sizeof x->desc, "Load step from 5 MVA to %.1f MVA", mva[i]);
            gt_scn_load(x, T, mva[i]);
        }
    }

    /* F. Transformer energisation: peak x second harmonic share, block on;
     *    then block off with 79 off (shows the maloperation the block prevents). */
    {
        static const double peaks[4] = { 800.0, 1500.0, 3000.0, 6000.0 };
        static const double h2s[3] = { 0.30, 0.45, 0.60 };
        static const double taus[4] = { 0.15, 0.3, 0.5, 1.0 };
        for (int p = 0; p < 4; p++)
            for (int h = 0; h < 3; h++) {
                if (!(x = gt_scn_new(s, &n, cap))) return n;
                snprintf(x->id, sizeof x->id, "inrush-p%04d-h%02d", (int)peaks[p], (int)(h2s[h] * 100 + 0.5));
                snprintf(x->desc, sizeof x->desc, "Transformer energised: inrush peak %.0f A, tau %.2f s, 2nd harmonic %.0f%%, block on",
                         peaks[p], taus[p], h2s[h] * 100);
                gt_scn_inrush(x, T, peaks[p], taus[p], h2s[h]);
            }
        static const double nb_peaks[2] = { 6000.0, 9000.0 };
        for (int p = 0; p < 2; p++)
            for (int h = 0; h < 2; h++) {
                if (!(x = gt_scn_new(s, &n, cap))) return n;
                x->no_inrush = 1; x->no79 = 1;
                snprintf(x->id, sizeof x->id, "inrush-noblk-p%04d-h%02d", (int)nb_peaks[p], (int)(h2s[h] * 100 + 0.5));
                snprintf(x->desc, sizeof x->desc, "Transformer energised with the inrush block off: peak %.0f A, tau 1.00 s, 2nd harmonic %.0f%%, 79 off",
                         nb_peaks[p], h2s[h] * 100);
                gt_scn_inrush(x, T, nb_peaks[p], 1.0, h2s[h]);
            }
        /* energised onto a fault: the fault must still be cleared */
        static const gt_fault_type_t ft[4] = { GT_FT_3PH, GT_FT_AG, GT_FT_BC, GT_FT_3PH };
        static const double floc[4] = { 0.3, 0.1, 0.4, 0.0 };
        for (int i = 0; i < 4; i++) {
            if (!(x = gt_scn_new(s, &n, cap))) return n;
            x->no79 = 1;
            snprintf(x->id, sizeof x->id, "inrush-fault-%s-l%03d", gt_ft_names[ft[i]], (int)(floc[i] * 100 + 0.5));
            snprintf(x->desc, sizeof x->desc, "Transformer energised onto a permanent bolted %s fault at %.0f%% of the line (inrush 3000 A, 35%% h2), 79 off",
                     gt_ft_names[ft[i]], floc[i] * 100);
            gt_scn_inrush(x, T, 3000.0, 0.3, 0.35);
            gt_scn_fault(x, T, ft[i], floc[i], 0.0, 0.0, 1);
        }
    }

    /* G. Long, low current faults (line end, some resistance): expected on 51. */
    {
        static const gt_fault_type_t ft[7] = { GT_FT_3PH, GT_FT_3PH, GT_FT_3PH, GT_FT_AG, GT_FT_AG, GT_FT_BC, GT_FT_BC };
        static const double rf[7] = { 0.0, 4.0, 8.0, 0.0, 3.0, 0.0, 6.0 };
        for (int i = 0; i < 7; i++) {
            if (!(x = gt_scn_new(s, &n, cap))) return n;
            x->no79 = 1;
            snprintf(x->id, sizeof x->id, "low-%s-r%02d", gt_ft_names[ft[i]], (int)rf[i]);
            snprintf(x->desc, sizeof x->desc, "Permanent %s fault at the line end through %.0f ohm, 79 off", gt_ft_names[ft[i]], rf[i]);
            gt_scn_fault(x, T, ft[i], 1.0, rf[i], 90.0, 1);
        }
    }

    /* H. Hand written cases. */
    if ((x = gt_scn_new(s, &n, cap))) {
        snprintf(x->id, sizeof x->id, "hand-bench-demo");
        snprintf(x->desc, sizeof x->desc, "Bench demo: a branch touches phase A at mid line (temporary, 2 ohm), 79 on");
        gt_scn_fault(x, T, GT_FT_AG, 0.5, 2.0, 0.0, 0);
    }
    if ((x = gt_scn_new(s, &n, cap))) {
        snprintf(x->id, sizeof x->id, "hand-closein-3ph-perm");
        snprintf(x->desc, sizeof x->desc, "Close in bolted three phase fault left by an earthing clamp (permanent), 79 on");
        gt_scn_fault(x, T, GT_FT_3PH, 0.0, 0.0, 0.0, 1);
    }
    if ((x = gt_scn_new(s, &n, cap))) {
        snprintf(x->id, sizeof x->id, "hand-jam-closein");
        snprintf(x->desc, sizeof x->desc, "Own breaker mechanism seized, close in bolted 3PH fault: upstream must clear");
        gt_scn_jam(x, 0);
        gt_scn_fault(x, T, GT_FT_3PH, 0.05, 0.0, 0.0, 1);
    }
    if ((x = gt_scn_new(s, &n, cap))) {
        snprintf(x->id, sizeof x->id, "hand-hi-z-ground");
        snprintf(x->desc, sizeof x->desc, "Conductor on dry ground at mid line (AG through 150 ohm): below phase overcurrent reach by design");
        gt_scn_fault(x, T, GT_FT_AG, 0.5, 150.0, 0.0, 1);
    }
    if ((x = gt_scn_new(s, &n, cap))) {
        snprintf(x->id, sizeof x->id, "hand-energise-then-load");
        snprintf(x->desc, sizeof x->desc, "Morning switch on: transformer inrush 2500 A (50%% h2), then load rises to 6 MVA");
        gt_scn_inrush(x, T, 2500.0, 0.4, 0.50);
        gt_scn_load(x, T + 2000000000LL, 6.0);
    }
    if ((x = gt_scn_new(s, &n, cap))) {
        snprintf(x->id, sizeof x->id, "hand-overload-then-fault");
        snprintf(x->desc, sizeof x->desc, "Load at 6.5 MVA, then a bolted 3PH fault at the line end, 79 off");
        x->no79 = 1;
        gt_scn_load(x, T, 6.5);
        gt_scn_fault(x, T + 500000000LL, GT_FT_3PH, 1.0, 0.0, 0.0, 1);
    }
    if ((x = gt_scn_new(s, &n, cap))) {
        snprintf(x->id, sizeof x->id, "hand-two-temporary");
        snprintf(x->desc, sizeof x->desc, "Two temporary AG faults 3 s apart (second during reclaim): second shot recloses, supply restored");
        x->fixed_expect = GT_X_RECLOSE_OK; x->fixed_el = 0;
        gt_scn_fault(x, T, GT_FT_AG, 0.3, 0.0, 0.0, 0);
        gt_scn_fault(x, T + 3000000000LL, GT_FT_AG, 0.3, 0.0, 90.0, 0);
    }
    if ((x = gt_scn_new(s, &n, cap))) {
        snprintf(x->id, sizeof x->id, "hand-evolving");
        snprintf(x->desc, sizeof x->desc, "Evolving fault: temporary AG at 30%% becomes a permanent 3PH 30 ms later, 79 on");
        x->fixed_expect = GT_X_LOCKOUT; x->fixed_el = 0;
        gt_scn_fault(x, T, GT_FT_AG, 0.3, 0.0, 0.0, 0);
        gt_scn_fault(x, T + 30000000LL, GT_FT_3PH, 0.3, 0.0, 0.0, 1);
    }
    return n;
}

#endif
