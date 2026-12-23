#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Sparse textures through the bundle's device: test-sparse.sh [ARCH] [BUNDLE]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="$(xcrun --show-sdk-path)"
ARCH="${1:-arm64}"

mkdir -p "$ROOT/build"
/usr/bin/clang++ -arch "$ARCH" -O2 -std=c++20 -fobjc-arc -isysroot "$SDK" "$ROOT/test/test_sparse.mm" \
  -framework Foundation -framework Metal -o "$ROOT/build/test_sparse_${ARCH}"
"$ROOT/build/test_sparse_${ARCH}" "${2:-$ROOT/dist/XnuCpuMetal.bundle}"
