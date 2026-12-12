#!/bin/bash
# Run the live scenario set against a running GridTrip on QNX (deploy/start.sh first).
# Usage: deploy/live-scenarios.sh <ip> [label]   (label default qemu; result in evidence/live/<date>-<label>.json)
# GT_REPEAT51=<n> adds n repeats of a 51 band fault with operate times against the curve.
# Set GT_EMULATED=no on real hardware so timings are not labelled emulated.
set -euo pipefail
IP="${1:-}"; LABEL="${2:-qemu}"
[ -n "$IP" ] || { echo "usage: $0 <ip> [label]" >&2; exit 2; }
exec python3 "$(cd "$(dirname "$0")" && pwd)/live_scenarios.py" "$IP" --label "$LABEL" --emulated "${GT_EMULATED:-yes}" --repeat51 "${GT_REPEAT51:-0}"
