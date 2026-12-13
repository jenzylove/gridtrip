#!/bin/bash
# Stop the GridTrip processes (SIGTERM, clean shutdown). Usage: deploy/stop.sh <ip>
set -euo pipefail
IP="${1:-}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip
qnx "for p in gt-ied gt-keep gt-panel gt-breaker gt-relay gt-plant; do slay -f -s TERM \$p >/dev/null 2>&1; done; sleep 1; pidin -F '%N' | grep 'gt-' || echo stopped"
