#!/bin/bash
# Start GridTrip as a sectionalised feeder with two time graded relays
# (docs/SPEC_RUNTIME.md, "Two relay coordination"):
#   gt-plant -Q 0.5        feeder with Q2 at 5 km and a tap load before it; two merging units
#                          (GTMU01 at CT1, GTMU02 at CT2)
#   gt-relay -k            R1 at the substation, graded R1 settings     /dev/gridtrip/relay
#   gt-relay -n 2          R2 at Q2, graded R2 settings                 /dev/gridtrip/relay2
#   gt-breaker             breaker IED of Q1 (upstream: the source breaker) /dev/gridtrip/breaker
#   gt-breaker -n 2        breaker IED of Q2 (upstream: Q1)             /dev/gridtrip/breaker2
# Usage: deploy/start-coord.sh <ip> [ifname]
# Extra arguments: GT_PLANT_ARGS (set it empty, GT_PLANT_ARGS=, for the plant defaults on hardware; unset it is "-s -a 8 -b 400": spin pacing, 8 ASDUs per frame, catch up to 100 ms, because the
# plant now sends two SV streams and each BPF write costs about 160 us on QEMU), GT_RELAY_ARGS,
# GT_RELAY2_ARGS, GT_BREAKER_ARGS, GT_BREAKER2_ARGS, GT_PANEL_ARGS. GT_KEEP_PANEL=1 as in start.sh.
# CPUs on a 4 CPU target: R1's SV thread on 3, the plant's sample thread on 2, R2's SV thread on 1.
# GT_STANDBY=1 runs R2 as a hot standby pair (docs/SPEC_RUNTIME.md "Standby relay"): relay a
# (-n 2 -R primary, /dev/gridtrip/relay2) and relay b (-n 2 -R standby, /dev/gridtrip/relay2-b, its SV
# thread on CPU GT_STANDBY_CPU, default 0), each restarted by gt-keep GT_KEEP_DELAY_MS (default 200) after
# it dies. GT_RELAY2_ARGS go to both R2 relays, GT_STANDBY_ARGS to relay b only.
set -euo pipefail
IP="${1:-}"; IF="${2:-${GT_IF:-vtnet0}}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip "[ifname]"
PROCS="gt-keep gt-panel gt-breaker gt-relay gt-plant"; [ "${GT_KEEP_PANEL:-0}" = 1 ] && PROCS="gt-keep gt-breaker gt-relay gt-plant"
qnx "cd $GT_DIR/bin || exit 1
for p in $PROCS; do slay -f -s TERM \$p >/dev/null 2>&1; done
i=0; while pidin -F '%N' | grep -qE '^gt-(plant|relay|breaker)' && [ \$i -lt 50 ]; do sleep 0.2; i=\$((i+1)); done
mkdir -p $GT_DIR/log $GT_DIR/records $GT_DIR/records2
start() { log=\$1; n=\$2; shift 2; ./\$n \"\$@\" </dev/null >$GT_DIR/log/\$log.out 2>&1 & }
waitdev() { i=0; while [ ! -e \$1 ] && [ \$i -lt 50 ]; do sleep 0.1; i=\$((i+1)); done; [ -e \$1 ] || { echo \"\$1 did not appear\"; cat $GT_DIR/log/*.out; exit 1; }; }
start gt-plant gt-plant -i $IF -Q 0.5 ${GT_PLANT_ARGS--s -a 8 -b 400};    waitdev /dev/gridtrip/plant
start gt-relay gt-relay -i $IF -k ${GT_RELAY_ARGS:-};               waitdev /dev/gridtrip/relay
if [ \"${GT_STANDBY:-0}\" = 1 ]; then
  ./gt-keep -d ${GT_KEEP_DELAY_MS:-200} -- ./gt-relay -i $IF -n 2 -R primary ${GT_RELAY2_ARGS:-} </dev/null >$GT_DIR/log/gt-relay2-a.out 2>&1 &
  waitdev /dev/gridtrip/relay2
  ./gt-keep -d ${GT_KEEP_DELAY_MS:-200} -- ./gt-relay -i $IF -n 2 -R standby -c ${GT_STANDBY_CPU:-0} ${GT_RELAY2_ARGS:-} ${GT_STANDBY_ARGS:-} </dev/null >$GT_DIR/log/gt-relay2-b.out 2>&1 &
  waitdev /dev/gridtrip/relay2-b
else
  start gt-relay2 gt-relay -i $IF -n 2 ${GT_RELAY2_ARGS:-};         waitdev /dev/gridtrip/relay2
fi
start gt-breaker gt-breaker -i $IF ${GT_BREAKER_ARGS:-};            waitdev /dev/gridtrip/breaker
start gt-breaker2 gt-breaker -i $IF -n 2 ${GT_BREAKER2_ARGS:-};     waitdev /dev/gridtrip/breaker2
if [ -x ./gt-panel ] && ! pidin -F '%N' | grep -q gt-panel; then start gt-panel gt-panel -a ${GT_PANEL_BIND:-127.0.0.1} ${GT_PANEL_ARGS:-}; fi
sleep 1
pidin -F '%N %b %p %J' | grep 'gt-' || true
pidin -F '%a %N %A' | grep 'gt-' 
echo started"
