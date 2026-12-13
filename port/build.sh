#!/bin/bash
# Fetch libiec61850 at a pinned tag, apply the QNX patches, cross build with QNX SDP 8.0.
# Usage: port/build.sh [x86_64|aarch64le]   (QNX SDP env is sourced from $QNX_SDP, default ~/qnx800)
# GT_FULL=1 builds a second tree with the optional upstream dependencies dropped into
# third_party the way upstream documents it (mbedtls 3.6.0 for TLS, R-GOOSE and R-SV;
# the sqlite amalgamation for the log service). That adds the TLS, R-GOOSE, R-SV,
# SNTP and logging examples. Both downloads are checked against pinned SHA-256 sums.
set -euo pipefail
ARCH="${1:-x86_64}"
TAG="v1.6.2.1"
HERE="$(cd "$(dirname "$0")" && pwd)"
FULL="${GT_FULL:-0}"
if [ "$FULL" = 1 ]; then
  SRC="${GT_UPSTREAM_DIR:-$HERE/../third_party/libiec61850-full}"
else
  SRC="${GT_UPSTREAM_DIR:-$HERE/../third_party/libiec61850}"
fi
source "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null
if [ ! -d "$SRC/.git" ]; then
  git clone --quiet --depth 1 --branch "$TAG" https://github.com/mz-automation/libiec61850.git "$SRC"
fi
cd "$SRC"
git checkout --quiet -- .
for p in "$HERE"/patches/*.patch; do git apply --whitespace=nowarn "$p"; done

fetch() {   # fetch <url> <sha256> <file>
  [ -f "$3" ] || curl -sSLf -o "$3" "$1"
  echo "$2  $3" | sha256sum -c --quiet - || { echo "checksum mismatch: $3"; exit 1; }
}
if [ "$FULL" = 1 ]; then
  mkdir -p third_party/dl
  if [ ! -d third_party/mbedtls/mbedtls-3.6.0 ]; then
    fetch https://github.com/Mbed-TLS/mbedtls/archive/refs/tags/v3.6.0.tar.gz \
      32c500e73ee878e193e7d66bf5e4c34fb42bb968a6c9f9488aa466b16f6f3bff third_party/dl/mbedtls-3.6.0.tar.gz
    tar -xzf third_party/dl/mbedtls-3.6.0.tar.gz -C third_party/mbedtls
  fi
  if [ ! -f third_party/sqlite/sqlite3.c ]; then
    fetch https://www.sqlite.org/2024/sqlite-amalgamation-3460100.zip \
      77823cb110929c2bcb0f5d48e4833b5c59a8a6e40cdea3936b99e199dbbe5784 third_party/dl/sqlite.zip
    mkdir -p third_party/sqlite
    unzip -q -j -o third_party/dl/sqlite.zip '*/sqlite3.c' '*/sqlite3.h' -d third_party/sqlite
  fi
fi

cmake -S . -B "build-qnx-$ARCH" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$HERE/cmake/qnx-$ARCH.cmake" -DBUILD_EXAMPLES=ON
cmake --build "build-qnx-$ARCH"
echo "built: $SRC/build-qnx-$ARCH"
