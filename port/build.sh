#!/bin/bash
# Fetch libiec61850 at a pinned tag, apply the QNX patches, cross build with QNX SDP 8.0.
# Usage: port/build.sh [x86_64|aarch64le]   (QNX SDP env is sourced from $QNX_SDP, default ~/qnx800)
set -euo pipefail
ARCH="${1:-x86_64}"
TAG="v1.6.2.1"
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${GT_UPSTREAM_DIR:-$HERE/../third_party/libiec61850}"
source "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null
if [ ! -d "$SRC/.git" ]; then
  git clone --quiet --depth 1 --branch "$TAG" https://github.com/mz-automation/libiec61850.git "$SRC"
fi
cd "$SRC"
git checkout --quiet -- .
for p in "$HERE"/patches/*.patch; do git apply --whitespace=nowarn "$p"; done
cmake -S . -B "build-qnx-$ARCH" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$HERE/cmake/qnx-$ARCH.cmake" -DBUILD_EXAMPLES=ON
cmake --build "build-qnx-$ARCH"
echo "built: $SRC/build-qnx-$ARCH"
