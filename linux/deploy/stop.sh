#!/bin/bash
# GridTrip Linux build: stop the processes (run as root on the Linux machine).
for p in gt-keep gt-breaker gt-relay gt-plant gt-load; do pkill -TERM -x $p 2>/dev/null; done
sleep 1
for p in gt-keep gt-breaker gt-relay gt-plant gt-load; do pkill -KILL -x $p 2>/dev/null; done
echo stopped
