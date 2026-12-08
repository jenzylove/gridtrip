#!/bin/bash
# Copy the QNX binaries (and the front panel web/ if present) to the target.
# Usage: deploy/install.sh <ip> [x86_64|aarch64le]
set -euo pipefail
IP="${1:-}"; ARCH="${2:-x86_64}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip "[x86_64|aarch64le]"
B="${GT_BUILD_DIR:-$ROOT/build/qnx-$ARCH}"
BINS=("$B/gt-plant" "$B/gt-relay" "$B/gt-breaker")
[ -f "$B/src/qnx/panel/gt-panel" ] && BINS+=("$B/src/qnx/panel/gt-panel")
for b in "${BINS[@]}"; do [ -f "$b" ] || { echo "missing $b: run deploy/build-qnx.sh $ARCH first" >&2; exit 1; }; done
qnx "mkdir -p $GT_DIR/bin $GT_DIR/www $GT_DIR/records $GT_DIR/log; for p in gt-panel gt-breaker gt-relay gt-plant; do slay -f -s TERM \$p >/dev/null 2>&1; done; sleep 1; rm -f $GT_DIR/bin/gt-*"
qcp "${BINS[@]}" "$GT_USER@$IP:$GT_DIR/bin/"
if [ -d "$ROOT/web" ] && [ -n "$(ls -A "$ROOT/web" 2>/dev/null)" ]; then
  qcp -r "$ROOT/web/." "$GT_USER@$IP:$GT_DIR/www/"
  echo "web/ copied to $GT_DIR/www"
fi
qnx "ls -l $GT_DIR/bin"
