#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"
OPERATIONS="${1:-20000}"
TRIALS="${2:-5}"
cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD_DIR" -j"$(nproc)"
mkdir -p "$ROOT/results"
"$BUILD_DIR/memory_allocator_bench" "$ROOT/results/benchmark_v2.csv" "$OPERATIONS" "$TRIALS" \
  | tee "$ROOT/results/benchmark_v2_console.txt"
