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
 * Fault levels from the feeder model (steady state, bolted, loads in; CT1
 * at R1 / CT2 at R2, from tools/gt_scenarios --coord, which prints the
 * steady currents of every case):
 *
 *   at the substation bus        3PH 13.0 kA at CT1
 *   at Q2 (5 km)                 3PH 2406 A / 2406 A (the bolted fault at Q2
 *                                collapses the tap's voltage, so CT1 = CT2),
 *                                BC 2143 / 2112 A, AG 1583 / 1531 A
 *   at 7.5 km                    3PH 1708 / 1674 A, AG 1127 / 1059 A
 *   at the line end (10 km)      3PH 1336 / 1283 A, BC 1213 / 1138 A,
 *                                AG 888 / 811 A
 *
 * R2, the downstream relay (protects 5 km to 10 km):
 *   51  pickup 250 A, IEC SI, TMS 0.05. Load through Q2 is about 115 A, so
 *       250 A leaves twice the load for cold load pickup; the smallest
 *       bolted fault in its section (AG at the line end, 811 A at CT2) is 3.2
 *       times pickup, so R2 sees every bolted fault and earth faults through
 *       several ohms (AG at the line end through 5 ohm: 614 A). TMS 0.05 is the lowest practical setting: nothing
 *       downstream has to be graded with it (the far load is a distribution
 *       transformer whose own fuses are not modelled).
 *   50  1500 A, instantaneous. Covers its own section from Q2 to about 8.6 km
 *       for a three phase fault (1674 A at 7.5 km, 1283 A at 10 km). Nothing beyond R2 needs selectivity, so the
 *       high set can reach as far as it likes.
 *   50BF off. A mid line recloser has no intertrip channel back to the
 *       substation; its backup is R1 by time grading. (The runtime still
 *       routes an R2 BF command to Q1 if someone enables it.)
 *   79  off in this scheme: the suite and the live runs isolate grading.
 *
 * R1, the upstream relay (protects 0 to 5 km, backs up 5 km to 10 km):
 *   51  pickup 400 A, IEC SI, TMS 0.125 (the single breaker default is 0.10).
 *       400 A is above the 236 A feeder load with margin, and the smallest
 *       bolted fault R1 must back up (AG at the line end, 888 A at CT1) is
 *       2.2 times pickup.
 *       The TMS is set by grading against R2 at the highest current both
 *       relays can see, the maximum fault level at Q2 (2406 A), using R2's
 *       inverse curve, not its high set (the high set is an extra; the
 *       grading must hold without it):
 *         R2 51 at 2406 A (9.62 x 250 A):  0.05  x 0.14 / (9.62^0.02 - 1) = 0.151 s
 *         R1 51 at 2406 A (6.02 x 400 A):  0.125 x 0.14 / (6.02^0.02 - 1) = 0.479 s
 *       margin 0.328 s, above the 0.3 s grading margin (breaker 40 ms plus
 *       arcing to the current zero up to 10 ms, relay and CT errors, and a
 *       safety allowance). With the single breaker default TMS 0.10 the
 *       margin there would be 0.232 s: too little, hence 0.125. At lower
 *       currents the SI curves diverge and the margin grows (0.60 s for AG
 *       at 7.5 km, 0.79 s for AG at the line end); where R2's high set
 *       operates it is larger still. Measured on the closed loop (suite,
 *       Q2 jammed, every fault beyond Q2): smallest margin 488.5 ms, with
 *       R2 on its high set at Q2; smallest with R2 on its curve 497.75 ms.
 *   50  3000 A, instantaneous. Must not overreach Q2: the largest fault R1
 *       can see beyond Q2 is the 3PH fault right at Q2, 2406 A, so 3000 A is
 *       1.25 times that (room for the one cycle DFT, DC offset and model
 *       error; the suite tries that fault at 12 inception angles and R1's 50
 *       never picks up). It covers the first section to about 3.8 km (three
 *       phase); between 3.8 km and Q2 R1 clears on 51 (477 ms for 3PH at
 *       4.5 km). It also stays above the largest transformer inrush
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
