/* GridTrip: constants shared by every core module (docs/SPEC.md). */
#ifndef GT_CONST_H
#define GT_CONST_H

#define GT_F0_HZ        50.0        /* nominal frequency */
#define GT_SPC          80          /* samples per cycle (IEC 61850-9-2LE protection) */
#define GT_FS_HZ        4000.0      /* GT_F0_HZ * GT_SPC */
#define GT_TS_NS        250000LL    /* sample period in ns */

#endif
