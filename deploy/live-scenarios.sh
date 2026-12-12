#!/bin/bash
# Run the live scenario set against a running GridTrip on QNX (deploy/start.sh first).
# Usage: deploy/live-scenarios.sh <ip> [label]   (label default qemu; result in evidence/live/<date>-<label>.json)
# GT_REPEAT51=<n> adds n repeats of a 51 band fault with operate times against the curve.
# Set GT_EMULATED=no on real hardware so timings are not labelled emulated.
set -euo pipefail
IP="${1:-}"; LABEL="${2:-qemu}"
[ -n "$IP" ] || { echo "usage: $0 <ip> [label]" >&2; exit 2; }
# GT_STANDBY_RUNS=<n> runs the standby relay scenario instead (deploy/live_standby.py; needs
# GT_STANDBY=1 deploy/start.sh): n kills of the active relay mid fault, GT_STANDBY_BASE (default n)
# runs with no kill, result in evidence/live/<date>-<label>.json (label default standby).
if [ -n "${GT_STANDBY_RUNS:-}" ]; then
  exec python3 "$(cd "$(dirname "$0")" && pwd)/live_standby.py" "$IP" --label "${2:-standby}" --runs "$GT_STANDBY_RUNS" \
    --baseline "${GT_STANDBY_BASE:-$GT_STANDBY_RUNS}" --delay-ms "${GT_KILL_DELAY_MS:-150}" --emulated "${GT_EMULATED:-yes}"
fi
exec python3 "$(cd "$(dirname "$0")" && pwd)/live_scenarios.py" "$IP" --label "$LABEL" --emulated "${GT_EMULATED:-yes}" --repeat51 "${GT_REPEAT51:-0}"
