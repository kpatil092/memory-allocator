# Memory Allocator Technical Overview

## Purpose

This is a Linux-oriented C++20 allocator prototype. V2 adds bounded thread-local magazines for small allocations and a bounded best-fit reuse cache for large mappings. Its objective is to expose allocator design trade-offs while remaining small enough to understand and benchmark as an individual systems project.

## Small-object layout

A small allocation consists of a block header followed by a max-align-aligned payload. Slabs are anonymous mappings, page-rounded from the configured slab size (64 KiB by default). Each slab belongs to one arena and one size class. A slab maintains an intrusive free list of its slots.

The 16 payload classes are 16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, and 4096 bytes.

## Magazine lifecycle

Each thread lazily registers one bounded `ThreadCache` per allocator. Each size class has a 16-slot magazine. Allocation first checks that magazine and can return a block without acquiring the arena mutex. A magazine miss uses the thread's selected arena and pops from the central slab free list.

Small deallocation puts the block in the freeing thread's magazine. A full magazine flushes half of its slots to their owning arenas. The block header's arena/slab pointers make cross-thread deallocation possible without returning the block to the wrong owner. The flush returns every block before running empty-slab reclamation, so the allocator cannot unmap a slab while a later entry in the same flush still points into it. Thread-local destruction flushes its magazines; allocator destruction flushes all still-registered magazines and nulls their owner links.

The API contract requires all worker threads to stop using the allocator before allocator destruction. Concurrent destruction is unsupported.

## Large mapping cache

Requests above 4096 bytes receive individual page-rounded anonymous mappings. With caching enabled, a freed mapping enters a global best-fit reuse list if the retained total remains at or below 16 MiB. Allocation searches for the smallest mapping at least as large as the requested mapping; otherwise it calls `mmap`. This reduces mapping churn for repeated large requests but uses a global mutex and linear search, so contention can dominate at higher thread counts.

## Configuration

`AllocatorConfig::enable_caches` defaults to `true`. Setting it to `false` disables both small thread magazines and large mapping reuse. The benchmark uses this setting to obtain a same-code baseline with the V2 caching mechanisms turned off.

## Benchmark design

The benchmark creates deterministic, pre-generated allocation traces before the timed region. It creates worker threads and waits at a barrier before starting the timer. It measures throughput over the trace and samples operation latency once every 128 operations. It then synchronizes at a second barrier to stop timing before joining workers, which means thread-cache destructor flushing is excluded from the throughput measurement. Both allocator configurations and system `malloc/free` receive identical traces.

The current captured run used 20,000 generated operations per worker, five independent trials, and 1/2/4/8 workers across small-churn, mixed-size, and large-heavy workloads. The host has five logical CPUs, so the eight-worker case is oversubscribed. Sampled p50/p95/p99 values are included in the CSV; they are not full-population latency percentiles.

## Correctness and validation

The test suite exercises boundary sizes, payload alignment, zero initialization, reallocation, randomized reuse, cross-thread frees, multi-threaded stress, large mapping reuse, thread-cache reuse/lifecycle, overflow rejection, and allocation accounting. Captured validation includes Release tests, AddressSanitizer + UndefinedBehaviorSanitizer with leak detection, and ThreadSanitizer.

## Performance interpretation

V2 improves the uncached baseline substantially in mixed-size and large-heavy tests by reducing repeated `mmap` calls and avoiding central arena locking on cache hits. It is not uniformly faster than system `malloc`: system allocation remains faster on small-object churn and in several concurrent mixed/large workloads. The large-cache best-fit list and remaining synchronization paths are optimization targets. These results are environment-specific and should be rerun on target hardware.

## Constraints

- Linux-only OS memory provider.
- `std::max_align_t` alignment only.
- No general protection against foreign pointers, stale pointers, or double frees.
- Allocator must outlive all allocations and all worker threads using it.
- No concurrent allocator destruction.
- The retained large-map cache has a 16 MiB cap per allocator.
