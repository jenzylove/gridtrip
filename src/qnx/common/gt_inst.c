/* GridTrip: IED instance identities, see gt_inst.h. */
#include <stddef.h>

#include "gt_iec.h"
#include "gt_inst.h"
#include "gt_msg.h"

static const gt_inst_t inst[2] = {
    { 1, GT_SV_ID, GT_SV_APPID, GT_SV_DST,
      GT_RELAY_GOCBREF, GT_RELAY_DATSET, GT_RELAY_GOID, GT_RELAY_APPID, GT_RELAY_DST,
      GT_BRK_GOCBREF, GT_BRK_DATSET, GT_BRK_GOID, GT_BRK_APPID, GT_BRK_DST,
      "/dev/gridtrip/relay", "/dev/gridtrip/events", "/dev/gridtrip/breaker",
      "GTRELAY01", "feeder breaker Q1", "upstream breaker",
      GT_RELAYB_GOCBREF, GT_RELAYB_DATSET, GT_RELAYB_GOID, GT_RELAYB_APPID, GT_RELAYB_DST,
      "/dev/gridtrip/relay-b", "/dev/gridtrip/events-b", "gt-relay-b", GT_RELAY_PEER_A, GT_RELAY_PEER_B,
      GT_BRK_OPEN_OWN, GT_BRK_CLOSE_OWN, GT_BRK_OPEN_UPSTREAM, GT_BRK_CLOSE_UPSTREAM },
    { 2, GT_SV2_ID, GT_SV2_APPID, GT_SV2_DST,
      GT_RELAY2_GOCBREF, GT_RELAY2_DATSET, GT_RELAY2_GOID, GT_RELAY2_APPID, GT_RELAY2_DST,
      GT_BRK2_GOCBREF, GT_BRK2_DATSET, GT_BRK2_GOID, GT_BRK2_APPID, GT_BRK2_DST,
      "/dev/gridtrip/relay2", "/dev/gridtrip/events2", "/dev/gridtrip/breaker2",
      "GTRELAY02", "sectionalising breaker Q2", "feeder breaker Q1",
      GT_RELAY2B_GOCBREF, GT_RELAY2B_DATSET, GT_RELAY2B_GOID, GT_RELAY2B_APPID, GT_RELAY2B_DST,
      "/dev/gridtrip/relay2-b", "/dev/gridtrip/events2-b", "gt-relay2-b", GT_RELAY2_PEER_A, GT_RELAY2_PEER_B,
      GT_BRK_OPEN_Q2, GT_BRK_CLOSE_Q2, GT_BRK_OPEN_OWN, GT_BRK_CLOSE_OWN },
};

const gt_inst_t *gt_inst_get(int n)
{
    return n == 1 || n == 2 ? &inst[n - 1] : NULL;
}
