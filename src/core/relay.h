/*
 * GridTrip: feeder protection relay elements.
 *
 *   50    instantaneous / definite time overcurrent, per phase
 *   51    inverse time overcurrent, IEC 60255-151 curves, per phase
 *   inrush second harmonic blocking of 50 and 51, per phase
 *   50BF  breaker failure (upstream trip)
 *   79    auto reclose: shots, dead times, reclaim, lockout, operator reset
 *
 * The relay is a pure function of its inputs: one call to gt_relay_step()
 * per sample with the sample time, the three phase currents (primary A) and
 * the breaker status. It never allocates, never blocks, uses no globals and
 * does a bounded amount of work per sample.
 *
 * All protection decisions use the fundamental RMS magnitude |I1| from the
 * one cycle DFT (phasor.h), and only once the DFT window is full.
 *
 * Default settings (gt_settings_default), an 11 kV radial overhead feeder
 * with about 200 A load and a 600/1 CT:
 *
 *   50    enabled, pickup 3000 A, delay 0 (instantaneous). High set placed
 *         above maximum transformer inrush, so it needs no harmonic
 *         restraint: the largest inrush fundamental in the scenario suite
 *         is 2361 A, about 27 % margin.
 *   51    enabled, pickup 400 A, IEC standard inverse (SI), TMS 0.10
 *         (5 x pickup = 2000 A operates in 0.428 s)
 *   inrush enabled, block when |I2|/|I1| >= 0.15; blocks 51 only
 *         (inrush_blocks_50 = 0: 50 is a high set stage, set above the
 *         largest inrush fundamental, and is never blocked, as on real
 *         feeder relays; if 50 is set below the inrush level, set
 *         inrush_blocks_50 = 1 and accept a one cycle 50)
 *   50BF  enabled, current check 120 A, time 150 ms after the trip
 *   79    enabled, 2 shots, dead times 500 ms then 5 s, reclaim 10 s
 *
 * Fixed design choices (not settings), stated so nobody has to read the code:
 *   - 50 and 51 drop out at 95 % of pickup (hysteresis against chatter).
 *     51 reset is definite time (IEC 60255-151): after a dropout the
 *     integrator keeps its value for reset51_ns and is cleared only if 51
 *     has not picked up again by then; a pickup within that time continues
 *     timing from where it was. Default 40 ms, two cycles: long enough to
 *     ride through a one or two cycle dip of the measured current (an
 *     intermittent arc, a disturbed window) without restarting the curve,
 *     and far shorter than the shortest dead time (500 ms), so a reclose
 *     onto a fault always times a fresh curve. reset51_ns = 0 gives the
 *     instantaneous reset. Valid range 0 .. 60 s.
 *   - Inrush (second harmonic restraint), per phase, in two stages.
 *     A one cycle DFT window that spans a change of current is not
 *     trustworthy: the step itself leaks into the second harmonic bin (a
 *     plain fault reads as 30 % or more "harmonic") and can also cancel a
 *     real second harmonic for a few samples. So a disturbance detector
 *     compares every sample with the sample one cycle earlier; a difference
 *     above GT_DIST_RATIO of the present peak plus GT_DIST_MIN_A marks a
 *     transition, which lasts until the window holds only samples taken
 *     after the change (one cycle plus GT_DIST_MARGIN samples). A change
 *     more than GT_DIST_RESTART times the largest one seen so far in the
 *     transition restarts it (noise or a small step just before a breaker
 *     closes or interrupts must not end the transition early).
 *       During a transition, a ratio at or above the setting restrains the
 *       blocked elements on that phase (no event).
 *       On a clean window the block is set when |I2|/|I1| >= h2_ratio and
 *       released when the ratio is below 90 % of the setting.
 *     The block acts on 51, and on 50 only when inrush_blocks_50 is set.
 *     It is only evaluated while the own breaker reports closed and
 *     |I1| >= GT_INRUSH_MIN_FRAC of the lowest pickup it acts on, and GT_EV_INRUSH_BLOCK is reported once per block,
 *     only once |I1| reaches that pickup (a block below pickup holds back
 *     nothing worth reporting). Cost: a blocked element waits for one clean
 *     window, so 51 starts timing about one cycle (20.75 ms) after inception;
 *     with inrush_blocks_50 set, 50 also operates at about 20.75 ms instead
 *     of about 2 ms.
 *   - 51 integration uses the real time between samples, clamped to one
 *     cycle, so a lost sample does not stall or overshoot the curve.
 *   - "Fault cleared" means all three |I1| are below bf_current_a. It is
 *     reported once per trip, whichever breaker cleared the fault.
 *   - 79 dead time starts when the breaker is open and the fault is cleared.
 *     Reclaim starts when the breaker reports closed after the reclose
 *     command. If the breaker does not close within GT_79_CLOSE_FAIL_NS of
 *     the command, 79 locks out.
 *   - A trip by 50BF, or any trip while 79 is disabled, does not reclose.
 *   - A breaker opened by someone else (no trip pending) during reclaim
 *     ends the reclose sequence quietly (79 back to READY, shot 0).
 */
