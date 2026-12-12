#!/bin/bash
# Cross build gt-plant, gt-relay, gt-breaker (and gt-panel when present) for QNX 8.0.
# Usage: deploy/build-qnx.sh [x86_64|aarch64le]
# Needs the QNX SDP (sourced from $QNX_SDP, default ~/qnx800) and the ported
# libiec61850 from port/build.sh. GT_UPSTREAM_DIR names its source tree
# (default third_party/libiec61850); it is built here if missing.
set -euo pipefail
ARCH="${1:-x86_64}"
case "$ARCH" in x86_64|aarch64le) ;; *) echo "arch must be x86_64 or aarch64le" >&2; exit 2;; esac
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="${GT_UPSTREAM_DIR:-$ROOT/third_party/libiec61850}"
source "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null
if [ ! -f "$SRC/build-qnx-$ARCH/src/libiec61850.a" ]; then
  GT_UPSTREAM_DIR="$SRC" bash "$ROOT/port/build.sh" "$ARCH"
fi
OUT="${GT_BUILD_DIR:-$ROOT/build/qnx-$ARCH}"
cmake -S "$ROOT" -B "$OUT" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ROOT/port/cmake/qnx-$ARCH.cmake" \
  -DGT_IEC61850_DIR="$SRC/build-qnx-$ARCH" >/dev/null
cmake --build "$OUT"
ls -l "$OUT"/gt-* | awk '{print $5, $9}'
