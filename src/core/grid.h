/*
 * GridTrip feeder model: the ground truth the relay is tested against.
 *
 * Network (one feeder, per phase, three phases):
 *
 *   E_abc --[ upstream brk ]--[ Zs ]--(bus, CT)--[ own brk ]--[ x*Zline ]--(F)--[ (1-x)*Zline ]--[ Zload ]--(N)
 *                                                                          |
 *                                                                     fault network
 *
 *   E_abc     ideal 50 Hz source, v_a(t) = sqrt(2) * Vph * sin(w t), b and c lag by 120 and 240 degrees.
 *             Its star point is solidly earthed.
 *   Zs        source impedance, positive and zero sequence (Zs0 = Zs1 by default).
 *   Zline     transposed overhead line given by sequence impedances. In the phase
 *             frame this is a coupled RL matrix: self = (Z0 + 2 Z1)/3,
 *             mutual = (Z0 - Z1)/3. The earth return path is therefore included
 *             through Z0; line shunt capacitance is ignored.
 *   Zload     balanced constant impedance load, star connected with an
 *             unearthed star point (a distribution transformer bank seen from the
 *             11 kV side, which offers no zero sequence path). Its angle is
 *             acos(load_pf); its size is chosen so that the feeder draws exactly
 *             I = load_mva / (sqrt(3) * V_LL) at the relay from the nominal source
 *             (load_mva is the loading as metered at the relay, so the drop across
 *             Zs and the line is absorbed into the load impedance). After that the
 *             load is a fixed impedance: it does not track voltage during faults.
 *   Fault     at fraction x of the line. Rf is the resistance of each fault path:
 *             3PH  each phase to earth through Rf (symmetrical, so identical to an
 *                  unearthed three phase fault),
 *             AG/BG/CG  that phase to earth through Rf,
 *             AB/BC/CA  between the two phases through Rf.
 *             Rf is clamped to at least GT_GRID_RF_MIN_OHM.
 *
 * Solution method (exact for sinusoidal sources):
 *   States are the six branch currents x = [i1_abc ; i2_abc] (source side and load
 *   side of the fault point). Node voltages at F and N are eliminated through
 *   small regularising conductances (GT_GRID_R_LEAK_OHM from F and N to earth, so
 *   the fault conductance matrix is always invertible), which gives the linear ODE
 *       L x' = -R x + [e(t); 0].
 *   Each topology (fault on/off, breaker poles, load) has a constant A = -L^-1 R.
 *   The solution is split into the sinusoidal steady state x_p(t) = Re{X e^{jwt}},
 *   with (R + jwL) X = [E; 0] solved by complex Gaussian elimination, and the
 *   homogeneous part h, advanced each sample with h <- expm(A Ts) h (matrix
 *   exponential by scaling and squaring of a Taylor series). Nothing is
 *   integrated numerically, so the DC offset, its decay and its dependence on the
 *   inception angle come out exactly. At every topology change the branch
 *   currents are kept continuous and h is re-based on the new steady state.
 *   Fault inception is placed at the exact instant the phase A source voltage
 *   reaches inception_deg (the step is split there), not rounded to a sample.
 *
 * Breakers (own = relay controlled, upstream = backup, both in series with the CT):
 *   - Open: contacts part brk_open_ns after the command. The auxiliary contact
 *     (own_closed / upstream_closed) reports open at that moment. Each pole then
 *     arcs and interrupts at its next current zero, detected on the sample grid
 *     (resolution one sample, 250 us = 4.5 degrees; the residual current at that
 *     sample is chopped). An interrupted pole is GT_GRID_R_OPEN_OHM.
 *   - Close: all three poles close together brk_close_ns after the command (no
 *     pole scatter, no prestrike), aux contact reports closed then.
 *   - An open command that arrives while closing is executed when the close
 *     completes (trip free). A jammed own breaker ignores open commands.
 *   - The upstream breaker is opened by 50BF; once open it de-energises
 *     everything. Only an operator closes it again (gt_grid_close_upstream),
 *     with the same close time and trip free behaviour as the own breaker.
 *
 * Temporary versus permanent faults: a temporary fault (arc) disappears as soon
 * as the faulted line is de-energised, i.e. all three poles of the own breaker
 * or of the upstream breaker have interrupted. No de-ionisation time is modelled.
 * A permanent fault stays until gt_grid_apply_fault() with GT_FT_NONE.
 *
 * Transformer energisation (inrush) is injected, not modelled magnetically: a
 * decaying unipolar train of clipped cosine pulses, one per cycle, centred at
 * the flux peak of each phase (half a cycle after the phase voltage rises
 * through zero). The pulse width is solved so that |I2|/|I1| of the pulse train
 * equals h2_share. Phase polarities and amplitudes are A +1.0, B -0.6, C +0.35
 * of peak_a (illustrative). The current adds to the CT currents only; it does
 * not load the source or depress voltage, and it stops when the line is
 * de-energised.
 *
 * Measurement: the CT is ideal (no saturation, no burden) plus optional Gaussian
 * noise noise_a (RMS amperes per phase) from a deterministic xorshift generator
 * seeded by gt_grid_init().
 *
 * Simplifications, stated plainly: single infinite source behind a fixed
 * impedance (no frequency or voltage dynamics), no line capacitance, no CT
 * saturation, no arc voltage, no motor contribution, constant impedance load,
 * one feeder on the bus, nominal frequency fixed at 50 Hz.
 *
 * Defaults (gt_grid_cfg_default):
 *   11 kV line to line, 50 Hz.
 *   Source: 250 MVA three phase fault level, X/R = 10
 *           -> |Zs| = 11^2/250 = 0.484 ohm, Rs = 0.0482, Xs = 0.4816 ohm; Zs0 = Zs1.
 *   Line: 10 km of 100 mm2 ACSR class overhead line,
 *           Z1 = 0.27 + j0.35 ohm/km  -> 2.70 + j3.50 ohm,
 *           Z0 = 0.42 + j1.25 ohm/km  -> 4.20 + j12.5 ohm.
 *   Load: 5 MVA at pf 0.9 lagging (about 262 A).
 *   Breakers: open 40 ms, close 60 ms.
 *   Noise: 0.5 A RMS.
 *   Resulting bolted fault levels at the relay (no load): 3PH at the bus about
 *   13.1 kA; at the line end 3PH about 1.31 kA, AG about 0.83 kA.
 *
 * Sectionalised feeder (opt in: cfg.sect_location in (0, 1); 0 keeps the
 * single breaker model above, unchanged):
 *
 *   E --[up]--[Zs]--(CT1)--[Q1]--[ line 0..s ]--(M)--(CT2)--[Q2]--[ line s..1 ]--[ far load ]
 *                                                |
 *                                           [ tap load ]   (load before Q2)
 *
 *   Q2 is a second breaker part way along the line at fraction s, with its own
 *   CT (CT2, seen by relay R2) on its source side. The tap load hangs on node M
 *   on the source side of Q2, so it stays supplied when Q2 opens. A fault at
 *   location x is in the first section (between Q1 and Q2) when x < s, and
 *   beyond Q2 when x >= s (a fault at exactly s is on the load side of CT2).
 *   Both loads are constant impedance stars with unearthed star points, sized
 *   Z = V_LL^2 / S at the given power factor (nominal voltage at the load; so
 *   the metered current is slightly below S / (sqrt(3) V) because of the drop
 *   along the line). load_mva is the far load, tap_load_mva the tap load.
 *   Same exact method: four three phase branches (12 states), the fault point
 *   F and node M are resistive nodes (fault network plus leakage at F, leakage
 *   only at M), giving L x' = -(R + C^T Rsh C) x + [e; 0] with C the node
 *   incidence. Branch ordering depends on the side of Q2 the fault point is on;
 *   when a fault moves the point across Q2 the state is carried over through
 *   the physical currents (Q1, segment, tap, Q2, far). Q2 has the same
 *   mechanism, arcing and current zero interruption as the own breaker; a fault
 *   beyond Q2 is also de-energised (a temporary one disappears) when Q2 opens.
 *   Inrush is injected at CT1 only (transformer at the substation side). CT2
 *   has its own noise draw (same generator, drawn after CT1's).
 *
 * All core code: C11, no allocation, no OS calls, no global state.
 */
