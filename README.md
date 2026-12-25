# Memory Allocator

**A Linux-oriented C++20 memory allocator with slab classes, sharded arenas, per-thread magazines, and a bounded large-mapping cache.**

This repository contains a medium-sized systems-engineering implementation designed to make allocator internals observable and measurable. It is intended as a learning and portfolio project, not as a drop-in replacement for `malloc` or a security-hardened production allocator.

## Technical report

The project report is written in LaTeX. Both the source (`docs/Memory_Allocator_Report.tex`) and the compiled PDF (`docs/Memory_Allocator_Report.pdf`) are included. To rebuild the PDF, install a TeX Live distribution with the standard packages used by the document and run:

```bash
./scripts/build_report.sh
```

The report describes the allocator implementation and the captured test and benchmark results. It also records the workloads in which this allocator is slower than the host allocator; the measurements are specific to the test machine and workload.

## What it implements

- `allocate`, `deallocate`, `reallocate`, and `allocate_zeroed` APIs.
- 16 segregated small-object size classes from 16 to 4096 payload bytes.
- Page-rounded 64 KiB slabs, with intrusive per-slab free lists.
- Sharded arenas protecting central slab metadata.
- Bounded per-thread magazines (16 cached blocks per size class) for the small-object fast path.
- Cross-thread frees: a freed block enters the freeing thread's magazine, then returns to its owning arena in batches. Each block records its owning slab and arena.
- Batch-safe slab reclamation: cached blocks remain reserved in their slab until flushed; reclamation happens only after the complete flush batch has been returned.
- Dedicated page-rounded mappings for requests larger than 4096 bytes.
- A bounded best-fit cache for large mappings (up to 16 MiB retained per allocator) to reduce repeated `mmap`/`munmap` calls.
- An optional `enable_caches=false` configuration used to benchmark the original arena/free-list path against the optimized path.
- Atomic allocation, live-byte, peak-live-byte, mapped-byte, and peak-mapped-byte statistics.
- Correctness, randomized reuse, cross-thread, multithreaded, allocator-lifecycle, cache-reuse, and large-mapping tests.

## Architecture

```text
                            Application
                                 |
                          Memory Allocator public API
                                 |
                         Size-class selection
                         /                 \
                Small request            Large request
                     |                        |
              Thread-local magazine    Large-map cache
                 /          \                |
           cache hit       cache miss      best-fit lookup
              |                |              |
         return slot      sharded arena       +--> mmap on miss
                               |              |
                        slab free list        |
                               |              |
                         mmap-backed slab    |
                               |              |
                     owning arena recorded   |
                     in each block header    |
```

### Small-object path

1. Normalize zero-byte requests to one byte.
2. Select the smallest size class that can hold the request.
3. Check the current thread's bounded magazine for that size class.
4. On a magazine hit, pop a block without acquiring an arena mutex.
5. On a miss, obtain a block from the selected arena's slab free list under that arena's mutex. A new slab is mapped only when no available slab exists.

The size classes are `16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096` bytes.

### Deallocation and cross-thread frees

Small blocks are cached by the thread performing the free, not necessarily the thread that allocated them. The block header retains its source arena and slab. When a magazine reaches capacity, half its entries are returned to their owning arena. The flush groups the affected arenas and delays empty-slab reclamation until all entries in the batch have been returned, preventing a slab from being unmapped while another cached block still refers to it. Thread exit flushes that thread's magazines. Allocator destruction also flushes registered magazines; concurrent destruction remains unsupported.

### Large-object path

Requests above 4096 bytes use page-rounded anonymous mappings. Deallocated mappings are placed in a best-fit reuse list if the total retained mapping size remains within 16 MiB. Otherwise they are unmapped immediately. The cache is bounded to limit memory retention; its best-fit lookup is linear in the number of retained large mappings.

## Build

Requirements: Linux, C++20 compiler, CMake 3.16+, and pthread support.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Convenience script:

```bash
./scripts/build_and_test.sh
```

## API example

```cpp
#include "memory_allocator/allocator.hpp"
#include <cstring>

int main() {
    memory_allocator::Allocator allocator({
        .arena_count = 8,
        .slab_bytes = 64 * 1024,
        .enable_caches = true
    });

    void* memory = allocator.allocate(120);
    std::memset(memory, 0x2A, 120);
    memory = allocator.reallocate(memory, 300);
    allocator.deallocate(memory);

    const auto stats = allocator.stats();
    (void)stats;
}
```

The allocator must outlive every pointer returned by it. Pointers passed to `deallocate` or `reallocate` must originate from the same allocator and must not already have been freed. `deallocate(nullptr)` is supported. Concurrent destruction is unsupported. Returned pointers are aligned for `std::max_align_t`; over-aligned allocation is not implemented.

`AllocatorConfig::enable_caches` defaults to `true`. Set it to `false` only to measure the central arena/free-list baseline or to diagnose caching effects.

## Tests and validation

The test executable covers:

1. Representative size-class boundaries and the large-allocation path.
2. `std::max_align_t` alignment and payload write/read validation.
3. Zero-initialized allocation.
4. Reallocation, in-place size changes, growth, and data preservation.
5. 30,000-step randomized allocation/free reuse with payload verification.
6. 20,000 cross-thread frees.
7. Eight-thread stress with mixed allocation sizes and payload checks.
8. Large-mapping cache reuse and cache-disabled baseline behavior.
9. Thread-local magazine reuse, worker-thread exit flushing, and repeated allocator lifecycle.
10. `allocate_zeroed` multiplication-overflow rejection.
11. Final allocation and live-byte accounting.

Run the default test suite:

```bash
ctest --test-dir build --output-on-failure
```

Sanitizer configurations used for the captured validation:

