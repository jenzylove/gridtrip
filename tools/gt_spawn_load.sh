#!/bin/sh
# The process churn the latency runner (deploy/live_latency.py) puts on the target:
# a shell loop that forks a command substitution and spawns sed on a node every 2 ms.
# Used by docs/notes/plant-timer.md to reproduce plant timer stalls without the stack.
# Usage (on the target): gt_spawn_load.sh <seconds> [file]
DUR=${1:-300}; F=${2:-/data/gridtrip/timer/node.json}
[ -f "$F" ] || { mkdir -p "$(dirname "$F")"; echo '{"open_own":0,"ar_state":"READY"}' > "$F"; }
end=$(( $(date +%s) + DUR )); n=0
while [ "$(date +%s)" -lt "$end" ]; do
  x=$(sed -n 's/.*"open_own":\([0-9]*\).*/\1/p' "$F")
  sleep 0.002
  n=$((n+1))
done
echo "spawn load: $n loops in $DUR s"
