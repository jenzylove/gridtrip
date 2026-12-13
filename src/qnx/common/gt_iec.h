/*
 * GridTrip: IEC 61850 identities shared by gt-plant, gt-relay and gt-breaker
 * (docs/SPEC_RUNTIME.md, "Network identities").
 */
#ifndef GT_IEC_H
#define GT_IEC_H

#include <stdint.h>

/* Sampled Values, IEC 61850-9-2LE style, one ASDU per frame */
#define GT_SV_ETHERTYPE     0x88BA
#define GT_SV_ID            "GTMU01"
#define GT_SV_APPID         0x4000
#define GT_SV_DST           { 0x01, 0x0C, 0xCD, 0x04, 0x00, 0x01 }
#define GT_SV_VLAN_PRIO     4
#define GT_SV_VLAN_ID       0
#define GT_SV_CONFREV       1
#define GT_SV_SMPCNT_WRAP   4000            /* smpCnt 0..3999, one second at 4000 samples/s */
/* Dataset, 9-2LE order: IA IB IC IN VA VB VC VN, each INT32 followed by its
 * 32 bit quality. Currents in 1 mA, voltages in 10 mV (9-2LE scaling). The
 * subscriber reads value k at byte offset 8 k. */
#define GT_SV_NVAL          8
#define GT_SV_OFF(k)        (8 * (k))
#define GT_SV_I_SCALE       1000.0          /* counts per ampere */
#define GT_SV_V_SCALE       100.0           /* counts per volt */

/* GOOSE common */
#define GT_GOOSE_ETHERTYPE  0x88B8
#define GT_GOOSE_VLAN_PRIO  4
#define GT_GOOSE_VLAN_ID    0
#define GT_GOOSE_TAL_MS     2000            /* timeAllowedToLive */
#define GT_GOOSE_T0_MS      2               /* first retransmission after a change */
#define GT_GOOSE_HB_MS      1000            /* heartbeat, retransmission ceiling */

/* Relay GOOSE: [Trip, Close, BFTrip, Element, Lockout] */
#define GT_RELAY_GOCBREF    "GTRELAY01LD0/LLN0$GO$Trip"
#define GT_RELAY_DATSET     "GTRELAY01LD0/LLN0$TripDs"
#define GT_RELAY_GOID       "GTRELAY01"
#define GT_RELAY_APPID      0x0001
#define GT_RELAY_DST        { 0x01, 0x0C, 0xCD, 0x01, 0x00, 0x01 }
enum { GT_RG_TRIP, GT_RG_CLOSE, GT_RG_BFTRIP, GT_RG_ELEMENT, GT_RG_LOCKOUT, GT_RG_N };

/* Hot standby relay (gt-relay -R, docs/SPEC_RUNTIME.md "Standby relay"):
 * instance b publishes the same dataset on a control block of its own, and
 * only while it is the active relay. */
#define GT_RELAYB_GOCBREF   "GTRELAY1BLD0/LLN0$GO$Trip"
#define GT_RELAYB_DATSET    "GTRELAY1BLD0/LLN0$TripDs"
#define GT_RELAYB_GOID      "GTRELAY1B"
#define GT_RELAYB_APPID     0x0011
#define GT_RELAYB_DST       { 0x01, 0x0C, 0xCD, 0x01, 0x00, 0x11 }

/* Breaker GOOSE: [OwnClosed, UpstreamClosed, Jammed] */
#define GT_BRK_GOCBREF      "GTBRK01LD0/LLN0$GO$Pos"
#define GT_BRK_DATSET       "GTBRK01LD0/LLN0$PosDs"
#define GT_BRK_GOID         "GTBRK01"
#define GT_BRK_APPID        0x0002
#define GT_BRK_DST          { 0x01, 0x0C, 0xCD, 0x01, 0x00, 0x02 }
enum { GT_BG_OWN, GT_BG_UP, GT_BG_JAM, GT_BG_N };

/* Sectionalising point Q2 (gt_inst.h): merging unit at CT2, relay R2, breaker IED for Q2 */
#define GT_SV2_ID           "GTMU02"
#define GT_SV2_APPID        0x4001
#define GT_SV2_DST          { 0x01, 0x0C, 0xCD, 0x04, 0x00, 0x02 }
#define GT_RELAY2_GOCBREF   "GTRELAY02LD0/LLN0$GO$Trip"
#define GT_RELAY2_DATSET    "GTRELAY02LD0/LLN0$TripDs"
#define GT_RELAY2_GOID      "GTRELAY02"
#define GT_RELAY2_APPID     0x0003
#define GT_RELAY2_DST       { 0x01, 0x0C, 0xCD, 0x01, 0x00, 0x03 }
/* R2's hot standby relay (gt-relay -n 2 -R standby): its own control block, as GTRELAY1B for R1 */
#define GT_RELAY2B_GOCBREF  "GTRELAY2BLD0/LLN0$GO$Trip"
#define GT_RELAY2B_DATSET   "GTRELAY2BLD0/LLN0$TripDs"
#define GT_RELAY2B_GOID     "GTRELAY2B"
#define GT_RELAY2B_APPID    0x0012
#define GT_RELAY2B_DST      { 0x01, 0x0C, 0xCD, 0x01, 0x00, 0x12 }
#define GT_BRK2_GOCBREF     "GTBRK02LD0/LLN0$GO$Pos"
#define GT_BRK2_DATSET      "GTBRK02LD0/LLN0$PosDs"
#define GT_BRK2_GOID        "GTBRK02"
#define GT_BRK2_APPID       0x0004
#define GT_BRK2_DST         { 0x01, 0x0C, 0xCD, 0x01, 0x00, 0x04 }

#define GT_GOOSE_CONFREV    1

#endif