#ifndef GT_GRID_H
#define GT_GRID_H

#include <stddef.h>
#include <stdint.h>

#include "gt_const.h"

#define GT_GRID_RF_MIN_OHM   1e-3   /* bolted fault floor */
#define GT_GRID_R_OPEN_OHM   1e6    /* interrupted breaker pole */
#define GT_GRID_R_LEAK_OHM   1e5    /* regularising leakage, fault point and load star point to earth */
#define GT_GRID_L_MIN_H      1e-5   /* lead inductance added to each branch so L is always invertible */

typedef enum { GT_FT_NONE, GT_FT_3PH, GT_FT_AG, GT_FT_BG, GT_FT_CG, GT_FT_AB, GT_FT_BC, GT_FT_CA } gt_fault_type_t;

typedef struct {
    double v_ll_kv;                  /* 11.0 */
    double src_r_ohm, src_x_ohm;     /* positive sequence source impedance */
    double line_r_ohm, line_x_ohm;   /* full line, positive sequence */
    double load_mva, load_pf;
    double brk_open_ns, brk_close_ns;   /* mechanical times, 40 ms / 60 ms */
    /* Extensions to the SPEC struct (zero sequence and measurement). */
    double src_r0_ohm, src_x0_ohm;   /* zero sequence source impedance */
    double line_r0_ohm, line_x0_ohm; /* full line, zero sequence */
    double noise_a;                  /* CT noise, RMS amperes per phase; 0 = none */
    /* Sectionalised feeder (see above). sect_location 0 = single breaker model. */
    double sect_location;            /* Q2 position, fraction of the line, 0 < s < 1 */
    double tap_load_mva, tap_load_pf;/* load on node M before Q2; pf 0 = same as load_pf */
    /* Homes supplied by each section, for reporting only (the model does not
     * use them): illustrative round numbers, 2.5 kVA per home after diversity,
     * so 1,000 homes for each 2.5 MVA load of gt_grid_cfg_sectionalised. */
    int tap_homes, far_homes;        /* before Q2 (tap), beyond Q2 (far load) */
} gt_grid_cfg_t;

