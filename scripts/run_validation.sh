#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
JOBS="$(nproc)"
mkdir -p "$ROOT/results"

# Release build and correctness suite.
cmake -S "$ROOT" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$ROOT/build" -j"$JOBS"
ctest --test-dir "$ROOT/build" --output-on-failure \
  | tee "$ROOT/results/release_validation.log"
"$ROOT/build/memory_allocator_tests" | tee -a "$ROOT/results/release_validation.log"

# AddressSanitizer + UndefinedBehaviorSanitizer.
cmake -S "$ROOT" -B "$ROOT/build-asan" -DCMAKE_BUILD_TYPE=Debug \
  -DMEMORY_ALLOCATOR_BUILD_BENCHMARKS=OFF \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build "$ROOT/build-asan" -j"$JOBS"
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  ctest --test-dir "$ROOT/build-asan" --output-on-failure \
  | tee "$ROOT/results/asan_ubsan_validation.log"

# ThreadSanitizer.
cmake -S "$ROOT" -B "$ROOT/build-tsan" -DCMAKE_BUILD_TYPE=Debug \
  -DMEMORY_ALLOCATOR_BUILD_BENCHMARKS=OFF \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -O1 -g" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build "$ROOT/build-tsan" -j"$JOBS"
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir "$ROOT/build-tsan" --output-on-failure \
  | tee "$ROOT/results/tsan_validation.log"

echo "Release, ASan/UBSan, and TSan validation completed successfully."
