#!/bin/bash
# GridTrip Linux build, run on the Linux machine itself (docs/notes/linux-compare.md).
# Fetches libiec61850 at the tag the QNX port uses, applies the Linux HAL patch,
# builds it, then builds linux/ into linux/build. Usage: linux/build.sh
set -euo pipefail
TAG="v1.6.2.1"
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${GT_UPSTREAM_DIR:-$HERE/../third_party/libiec61850-linux}"
if [ ! -d "$SRC/.git" ]; then
  git clone --quiet --depth 1 --branch "$TAG" https://github.com/mz-automation/libiec61850.git "$SRC"
fi
cd "$SRC"
git checkout --quiet -- .
for p in "$HERE"/patches/*.patch; do git apply --whitespace=nowarn "$p"; done
# no CMAKE_BUILD_TYPE, as port/build.sh builds it for QNX (same compiler flags for the library)
cmake -S . -B build-linux -G Ninja -DBUILD_EXAMPLES=OFF -DBUILD_TESTS=OFF >/dev/null
cmake --build build-linux >/dev/null
cmake -S "$HERE" -B "$HERE/build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DGT_IEC61850_DIR="$SRC/build-linux" -DGT_IEC61850_SRC="$SRC" >/dev/null
cmake --build "$HERE/build"
echo "built: $HERE/build"
