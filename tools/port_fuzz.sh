#!/bin/bash
# Build libiec61850's own fuzz targets (fuzz/*.c, the ones OSS-Fuzz runs) against the
# patched source on a Linux host with clang libFuzzer and AddressSanitizer, then run
# each one for a fixed time. A crash leaves its input in the artifacts folder.
#
# Usage: tools/port_fuzz.sh [seconds per target, default 1200]
# Env:   GT_UPSTREAM_DIR  patched libiec61850 tree (port/build.sh leaves one in third_party/libiec61850)
#        CLANG            clang with libFuzzer (default clang); CLANG_RESOURCE_DIR if its runtime lives elsewhere
#        GT_FUZZ_OUT      results folder (default evidence/port/fuzz-raw)
set -uo pipefail
SECS="${1:-1200}"
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${GT_UPSTREAM_DIR:-$HERE/../third_party/libiec61850}"
OUT="${GT_FUZZ_OUT:-$HERE/../evidence/port/fuzz-raw}"
CC="${CLANG:-clang}"
RES=(); [ -n "${CLANG_RESOURCE_DIR:-}" ] && RES=(-resource-dir "$CLANG_RESOURCE_DIR")
SAN="-g -O1 -fsanitize=address,fuzzer-no-link"
cd "$SRC" || exit 2
rm -rf build-fuzz
cmake -S . -B build-fuzz -G Ninja -DCMAKE_C_COMPILER="$CC" \
  -DCMAKE_C_FLAGS="${RES[*]} $SAN" -DBUILD_EXAMPLES=OFF >/dev/null || exit 1
cmake --build build-fuzz --target iec61850 >/dev/null || exit 1
INC=(-Isrc/common/inc -Isrc/mms/inc -Isrc/mms/inc_private -Isrc/mms/iso_mms/asn1c -Isrc/iec61850/inc
     -Isrc/iec61850/inc_private -Isrc/logging -Isrc/goose -Isrc/sampled_values -Isrc/r_session
     -Ihal/inc -Ibuild-fuzz/config)
mkdir -p build-fuzz/fz "$OUT"
for f in fuzz/*.c; do
  n=$(basename "$f" .c)
  "$CC" "${RES[@]}" -g -O1 -fsanitize=address,fuzzer "${INC[@]}" "$f" \
    build-fuzz/src/libiec61850.a build-fuzz/hal/libhal.a -lpthread -lm -o "build-fuzz/fz/$n" 2>/dev/null \
    || { echo "$n: build failed"; continue; }
done
for f in build-fuzz/fz/*; do
  n=$(basename "$f")
  mkdir -p "$OUT/$n/corpus" "$OUT/$n/artifacts"
  ( "$f" -max_total_time="$SECS" -print_final_stats=1 -artifact_prefix="$OUT/$n/artifacts/" \
      "$OUT/$n/corpus" > "$OUT/$n/run.log" 2>&1; echo "exit $?" >> "$OUT/$n/run.log" ) &
done
wait
for f in build-fuzz/fz/*; do
  n=$(basename "$f")
  runs=$(grep -o 'stat::number_of_executed_units: *[0-9]*' "$OUT/$n/run.log" | grep -o '[0-9]*$')
  crashes=$(ls "$OUT/$n/artifacts" | wc -l)
  echo "$n: ${runs:-?} inputs in ${SECS}s, $crashes crash inputs, $(tail -1 "$OUT/$n/run.log")"
done
