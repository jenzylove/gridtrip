#!/bin/bash
# Start GridTrip on a target booted with the GridTrip security policy
# (security/gridtrip.policy, docs/SECURITY.md): every process runs under its own security type and a
# user ID of its own, none of them root. Same order and waits as start.sh.
# Usage: deploy/start-secure.sh <ip> [ifname]
# Extra arguments per process: GT_PLANT_ARGS, GT_RELAY_ARGS, GT_BREAKER_ARGS, GT_PANEL_ARGS,
# and with the options below GT_STANDBY_ARGS (relay b), GT_RELAY2_ARGS, GT_BREAKER2_ARGS.
# The panel listens on 127.0.0.1 only (reach it with ssh -L 8080:127.0.0.1:8080 root@<ip>);
# GT_PANEL_BIND=0.0.0.0 opens it to the network.
#
#   GT_COORD=1    sectionalised feeder (as deploy/start-coord.sh): gt-plant -Q 0.5, R1 with
#                 graded settings (-k), R2 (gt-relay -n 2) and Q2's breaker IED (gt-breaker -n 2)
#   GT_STANDBY=1  R1 as a hot standby pair (as GT_STANDBY=1 deploy/start.sh): relay a (-R primary)
#                 and relay b (-R standby, SV thread on CPU GT_STANDBY_CPU, default 1), each
#                 under gt-keep
#   GT_MMS=1      gt-ied, the relay's IEC 61850 MMS server, read only, on TCP GT_MMS_PORT
#                 (default 10102 here: io-sock keeps ports below 1024 for root, and gt-ied runs
#                 as uid 2021; extra arguments GT_IED_ARGS)
#   GT_KEY=1      GOOSE authentication (-K /data/gridtrip/keys/goose.key on every relay and
#                 breaker; deploy/goose-key.sh first)
#
#   process            type            uid:gid
#   gt-plant           gt_plant_t      2010:2010
#   gt-relay (R1 a, b) gt_relay_t      2011:2011
#   gt-keep            gt_keep_t       2011:2011   its children become gt_relay_t
#   gt-breaker         gt_breaker_t    2012:2012
#   gt-relay -n 2      gt_relay2_t     2013:2013
#   gt-breaker -n 2    gt_breaker2_t   2014:2014
#   gt-panel           gt_panel_t      2020:2020
#   gt-ied             gt_ied_t        2021:2021   (GT_MMS=1)
#
# The ssh login (user_root_t) may only start these types (settypeid in the
# policy). /dev/bpf belongs to io-sock and is opened only for the IED user
# IDs (an ACL entry each); the panel's user ID gets none.
set -euo pipefail
IP="${1:-}"; IF="${2:-${GT_IF:-vtnet0}}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip "[ifname]"
KEYARG=""; [ "${GT_KEY:-0}" = 1 ] && KEYARG="-K $GT_DIR/keys/goose.key"
COORD="${GT_COORD:-0}"; STANDBY="${GT_STANDBY:-0}"
PLANT_ARGS="${GT_PLANT_ARGS:-}"; R1K=""
if [ "$COORD" = 1 ]; then PLANT_ARGS="-Q 0.5 ${GT_PLANT_ARGS:--s -a 8 -b 400}"; R1K="-k"; fi
qnx "cd $GT_DIR/bin || exit 1
for p in gt-ied gt-keep gt-panel gt-breaker gt-relay gt-plant; do slay -f -s TERM \$p >/dev/null 2>&1; done
i=0; while pidin -F '%N' | grep -q '^gt-' && [ \$i -lt 50 ]; do sleep 0.2; i=\$((i+1)); done
setfacl -m u:2010:rw,u:2011:rw,u:2012:rw,u:2013:rw,u:2014:rw /dev/bpf || exit 1
mkdir -p $GT_DIR/records $GT_DIR/records2 $GT_DIR/log
chown 2011:2011 $GT_DIR/records; chown 2013:2013 $GT_DIR/records2
start() { log=\$1; t=\$2; u=\$3; n=\$4; shift 4; on -T \$t -u \$u:\$u ./\$n \"\$@\" </dev/null >$GT_DIR/log/\$log.out 2>&1 & }
waitdev() { i=0; while [ ! -e \$1 ] && [ \$i -lt 50 ]; do sleep 0.1; i=\$((i+1)); done; [ -e \$1 ] || { echo \"\$1 did not appear\"; cat $GT_DIR/log/*.out; exit 1; }; }
start gt-plant gt_plant_t 2010 gt-plant -i $IF $PLANT_ARGS;  waitdev /dev/gridtrip/plant
if [ \"$STANDBY\" = 1 ]; then
  start gt-relay-a gt_keep_t 2011 gt-keep -d 200 -- ./gt-relay -i $IF -R primary $R1K $KEYARG ${GT_RELAY_ARGS:-};  waitdev /dev/gridtrip/relay
  start gt-relay-b gt_keep_t 2011 gt-keep -d 200 -- ./gt-relay -i $IF -R standby -c ${GT_STANDBY_CPU:-1} $R1K $KEYARG ${GT_STANDBY_ARGS:-};  waitdev /dev/gridtrip/relay-b
else
  start gt-relay gt_relay_t 2011 gt-relay -i $IF $R1K $KEYARG ${GT_RELAY_ARGS:-};  waitdev /dev/gridtrip/relay
fi
if [ \"$COORD\" = 1 ]; then
  start gt-relay2 gt_relay2_t 2013 gt-relay -i $IF -n 2 $KEYARG ${GT_RELAY2_ARGS:-};  waitdev /dev/gridtrip/relay2
fi
start gt-breaker gt_breaker_t 2012 gt-breaker -i $IF $KEYARG ${GT_BREAKER_ARGS:-};  waitdev /dev/gridtrip/breaker
if [ \"$COORD\" = 1 ]; then
  start gt-breaker2 gt_breaker2_t 2014 gt-breaker -i $IF -n 2 $KEYARG ${GT_BREAKER2_ARGS:-};  waitdev /dev/gridtrip/breaker2
fi
if [ \"${GT_MMS:-0}\" = 1 ]; then start gt-ied gt_ied_t 2021 gt-ied -p ${GT_MMS_PORT:-10102} ${GT_IED_ARGS:-}; fi
if [ -x ./gt-panel ]; then start gt-panel gt_panel_t 2020 gt-panel -a ${GT_PANEL_BIND:-127.0.0.1} ${GT_PANEL_ARGS:-}; fi
sleep 1
pidin -F '%N %b %p %J' | grep 'gt-'
pidin -f an_ | grep 'gt-'
echo started"
