#!/bin/bash
# Start the GridTrip processes on the target in dependency order and wait for
# their resource managers. Usage: deploy/start.sh <ip> [ifname]
# GT_KEEP_PANEL=1 leaves a running gt-panel alone (starts it only if it is not running).
# Extra arguments per process: GT_PLANT_ARGS, GT_RELAY_ARGS, GT_BREAKER_ARGS, GT_PANEL_ARGS.
# The panel listens on 127.0.0.1 only (reach it with ssh -L 8080:127.0.0.1:8080 root@<ip>);
# GT_PANEL_BIND=0.0.0.0 opens it to the network.
set -euo pipefail
IP="${1:-}"; IF="${2:-${GT_IF:-vtnet0}}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip "[ifname]"
PROCS="gt-panel gt-breaker gt-relay gt-plant"; [ "${GT_KEEP_PANEL:-0}" = 1 ] && PROCS="gt-breaker gt-relay gt-plant"
qnx "cd $GT_DIR/bin || exit 1
for p in $PROCS; do slay -f -s TERM \$p >/dev/null 2>&1; done
sleep 1
start() { n=\$1; shift; ./\$n \"\$@\" </dev/null >$GT_DIR/log/\$n.out 2>&1 & }
waitdev() { i=0; while [ ! -e \$1 ] && [ \$i -lt 50 ]; do sleep 0.1; i=\$((i+1)); done; [ -e \$1 ] || { echo \"\$1 did not appear\"; cat $GT_DIR/log/*.out; exit 1; }; }
start gt-plant -i $IF ${GT_PLANT_ARGS:-};     waitdev /dev/gridtrip/plant
start gt-relay -i $IF ${GT_RELAY_ARGS:-};     waitdev /dev/gridtrip/relay
start gt-breaker -i $IF ${GT_BREAKER_ARGS:-}; waitdev /dev/gridtrip/breaker
if [ -x ./gt-panel ] && ! pidin -F '%N' | grep -q gt-panel; then start gt-panel -a ${GT_PANEL_BIND:-127.0.0.1} ${GT_PANEL_ARGS:-}; fi
sleep 1
pidin -F '%N %b %p %J' | grep 'gt-' 
echo started"