#ifndef GT_RELAY_H
#define GT_RELAY_H

#include <stddef.h>
#include <stdint.h>

#include "phasor.h"

#define GT_79_MAX_SHOTS      4
#define GT_DROPOUT_RATIO     0.95f
#define GT_INRUSH_MIN_FRAC   0.50f
#define GT_INRUSH_RESET      0.90f
#define GT_DIST_RATIO        0.20f
#define GT_DIST_MIN_A        2.0f
#define GT_DIST_MARGIN       4
#define GT_DIST_RESTART      4.0f
#define GT_79_CLOSE_FAIL_NS  2000000000LL

typedef enum { GT_CURVE_SI, GT_CURVE_VI, GT_CURVE_EI, GT_CURVE_LTI } gt_curve_t; /* IEC 60255-151 */

typedef struct {
    /* 50 instantaneous overcurrent */
    int   en50;  float pickup50_a;  int64_t delay50_ns;        /* definite time, 0 = instantaneous */
    /* 51 inverse time overcurrent */
    int   en51;  float pickup51_a;  gt_curve_t curve; float tms; /* reset: instantaneous */
    /* second harmonic inrush blocking (blocks 50 and 51 per phase) */
    int   en_inrush; float h2_ratio;                           /* block when |I2|/|I1| >= ratio, e.g. 0.15 */
    int   inrush_blocks_50;                                    /* 0 (default): 50 is a high set stage, never inrush blocked */
    /* 50BF breaker failure */
    int   en50bf; float bf_current_a; int64_t bf_time_ns;      /* current still above after a trip for bf_time -> upstream trip */
    /* 79 auto reclose */
    int   en79; int shots; int64_t dead_ns[GT_79_MAX_SHOTS]; int64_t reclaim_ns;
    /* 51 definite reset time (IEC 60255-151 definite time reset), see above */
    int64_t reset51_ns;
} gt_settings_t;

void gt_settings_default(gt_settings_t *s);   /* sane 11 kV feeder defaults; documented above */
/* 0 ok. On failure returns -1 and writes a plain sentence to why (if non NULL). */
int  gt_settings_validate(const gt_settings_t *s, char *why, int why_len);

typedef enum {
    GT_EV_PICKUP, GT_EV_DROPOUT, GT_EV_TRIP, GT_EV_INRUSH_BLOCK, GT_EV_BREAKER_OPEN, GT_EV_BREAKER_CLOSED,
    GT_EV_FAULT_CLEARED, GT_EV_BF_TRIP, GT_EV_RECLOSE, GT_EV_RECLAIM_OK, GT_EV_LOCKOUT, GT_EV_RESET,
    GT_EV_SV_INVALID, GT_EV_SV_VALID    /* measurement hold entered / left (gt_relay_invalidate) */
} gt_event_type_t;

