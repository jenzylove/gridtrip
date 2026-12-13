#!/bin/bash
# Start the GridTrip processes on the target in dependency order and wait for
# their resource managers. Usage: deploy/start.sh <ip> [ifname]
# GT_KEEP_PANEL=1 leaves a running gt-panel alone (starts it only if it is not running).
# Extra arguments per process: GT_PLANT_ARGS, GT_RELAY_ARGS, GT_BREAKER_ARGS, GT_PANEL_ARGS.
# The panel listens on 127.0.0.1 only (reach it with ssh -L 8080:127.0.0.1:8080 root@<ip>);
# GT_PANEL_BIND=0.0.0.0 opens it to the network.
# GT_STANDBY=1 runs a hot standby pair (docs/SPEC_RUNTIME.md "Standby relay"): relay a
# (-R primary) and relay b (-R standby, /dev/gridtrip/relay-b, its SV thread on CPU
# GT_STANDBY_CPU, default 1), each restarted by gt-keep if it dies. GT_STANDBY_ARGS are
# extra arguments for relay b (GT_RELAY_ARGS go to relay a). GOOSE authentication: deploy/goose-key.sh <ip>, then GT_KEY=1.
# GT_MMS=1 also starts gt-ied, the relay's IEC 61850 MMS server (read only, TCP GT_MMS_PORT, default 102;
# extra arguments GT_IED_ARGS). Any IEC 61850 client can then browse the relay: deploy/live_mms.sh.
set -euo pipefail
IP="${1:-}"; IF="${2:-${GT_IF:-vtnet0}}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip "[ifname]"
PROCS="gt-ied gt-keep gt-panel gt-breaker gt-relay gt-plant"; [ "${GT_KEEP_PANEL:-0}" = 1 ] && PROCS="gt-ied gt-keep gt-breaker gt-relay gt-plant"
KEYARG=""; [ "${GT_KEY:-0}" = 1 ] && KEYARG="-K $GT_DIR/keys/goose.key"
qnx "cd $GT_DIR/bin || exit 1
for p in $PROCS; do slay -f -s TERM \$p >/dev/null 2>&1; done
sleep 1
start() { n=\$1; shift; ./\$n \"\$@\" </dev/null >$GT_DIR/log/\$n.out 2>&1 & }
waitdev() { i=0; while [ ! -e \$1 ] && [ \$i -lt 50 ]; do sleep 0.1; i=\$((i+1)); done; [ -e \$1 ] || { echo \"\$1 did not appear\"; cat $GT_DIR/log/*.out; exit 1; }; }
start gt-plant -i $IF ${GT_PLANT_ARGS:-};     waitdev /dev/gridtrip/plant
if [ \"${GT_STANDBY:-0}\" = 1 ]; then
  ./gt-keep -d 200 -- ./gt-relay -i $IF -R primary $KEYARG ${GT_RELAY_ARGS:-} </dev/null >$GT_DIR/log/gt-relay-a.out 2>&1 &
  waitdev /dev/gridtrip/relay
  ./gt-keep -d 200 -- ./gt-relay -i $IF -R standby -c ${GT_STANDBY_CPU:-1} $KEYARG ${GT_STANDBY_ARGS:-} </dev/null >$GT_DIR/log/gt-relay-b.out 2>&1 &
  waitdev /dev/gridtrip/relay-b
else
  start gt-relay -i $IF $KEYARG ${GT_RELAY_ARGS:-};     waitdev /dev/gridtrip/relay
fi
start gt-breaker -i $IF $KEYARG ${GT_BREAKER_ARGS:-}; waitdev /dev/gridtrip/breaker
if [ \"${GT_MMS:-0}\" = 1 ]; then start gt-ied -p ${GT_MMS_PORT:-102} ${GT_IED_ARGS:-}; fi
if [ -x ./gt-panel ] && ! pidin -F '%N' | grep -q gt-panel; then start gt-panel -a ${GT_PANEL_BIND:-127.0.0.1} ${GT_PANEL_ARGS:-}; fi
sleep 1
pidin -F '%N %b %p %J' | grep 'gt-' 
echo started"
