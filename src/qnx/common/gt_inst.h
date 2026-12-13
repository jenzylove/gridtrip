/*
 * GridTrip: IED instance identities for the sectionalised feeder
 * (docs/SPEC_RUNTIME.md, "Two relay coordination").
 *
 * Instance 1 is the substation bay: merging unit GTMU01, relay R1
 * (GTRELAY01), breaker IED for Q1 (GTBRK01), exactly the identities of
 * gt_iec.h. Instance 2 is the sectionalising point at Q2: merging unit
 * GTMU02 (published by the same gt-plant from CT2), relay R2 (GTRELAY02) and
 * the breaker IED for Q2 (GTBRK02), whose "upstream" breaker is Q1.
 * gt-relay and gt-breaker take -n <1|2>; gt-plant publishes GTMU02 when it
 * runs the sectionalised feeder (-Q).
 */
#ifndef GT_INST_H
#define GT_INST_H

#include <stdint.h>

typedef struct {
    int n;                                      /* 1 or 2 */
    const char *sv_id; uint16_t sv_appid; uint8_t sv_dst[6];
    const char *relay_gocbref, *relay_datset, *relay_goid; uint16_t relay_appid; uint8_t relay_dst[6];
    const char *brk_gocbref, *brk_datset, *brk_goid; uint16_t brk_appid; uint8_t brk_dst[6];
    const char *dev_relay, *dev_events, *dev_breaker;
    const char *ied;                            /* relay IED name (COMTRADE device) */
    const char *own_name, *up_name;             /* breakers in plain words */
    /* hot standby relay b of this instance (gt-relay -R standby) and the pair's names (gt_msg.h) */
    const char *relayb_gocbref, *relayb_datset, *relayb_goid; uint16_t relayb_appid; uint8_t relayb_dst[6];
    const char *dev_relay_b, *dev_events_b, *log_b;
    const char *peer_a, *peer_b;
    /* plant mechanism commands (gt_msg.h) for this breaker IED's own and upstream breaker */
    uint16_t open_own, close_own, open_up, close_up;
} gt_inst_t;

/* Identities of instance n (1 or 2); NULL for anything else. */
const gt_inst_t *gt_inst_get(int n);

#endif
