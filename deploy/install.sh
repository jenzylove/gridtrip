#!/bin/bash
# Copy the QNX binaries (and the front panel web/ if present) to the target.
# Usage: deploy/install.sh <ip> [x86_64|aarch64le]
# GT_KEEP_PANEL=1 leaves a running gt-panel and the web files alone.
set -euo pipefail
IP="${1:-}"; ARCH="${2:-x86_64}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip "[x86_64|aarch64le]"
B="${GT_BUILD_DIR:-$ROOT/build/qnx-$ARCH}"
BINS=("$B/gt-plant" "$B/gt-relay" "$B/gt-breaker")
KEEP="${GT_KEEP_PANEL:-0}"
PROCS="gt-ied gt-keep gt-panel gt-breaker gt-relay gt-plant"; RMBIN="gt-*"
if [ "$KEEP" = 1 ]; then PROCS="gt-ied gt-keep gt-breaker gt-relay gt-plant"; RMBIN="gt-plant gt-relay gt-breaker"
elif [ -f "$B/src/qnx/panel/gt-panel" ]; then BINS+=("$B/src/qnx/panel/gt-panel"); fi
[ -f "$B/gt-attack" ] && BINS+=("$B/gt-attack")   # security test tool (docs/SECURITY.md), never started by start.sh
for x in gt-failover gt-keep; do [ -f "$B/$x" ] && BINS+=("$B/$x"); done   # standby relay tools (docs/SPEC_RUNTIME.md)
[ -f "$B/gt-ied" ] && BINS+=("$B/gt-ied")   # MMS server (GT_MMS=1 deploy/start.sh)
for b in "${BINS[@]}"; do [ -f "$b" ] || { echo "missing $b: run deploy/build-qnx.sh $ARCH first" >&2; exit 1; }; done
qnx "mkdir -p $GT_DIR/bin $GT_DIR/www $GT_DIR/records $GT_DIR/log; for p in $PROCS; do slay -f -s TERM \$p >/dev/null 2>&1; done; sleep 1; cd $GT_DIR/bin && rm -f $RMBIN"
qcp "${BINS[@]}" "$GT_USER@$IP:$GT_DIR/bin/"
if [ "$KEEP" != 1 ] && [ -d "$ROOT/web" ] && [ -n "$(ls -A "$ROOT/web" 2>/dev/null)" ]; then
  qcp -r "$ROOT/web/." "$GT_USER@$IP:$GT_DIR/www/"
  echo "web/ copied to $GT_DIR/www"
fi
qnx "ls -l $GT_DIR/bin"