typedef enum { GT_EL_NONE, GT_EL_50, GT_EL_51, GT_EL_BF, GT_EL_79 } gt_element_t;

typedef struct {
    int64_t t_ns; gt_event_type_t type; gt_element_t element; int phase; /* -1 if none */
    float value_a;      /* current that caused it, if any */
} gt_event_t;

typedef struct {
    unsigned trip:1;        /* command own breaker open (latched until breaker reports open) */
    unsigned close:1;       /* command own breaker close (one sample pulse) */
    unsigned bf_trip:1;     /* command upstream breaker open (latched until operator reset) */
} gt_cmd_t;

typedef enum { GT_79_READY, GT_79_DEAD, GT_79_RECLAIM, GT_79_LOCKOUT } gt_79_state_t;

typedef struct {
    gt_cmd_t cmd;
    unsigned picked50:3, picked51:3, blocked:3;     /* per phase bitmasks, bit 0 = phase A */
    gt_79_state_t ar_state; int shot;               /* shot: reclosures made in this sequence */
    float ia_rms, ib_rms, ic_rms;                   /* fundamental RMS, 0 until the DFT is ready; held at the
                                                       last valid value during a measurement hold */
    int valid;                                      /* 0 during a measurement hold */
} gt_status_t;

typedef struct gt_relay gt_relay_t;  /* opaque: storage of gt_relay_size() bytes, aligned for int64_t/double */
size_t      gt_relay_size(void);
/* Invalid settings fall back to gt_settings_default (fail safe, protection stays on). */
void        gt_relay_init(gt_relay_t *r, const gt_settings_t *s);
int         gt_relay_apply_settings(gt_relay_t *r, const gt_settings_t *s); /* live change; 0 ok, -1 rejected */
/* One sample. breaker_closed is the latest status from the breaker. Events are appended to ev (cap ev_cap), count returned.
 * out may be NULL. Events beyond ev_cap are counted in gt_relay_events_dropped(). */
int         gt_relay_step(gt_relay_t *r, int64_t t_ns, const float i_abc[3], int breaker_closed,
                          gt_status_t *out, gt_event_t *ev, int ev_cap);
/* Operator reset: leaves 79 lockout and clears the latched 50BF command. GT_EV_RESET is reported on the next step. */
void        gt_relay_reset_lockout(gt_relay_t *r, int64_t t_ns);
/* Measurement validity (sampled values). Call when the sample stream is not
 * contiguous or a sample is flagged invalid (a gap in smpCnt, quality not
 * good), before stepping the next sample. The relay then holds: the next
 * GT_SPC samples refill the one cycle DFT window and, until they have, no
 * element changes state (no pickups, no dropouts, 51 integrators and the 50,
 * 51 reset and 50BF timers frozen, inrush state frozen, no FAULT_CLEARED),
 * the published RMS values stay at the last valid ones, and the 79 timers
 * keep running on the sample clock. A latched trip stays latched. Calling it
 * again during a hold restarts the refill. GT_EV_SV_INVALID is reported when
 * a hold starts and GT_EV_SV_VALID when it ends, at most one pair per second
 * (later holds in that second are counted but not reported). */
void        gt_relay_invalidate(gt_relay_t *r, int64_t t_ns);
/* Holds so far and the total time spent holding (sample clock). */
void        gt_relay_hold_stats(const gt_relay_t *r, unsigned long *holds, int64_t *held_ns);
double      gt_iec_time_s(gt_curve_t c, double tms, double i_over_ip); /* IEC 60255-151 formula; INFINITY if <= 1 */

/* Small helpers */
const gt_settings_t *gt_relay_settings(const gt_relay_t *r);
unsigned long        gt_relay_events_dropped(const gt_relay_t *r);
const char          *gt_event_name(gt_event_type_t t);
const char          *gt_element_name(gt_element_t e);
const char          *gt_curve_name(gt_curve_t c);
const char          *gt_79_state_name(gt_79_state_t s);

#endif