typedef struct {
    gt_fault_type_t type; double location;   /* 0..1 along the line */
    double r_fault_ohm; double inception_deg; /* angle of the phase A source voltage sine */
    int permanent;             /* 0: the arc clears once the line is de-energised */
} gt_fault_t;

typedef struct gt_grid gt_grid_t;
size_t gt_grid_size(void);
void   gt_grid_init(gt_grid_t *g, const gt_grid_cfg_t *c, uint32_t seed);
void   gt_grid_cfg_default(gt_grid_cfg_t *c);
/* Schedules the fault at the first instant >= t_ns where the phase A voltage angle
 * equals f->inception_deg. GT_FT_NONE removes any fault immediately. */
void   gt_grid_apply_fault(gt_grid_t *g, int64_t t_ns, const gt_fault_t *f);
void   gt_grid_energise_transformer(gt_grid_t *g, int64_t t_ns, double peak_a, double tau_s, double h2_share); /* inrush */
void   gt_grid_set_load(gt_grid_t *g, double load_mva);
void   gt_grid_cmd(gt_grid_t *g, int64_t t_ns, int open_own, int close_own, int open_upstream);
void   gt_grid_jam_breaker(gt_grid_t *g, int jammed);   /* own breaker ignores open commands */
/* Advance one sample; writes phase currents seen by the relay CT (own feeder) and breaker states.
 * t_ns must not decrease; normally it advances by GT_TS_NS. */
void   gt_grid_step(gt_grid_t *g, int64_t t_ns, float i_abc[3], int *own_closed, int *upstream_closed);

/* Introspection (extensions to SPEC, used by tests and the scenario runner). */
int64_t gt_grid_fault_inception_ns(const gt_grid_t *g); /* exact inception of the last fault, -1 if none yet */
int     gt_grid_fault_active(const gt_grid_t *g);       /* 1 while a fault is on the line */
int     gt_grid_line_energised(const gt_grid_t *g);     /* 1 when every pole of both breakers conducts */
/* Steady state (symmetrical) RMS current per phase at the CT for the present
 * topology, from the network solution; excludes inrush, DC offset and noise. */
void    gt_grid_steady_rms(const gt_grid_t *g, double rms_a[3]);

/* Operator close of the upstream breaker (runtime extension). Starts a close
 * of brk_close_ns if the upstream breaker is open; otherwise does nothing. */
void    gt_grid_close_upstream(gt_grid_t *g, int64_t t_ns);
/* Instantaneous phase to earth voltage at the bus (the relay VT, between the
 * source impedance and the own breaker) at the last stepped instant, volts:
 *   v = e(t) - Rup i1 - Rs i1 - Ls di1/dt
 * from the exact network state (di1/dt from the steady state phasor and the
 * homogeneous solution, so it is exact too). Rup is the upstream pole
 * resistance, so an open upstream breaker gives a dead bus. The injected
 * inrush current and CT noise do not appear in the voltage (see above). */
void    gt_grid_bus_voltage(const gt_grid_t *g, float v_abc[3]);

/* ---- Sectionalised feeder (cfg.sect_location > 0); every call is a no op
 * (or returns zeros) on the single breaker model. ---- */
/* Default config plus Q2 at 5 km (s = 0.5), 2.5 MVA tap load before Q2 and
 * 2.5 MVA far load beyond it (5 MVA in all, as the single breaker default). */
void    gt_grid_cfg_sectionalised(gt_grid_cfg_t *c);
int     gt_grid_has_q2(const gt_grid_t *g);
void    gt_grid_cmd_q2(gt_grid_t *g, int64_t t_ns, int open, int close);
void    gt_grid_jam_q2(gt_grid_t *g, int jammed);     /* Q2 ignores open commands */
int     gt_grid_q2_jammed(const gt_grid_t *g);
void    gt_grid_set_tap_load(gt_grid_t *g, double mva);
double  gt_grid_tap_load_mva(const gt_grid_t *g);
/* After gt_grid_step: CT2 phase currents of that step (with noise) and the Q2 aux contact. */
void    gt_grid_q2_sample(const gt_grid_t *g, float i_abc[3], int *q2_closed);
/* Steady state RMS at CT2 and in the tap load for the present topology. */
void    gt_grid_steady_rms_q2(const gt_grid_t *g, double rms_a[3]);
void    gt_grid_steady_rms_tap(const gt_grid_t *g, double rms_a[3]);
/* Phase to earth voltage at node M (the R2 VT) at the last stepped instant. */
void    gt_grid_q2_voltage(const gt_grid_t *g, float v_abc[3]);

#endif
