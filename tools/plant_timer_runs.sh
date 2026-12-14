#!/bin/bash
# The counted runs of docs/notes/plant-timer.md. Usage: tools/plant_timer_runs.sh <ip> <run> [<run> ...]
# Runs: Q1 Q2 Q3 L1 L2 L3 L4 L5 S1 S2. Output and log in evidence/hw/2026-12-14-plant-timer/.
set -uo pipefail
IP="$1"; shift
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
EV="$ROOT/evidence/hw/2026-12-14-plant-timer"
B=$GT_DIR/bin
log() { echo "[$(date -u +%FT%TZ)] $*" | tee -a "$EV/runlog.txt"; }
cyc() { qnx "$B/gt-cyclic $*"; }
load_on() { qnx "sh $B/gt_spawn_load.sh 310 > $GT_DIR/log/spawn-load.out 2>&1 < /dev/null &"; sleep 5; qnx "pidin -F %N | grep -c sed; echo loop check" >&2; }
load_report() { sleep 8; qnx "cat $GT_DIR/log/spawn-load.out"; }

for R in "$@"; do
  case $R in
    Q1) A="-M ns -m -p 63 -c 3 -i 250 -D 300"; L=0;;
    Q2) A="-M pulse -m -p 63 -c 3 -i 250 -D 300"; L=0;;
    Q3) A="-M pulse -m -p 60 -c 2 -i 250 -D 300"; L=0;;
    L1) A="-M pulse -m -p 60 -c 2 -i 250 -D 300"; L=1;;
    L2) A="-M ns -m -p 63 -c 3 -i 250 -D 300"; L=1;;
    L3) A="-M pulse -m -p 60 -c 2 -i 250 -D 300"; L=1;;
    L4) A="-M spin -I -m -p 60 -c 2 -g 20 -D 300"; L=1;;
    L5) A="-M spin -m -p 60 -c 2 -g 20 -D 300"; L=1;;
    S1|S2|D1|D2|P1|P2|P3|P4) ;;
    *) echo "unknown run $R"; exit 2;;
  esac
  case $R in
    P1|P2)
      M=pulse; [ $R = P2 ] && M=ns
      log "counted run $R: gt-cyclic -M $M -m -p 60 -c 2 -i 250 -D 60 -e 100, a priority 61 spinner on CPU 2 for 1 s from 20 s, quiet"
      qnx "(sleep 20; $B/gt-cyclic -M spin -p 61 -c 2 -g 1000000 -D 1 > $GT_DIR/log/stall-spinner.json 2>&1) < /dev/null > /dev/null 2>&1 &"
      cyc "-M $M -m -p 60 -c 2 -i 250 -D 60 -e 100" > "$EV/$R.json" 2> "$EV/$R.txt"; rc=$?
      echo "stall spinner:" >> "$EV/$R.txt"; qnx "cat $GT_DIR/log/stall-spinner.json" | cut -c1-300 >> "$EV/$R.txt"
      log "exit $rc: $(python3 -c "import json,sys;d=json.load(open(sys.argv[1]));print('n',d['n'],'p50',d['p50_us'],'p99',d['p99_us'],'max',d['max_us'],'over100',d['over_100us'],'events after 22 s',sum(1 for e in d['events'] if e[0]>22000),'of',len(d['events']),'listed')" "$EV/$R.json" 2>&1)"
      ;;
    P3|P4)
      log "counted run $R: plant alone (gt-plant -i ena0 -s), stats_reset after 10 s, spawn load $([ $R = P3 ] && echo on || echo off), 300 s"
      bash "$ROOT/deploy/stop.sh" "$IP" > "$EV/$R.txt" 2>&1
      qnx "cd $B && ./gt-plant -i ena0 -s < /dev/null > $GT_DIR/log/gt-plant.out 2>&1 &"
      sleep 10
      qnx "echo stats_reset > /dev/gridtrip/plant"
      if [ $R = P3 ]; then load_on; sleep 295; else sleep 300; fi
      qnx "cat /dev/gridtrip/plant" > "$EV/$R.json"; rc=$?
      [ $R = P3 ] && load_report >> "$EV/$R.txt"
      bash "$ROOT/deploy/stop.sh" "$IP" >> "$EV/$R.txt" 2>&1
      log "exit $rc: $(python3 -c "import json,sys;p=json.load(open(sys.argv[1]));print('late',p['late_samples'],'of',p['samples'],'max',p['max_late_us'],'timing',json.dumps(p['timing_us']))" "$EV/$R.json" 2>&1)"
      ;;
    D1|D2)
      PA=""; [ $R = D2 ] && PA="-s"
      log "counted run $R: GT_KEY=0 stack start, plant args [$PA], 10 s, plant stats_reset, live_latency.py 200 trips"
      GT_KEY=0 GT_PLANT_ARGS="$PA" bash "$ROOT/deploy/start.sh" "$IP" ena0 > "$EV/$R-start.txt" 2>&1; log "start exit $?"
      sleep 10
      qnx "echo stats_reset > /dev/gridtrip/plant"
      python3 "$ROOT/deploy/live_latency.py" "$IP" --label "plant-timer-$R" --trips 200 --emulated no --out "$EV/$R.json" > "$EV/$R.txt" 2>&1; rc=$?
      qnx "cat /dev/gridtrip/plant" > "$EV/$R-plant-end.json"
      bash "$ROOT/deploy/stop.sh" "$IP" >> "$EV/$R.txt" 2>&1
      log "exit $rc: $(python3 -c "import json,sys;p=json.load(open(sys.argv[1]))['summary']['plant_end'];print('late',p['late_samples'],'of',p['samples'],'max',p['max_late_us'],'timing',json.dumps(p['timing_us']),'skipped',p['skipped'])" "$EV/$R.json" 2>&1)"
      ;;
    S1|S2)
      PA=""; [ $R = S2 ] && PA="-s"
      log "counted run $R: stack start, plant args [$PA], GOOSE unsigned, 10 s, plant stats_reset, spawn load, 300 s at rest"
      GT_PLANT_ARGS="$PA" bash "$ROOT/deploy/start.sh" "$IP" ena0 > "$EV/$R-start.txt" 2>&1; log "start exit $?"
      sleep 10
      qnx "echo stats_reset > /dev/gridtrip/plant"
      qnx "cat /dev/gridtrip/plant" > "$EV/$R-plant-begin.json"
      load_on
      sleep 300
      qnx "cat /dev/gridtrip/plant; echo; cat /dev/gridtrip/relay; echo; cat /dev/gridtrip/breaker; echo" > "$EV/$R.json"; rc=$?
      load_report >> "$EV/$R.txt"
      bash "$ROOT/deploy/stop.sh" "$IP" >> "$EV/$R.txt" 2>&1
      log "exit $rc"
      ;;
    *)
      if [ $L = 1 ]; then log "counted run $R: gt-cyclic $A, spawn load on"; else log "counted run $R: gt-cyclic $A, quiet"; fi
      [ $L = 1 ] && load_on
      SP=""
      if [ $R = L3 ]; then qnx "$B/gt-cyclic -M spin -p 1 -c 2 -g 1000000 -D 305 > $GT_DIR/log/idle-spinner.json 2>&1 < /dev/null &"; SP=1; fi
      cyc "$A" > "$EV/$R.json" 2> "$EV/$R.txt"; rc=$?
      [ $L = 1 ] && load_report >> "$EV/$R.txt"
      [ -n "$SP" ] && { sleep 3; echo "idle spinner:" >> "$EV/$R.txt"; qnx "cat $GT_DIR/log/idle-spinner.json" | cut -c1-400 >> "$EV/$R.txt"; }
      log "exit $rc: $(cut -c1-60 "$EV/$R.json" >/dev/null; python3 -c "import json,sys;d=json.load(open(sys.argv[1]));print('n',d['n'],'avg',d['avg_us'],'p99',d['p99_us'],'max',d['max_us'],'over250',d['over_interval'],'over100',d['over_100us'])" "$EV/$R.json" 2>&1)"
      ;;
  esac
done
