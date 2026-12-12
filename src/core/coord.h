/*
 * GridTrip: two relay protection of a sectionalised feeder, time graded.
 *
 * Feeder (grid.h, gt_grid_cfg_sectionalised): 11 kV, 250 MVA source, 10 km
 * overhead line. Q1 with relay R1 at the substation, Q2 with relay R2 at
 * 5 km (s = 0.5), 2.5 MVA of load on the source side of Q2 (the tap) and
 * 2.5 MVA beyond it. The feeder is radial: no source and no motor load
 * beyond either breaker, so a relay only ever sees fault current flowing
 * away from the substation. Non directional overcurrent is therefore the
 * right protection; selectivity comes from reach (the 50 high sets) and
 * from time (the 51 curves).
 *
 * Fault levels from the feeder model (steady state, bolted, loads in):
 *
 *   at the substation bus (Q1)   3PH about 13.1 kA
 *   at Q2 (5 km)                 3PH about 2.43 kA at R1, 2.31 kA at R2,
 *                                AG about 1.55 kA, phase to phase about 2.1 kA
 *   at the line end (10 km)      3PH about 1.31 kA, AG about 0.83 kA
 *
 * (tools/gt_scenarios --coord prints the steady currents of every case.)
 *
 * R2, the downstream relay (protects 5 km to 10 km):
 *   51  pickup 250 A, IEC SI, TMS 0.05. Load through Q2 is about 115 A, so
 *       250 A leaves twice the load for cold load pickup; the smallest
 *       bolted fault in its section (AG at the line end, 0.83 kA) is 3.3
 *       times pickup, so R2 sees every bolted fault and earth faults through
 *       several ohms. TMS 0.05 is the lowest practical setting: nothing
 *       downstream has to be graded with it (the far load is a distribution
 *       transformer whose own fuses are not modelled).
 *   50  1500 A, instantaneous. Covers its own section from Q2 to about 8.6 km
 *       for a three phase fault. Nothing beyond R2 needs selectivity, so the
 *       high set can reach as far as it likes.
 *   50BF off. A mid line recloser has no intertrip channel back to the
 *       substation; its backup is R1 by time grading. (The runtime still
 *       routes an R2 BF command to Q1 if someone enables it.)
 *   79  off in this scheme: the suite and the live runs isolate grading.
 *
 * R1, the upstream relay (protects 0 to 5 km, backs up 5 km to 10 km):
 *   51  pickup 400 A, IEC SI, TMS 0.125 (the single breaker default is 0.10).
 *       400 A is above the 235 A feeder load with margin, and the smallest
 *       bolted fault R1 must back up (AG at the line end) is 2 times pickup.
 *       The TMS is set by grading against R2 at the highest current both
 *       relays can see, the maximum fault level at Q2 (about 2.4 kA), using
 *       R2's inverse curve, not its high set (the high set is an extra, the
 *       grading must hold without it):
 *         R2 51 at 2.31 kA (9.2 x 250 A):  0.05  x 0.14 / (9.2^0.02 - 1) = 0.155 s
 *         R1 51 at 2.43 kA (6.1 x 400 A):  0.125 x 0.14 / (6.1^0.02 - 1) = 0.474 s
 *       margin 0.32 s, above the 0.3 s grading margin (breaker 40 ms plus
 *       arcing to the current zero up to 10 ms, relay and CT errors, and a
 *       safety allowance). At lower currents SI curves diverge, so the margin
 *       only grows (about 0.47 s at 1.5 kA, 1.0 s at 0.83 kA); where R2's
 *       high set operates (above 1.5 kA at R2) it grows to about 0.45 s.
 *   50  3000 A, instantaneous. Must not overreach Q2: the largest fault R1
 *       can see beyond Q2 is the 3PH fault right at Q2, about 2.43 kA, so
 *       3000 A is 1.24 times that (room for the one cycle DFT, DC offset and
 *       model error). It then covers the first section to about 3.8 km
 *       (three phase); between 3.8 km and Q2 R1 clears on 51 in about 0.4 s
 *       to 0.5 s. It also stays above the largest transformer inrush
 *       fundamental (2.36 kA in the main suite).
 *   50BF on (150 ms, opens the upstream breaker) as in the single breaker
 *       scheme; 79 off in this scheme.
 *
 * Expected behaviour (the labels of the coordination suite):
 *   fault beyond Q2           R2 trips, Q2 opens, only the far section goes
 *                             dark; R1 picks up and resets; the tap load keeps
 *                             its supply (TRIP_R2_ONLY)
 *   fault before Q2           R1 trips, R2 sees only its load falling away
 *                             (TRIP_R1_ONLY)
 *   fault beyond Q2, Q2 jammed or R2 out of service
 *                             R1 trips after at least the grading margin
 *                             (R1_BACKUP)
 */
#ifndef GT_COORD_H
#define GT_COORD_H

#include <stdint.h>

#include "relay.h"

#define GT_COORD_MARGIN_NS 300000000LL   /* grading margin, 0.3 s */

void gt_coord_settings_r1(gt_settings_t *s);   /* upstream relay R1 at Q1 */
void gt_coord_settings_r2(gt_settings_t *s);   /* downstream relay R2 at Q2 */

#endif
