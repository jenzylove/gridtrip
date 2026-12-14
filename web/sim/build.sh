#!/bin/bash
# Builds web/sim/gt_sim.wasm from the relay core: the same C files QNX runs.
# Needs clang and wasm-ld with the wasm32 target and wasi-libc (Ubuntu: clang-18 lld-18 wasi-libc libclang-rt-18-dev-wasm32).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CC="${CC:-clang-18}"
SYSROOT="${WASI_SYSROOT:-/usr}"
"$CC" --target=wasm32-wasi --sysroot="$SYSROOT" -O2 -std=c11 -fvisibility=hidden \
  -I"$ROOT/src/core" -nostartfiles -Wl,--no-entry -Wl,--strip-all -fuse-ld="${LD:-lld}" \
  "$ROOT/web/sim/gt_sim.c" "$ROOT/src/core/grid.c" "$ROOT/src/core/relay.c" "$ROOT/src/core/phasor.c" \
  -lm -o "$ROOT/web/sim/gt_sim.wasm"
ls -l "$ROOT/web/sim/gt_sim.wasm" | awk '{print $5, $9}'
