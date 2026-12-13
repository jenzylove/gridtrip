#!/bin/bash
# GridTrip Linux build: start the processes on this machine, as deploy/start.sh does on QNX.
# Run as root on the Linux machine. Usage: linux/deploy/start.sh [ifname]
# Same variables as deploy/start.sh: GT_STANDBY=1 (hot standby pair under gt-keep, relay b's
# SV thread on GT_STANDBY_CPU, default 1), GT_KEY=1 (GOOSE signed), GT_PLANT_ARGS,
# GT_RELAY_ARGS, GT_STANDBY_ARGS, GT_BREAKER_ARGS.
# GT_STACK_KB: default thread stack size for every process (ulimit -s; Linux default 8192).
# GT_DEATH=futex: the relays also watch each other with a robust mutex (gt_relay_peer_linux.c).
set -u
if [ -n "${GT_DEATH:-}" ]; then export GT_DEATH; fi
if [ -n "${GT_STACK_KB:-}" ]; then ulimit -s "$GT_STACK_KB" || exit 1; fi
IF="${1:-${GT_IF:-ens5}}"
GT_DIR=/data/gridtrip
cd $GT_DIR/bin || exit 1
mkdir -p $GT_DIR/log
KEYARG=""; [ "${GT_KEY:-0}" = 1 ] && KEYARG="-K $GT_DIR/keys/goose.key"
for p in gt-keep gt-breaker gt-relay gt-plant; do pkill -TERM -x $p 2>/dev/null; done
sleep 1
for p in gt-keep gt-breaker gt-relay gt-plant; do pkill -KILL -x $p 2>/dev/null; done
start() { n=$1; shift; ./$n "$@" </dev/null >$GT_DIR/log/$n.out 2>&1 & }
waitdev() { i=0; while [ ! -S /run/gridtrip/$1 ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done; [ -S /run/gridtrip/$1 ] || { echo "/run/gridtrip/$1 did not appear"; tail -5 $GT_DIR/log/*.out; exit 1; }; }
rm -f /run/gridtrip/*
start gt-plant -i $IF ${GT_PLANT_ARGS:-};     waitdev plant
if [ "${GT_STANDBY:-0}" = 1 ]; then
  ./gt-keep -d 200 -- ./gt-relay -i $IF -R primary $KEYARG ${GT_RELAY_ARGS:-} </dev/null >$GT_DIR/log/gt-relay-a.out 2>&1 &
  waitdev relay
  ./gt-keep -d 200 -- ./gt-relay -i $IF -R standby -c ${GT_STANDBY_CPU:-1} $KEYARG ${GT_STANDBY_ARGS:-} </dev/null >$GT_DIR/log/gt-relay-b.out 2>&1 &
  waitdev relay-b
else
  start gt-relay -i $IF $KEYARG ${GT_RELAY_ARGS:-};     waitdev relay
fi
start gt-breaker -i $IF $KEYARG ${GT_BREAKER_ARGS:-}; waitdev breaker
sleep 1
ps -eLo pid,tid,cls,rtprio,psr,comm,args | grep -E 'gt-(plant|relay|breaker|keep)' | grep -v grep
echo started
