/*
 * GridTrip: hot standby relays (gt-relay -R primary|standby).
 *
 * Two gt-relay processes run on the same Sampled Values stream and both
 * compute protection on every sample. Only the active one publishes its
 * GOOSE; the standby keeps its publisher silent (gt_gpub_t start_silent)
 * while tracking the same values. The standby watches the active relay with
 * QNX message passing (gt_msg.h, GT_PEER_MSG_*):
 *
 *   death     a MsgSend(WATCH) held unanswered by the active relay; the
 *             kernel fails it the moment the active process dies
 *   hang      a heartbeat pulse the active relay's SV thread delivers every
 *             hb_every samples (MsgDeliverEvent), carrying the sample count
 *             it has reached; the standby's SV thread compares it with its
 *             own and takes over when the active relay stays more than
 *             hb_miss samples behind for hb_ms, then tells the silent relay
 *             to step down
 *   stop      a SIGTERM'd active relay goes silent and answers the WATCH,
 *             so a planned stop hands over at once
 *
 * no_watch (gt-relay -W0) leaves the WATCH out: the standby then finds a
 * dead relay only by its missing heartbeat, as a pair built without QNX
 * message passing would. For measuring what the death notice saves.
 *
 * Taking over means gt_gpub_enable(): the standby's current values go out
 * at once as a new GOOSE state. A relay that starts while its peer is
 * active stays standby, whatever its -R preference, so a restarted relay
 * rejoins without a second trip.
 */
#ifndef GT_RELAY_PEER_H
#define GT_RELAY_PEER_H

#include <stdint.h>

#include "gt_json.h"
#include "gt_msg.h"

typedef struct {
    char self;                         /* 'a' or 'b' */
    int prefer_active;                 /* -R primary: active when no active peer is found */
    int hb_every;                      /* samples between heartbeats */
    int hb_miss;                       /* samples the active relay may lag behind the standby ... */
    int hb_ms;                         /* ... for this long before the standby takes over */
    int prio;                          /* priority of the peer threads */
    uint64_t (*go_active)(int *trip);  /* publish now; *trip = Trip in the first frame; ClockCycles after it, 0 if nothing sent */
    void (*go_standby)(void);          /* stop publishing */
    const char *name_a, *name_b;       /* name_attach names of relay a and b (gt_msg.h), per instance */
    int no_watch;                      /* 1: no WATCH, heartbeat only (gt-relay -W0) */
} gt_peer_cfg_t;

int  gt_peer_start(const gt_peer_cfg_t *c);
int  gt_peer_role(void);               /* GT_PEER_ROLE_* */
#define GT_PEER_CNT_WRAP 4000
void gt_peer_on_sample(int cnt);       /* SV thread, once per sample: cnt = smpCnt of the sample (0..3999) */
void gt_peer_stop(void);               /* before exit: go silent and hand over */
void gt_peer_json(gt_json_t *j);       /* "redundancy":{...} */

#endif
