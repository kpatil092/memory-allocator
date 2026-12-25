# Memory Allocator - Design Decisions and Trade-offs

This document records why the current design uses its selected mechanisms and where those choices are expected to help or hurt.

## 1. Fixed size classes for small objects

**Decision:** Route requests up to 4096 bytes to one of 16 size classes.

**Why:** A size-class allocator avoids general-purpose block splitting on every small allocation. Once the class is selected with a binary search over a fixed array, central allocation is a free-list pop.

**Trade-off:** Requests are rounded to the next size class, causing internal fragmentation. Larger class gaps reduce metadata and class count but waste more payload capacity. Smaller gaps reduce waste but increase classes and allocator metadata.

## 2. Slab mappings for small objects

**Decision:** Acquire page-rounded 64 KiB slabs using anonymous `mmap` and carve each slab into fixed-size slots.

**Why:** One OS mapping amortizes mapping operations over many small allocations. The slab header records class, block size, live/reserved count, free-list head, and list links.

**Trade-off:** A slab is tied to one size class and arena. Partially occupied slabs can retain unused capacity. The allocator retains one empty slab per arena/class pair and unmaps additional empty slabs after safe reclamation.

## 3. Arena sharding

**Decision:** Partition slab metadata into arenas, each with a mutex and per-class slab lists.

**Why:** Sharding reduces the number of threads competing for a single global small-object lock.

**Trade-off:** Threads can still map to the same arena, and a mutex remains on the central refill/flush path. Arena count affects both contention and memory retention. It is not automatically optimal to use one arena per logical CPU.

## 4. Per-thread magazines

**Decision:** Give each thread a bounded magazine containing up to 16 blocks per size class.

**Why:** A magazine hit can allocate a previously freed block without taking the arena mutex. In the captured trace, this reduced small-churn and especially mixed-size/large-map overhead relative to the cache-disabled baseline.

**Trade-off:** Blocks stored in a magazine remain reserved in their slab. A long-lived thread that stops using a size class can retain some memory until it flushes or exits. The cache is bounded, but the bound is per thread and allocator.

## 5. Cross-thread deallocation ownership

**Decision:** Store the source `Arena*` and `Slab*` in each block header, but cache a freed block in the thread that performs the free.

**Why:** This avoids taking the owner's arena lock for every remote free. When the freeing thread flushes its magazine, each block is routed to its recorded owner.

**Trade-off:** A magazine may contain blocks from multiple arenas. Flushing therefore groups/locks affected arenas and must not reclaim a slab until every cached block in the flush batch has been returned.

## 6. Delayed slab reclamation during flush

**Decision:** Return all blocks in a magazine batch first, then scan/reclaim empty slabs once per affected arena and size class.

**Why:** Reclaiming a slab after returning its first or intermediate cached block could unmap the slab while another entry in the same magazine still points into it.

**Trade-off:** Reclamation may be delayed until a magazine flush/exit. The delayed scan is a cold path, not the magazine-hit path.

## 7. Large mapping reuse

**Decision:** Requests above 4096 bytes use page-rounded anonymous mappings. Freed mappings may be retained in a best-fit list capped at 16 MiB per allocator.

**Why:** Repeated large allocations can otherwise incur a kernel mapping/unmapping operation each time. Reusing a sufficiently large mapping can substantially reduce the cost for repeated large-object traces.

**Trade-off:** The list is protected by one mutex and best-fit lookup is linear in the number of retained mappings. This improves the captured single-thread large-heavy workload but can become a contention bottleneck as concurrency rises. The retention cap prevents unbounded growth.

## 8. Atomic statistics

**Decision:** Keep counters for total allocations/deallocations, live allocations/bytes, peak live bytes, mapped bytes, and peak mapped bytes.

**Why:** Exposes allocator state for tests and diagnostics without scanning all arenas.

**Trade-off:** Atomic counter updates occur on allocation/deallocation paths and can add shared-cacheline traffic. A future experiment should compare full statistics, sampled statistics, and compile-time-disabled statistics.

## 9. Benchmark design

**Decision:** Generate deterministic allocation traces before timing, run the same traces through V1, V2, and system `malloc/free`, and repeat each configuration five times.

**Why:** Reusing the same trace reduces workload differences between allocator implementations. Pre-generating traces excludes PRNG and trace-building costs. A barrier excludes worker creation from the timed region.

**Trade-off:** Five trials and 20,000 operations per worker are enough for a reproducible project demonstration but not a definitive performance study. The container exposes five logical CPUs, so the eight-worker case is oversubscribed. More trials, longer traces, CPU affinity, and dedicated hardware are needed before making general claims.

## 10. How to discuss the results

The strongest result is not that allocator beats every allocator. It does not. The defensible engineering story is:

1. A first implementation used central arena locks and mapped/unmapped large objects, which created measurable bottlenecks.
2. V2 added bounded thread magazines and large-map reuse.
3. Under the same trace methodology, V2 improved all captured workload/thread-count combinations over the uncached baseline.
4. The large-heavy single-worker trace exceeded system `malloc`, while system `malloc` remained faster in small churn and most concurrent mixed/large tests.
5. Remaining bottlenecks (global large-map mutex, linear best-fit scan, atomic statistics, memory retention) are identified and measurable.

This is a more useful systems-engineering result than an unsupported claim of universal allocator superiority.