```bash
# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DMEMORY_ALLOCATOR_BUILD_BENCHMARKS=OFF \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1 \
ctest --test-dir build-asan --output-on-failure

# ThreadSanitizer
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DMEMORY_ALLOCATOR_BUILD_BENCHMARKS=OFF \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -O1 -g" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build build-tsan -j
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir build-tsan --output-on-failure
```

Captured results are in `results/validation_summary.txt` and the individual build/test logs.

## Benchmarking

The benchmark compares three implementations using the same deterministic, pre-generated allocation traces:

- `allocator_v1`: baseline configuration with magazines and large-map reuse disabled.
- `allocator_v2`: cached configuration with bounded thread magazines and large-map reuse enabled.
- `system_malloc`: the process's system `malloc`/`free` implementation.

The timed region starts after worker threads are created and ready. Trace generation, thread creation, and worker thread-cache destruction are outside the timed interval. Every allocation in a trace is paired with a deallocation. A latency sample is taken every 128 operations; p50/p95/p99 are therefore *sampled operation latency*, not a full per-operation latency histogram.

Workloads:

- `small_churn`: 16–256 byte objects, up to 512 live objects per worker.
- `mixed_sizes`: 32 bytes through 16 KiB, up to 256 live objects per worker.
- `large_heavy`: approximately 4 KiB through 1 MiB, up to 32 live objects per worker.

Thread counts: 1, 2, 4, and 8. The captured run used 20,000 generated operations per worker and 5 independent trials. Results are in `results/benchmark_v2.csv`.

Run it again:

```bash
./scripts/run_benchmark.sh                 # defaults: 20,000 operations, 5 trials
./scripts/run_benchmark.sh 50000 10        # custom operations and trials
```

### Captured benchmark highlights

Throughput below is the median number of allocator-loop operations per second. These are measurements from the included environment, not universal performance claims. `V2/V1` is the throughput improvement from enabling the V2 caches; `system/V2` shows how much faster the system allocator was (values below 1.0x mean the cached allocator was faster).

| Workload | Threads | Baseline | Cached allocator | system malloc | V2 / V1 | system / V2 |
|---|---:|---:|---:|---:|---:|---:|
| Small churn | 1 | 17.63 M | 24.49 M | 53.53 M | 1.39x | 2.19x |
| Small churn | 2 | 14.57 M | 22.80 M | 68.94 M | 1.57x | 3.02x |
| Small churn | 4 | 13.39 M | 18.54 M | 103.77 M | 1.38x | 5.60x |
| Small churn | 8 | 15.23 M | 16.32 M | 167.69 M | 1.07x | 10.28x |
| Mixed sizes | 1 | 1.19 M | 13.37 M | 16.16 M | 11.27x | 1.21x |
| Mixed sizes | 2 | 0.41 M | 6.43 M | 30.86 M | 15.85x | 4.80x |
| Mixed sizes | 4 | 0.33 M | 7.71 M | 28.58 M | 23.66x | 3.71x |
| Mixed sizes | 8 | 0.73 M | 5.36 M | 49.19 M | 7.33x | 9.18x |
| Large heavy | 1 | 0.35 M | 12.90 M | 2.99 M | 37.06x | 0.23x |
| Large heavy | 2 | 0.12 M | 3.97 M | 4.98 M | 31.93x | 1.25x |
| Large heavy | 4 | 0.09 M | 3.67 M | 5.04 M | 39.23x | 1.37x |
| Large heavy | 8 | 0.24 M | 2.39 M | 5.71 M | 9.87x | 2.38x |

V2 improves every captured workload/thread combination over the uncached V1 baseline. The most substantial gains are in mixed-size and large-heavy workloads, where reusing large mappings avoids repeated `mmap`/`munmap` calls. In the large-heavy single-thread workload, V2 is approximately 4.3x faster than system malloc in this run. However, system malloc remains faster in every small-churn run, every mixed-size run, and the multi-threaded large-heavy runs.

The 8-thread test is oversubscribed on this host, which exposed five logical CPUs. Benchmark dispersion is non-trivial in some cases, so these numbers should be treated as directional. Use a dedicated machine, CPU affinity, longer runs, and more trials before drawing strong conclusions. The benchmark intentionally reports results that are not uniformly favorable to the custom allocator.

## Limitations and next engineering steps

- Linux-specific (`mmap`, `munmap`, `unistd.h`).
- `std::max_align_t` alignment only; no over-aligned allocation API.
- Thread magazines retain blocks until they flush or their thread exits. This trades reduced locking for bounded memory retention.
- Large mapping reuse uses a global mutex and linear best-fit search; highly concurrent large allocations can contend.
- The allocator reports live and mapped bytes, but does not yet publish per-size-class internal/external fragmentation histograms.
- Invalid, foreign, stale, or double-freed pointers violate the API contract; this project is not hardened against arbitrary memory misuse.
- Allocator destruction must not race with allocation/deallocation.
- Benchmark results are host- and workload-specific; the implementation does not outperform system `malloc` consistently.

Potential follow-up work includes lock-free or more finely sharded remote-free queues, per-size-class fragmentation accounting, over-aligned allocation, longer-running trace replay, and comparisons with jemalloc/mimalloc.

## Repository layout

```text
include/memory_allocator/allocator.hpp    Public API
src/allocator.cpp                 Allocator implementation
tests/allocator_tests.cpp         Correctness and stress tests
benchmarks/allocator_bench.cpp    Repeated throughput/latency benchmark
results/                          CSV, host details, and captured logs
docs/                             Technical overview, diagrams, and PDF report
scripts/                          Build, validation, benchmark, and report scripts
```

## License

MIT. See `LICENSE`.
