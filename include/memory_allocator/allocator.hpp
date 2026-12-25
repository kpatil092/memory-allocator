#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace memory_allocator {

struct AllocatorConfig {
    // 0 selects a conservative default based on hardware_concurrency().
    std::size_t arena_count = 0;
    // Rounded up to the operating-system page size. Must be at least one page.
    std::size_t slab_bytes = 64 * 1024;
    // Enables bounded per-thread small-block magazines and large-map reuse.
    // Disable only for baseline benchmarking and allocator diagnostics.
    bool enable_caches = true;
};

struct AllocatorStats {
    std::uint64_t total_allocations = 0;
    std::uint64_t total_deallocations = 0;
    std::uint64_t live_allocations = 0;
    std::uint64_t live_bytes = 0;
    std::uint64_t peak_live_bytes = 0;
    std::uint64_t mapped_bytes = 0;
    std::uint64_t peak_mapped_bytes = 0;
};

// A Linux-oriented, max_align_t-aligned allocator for general-purpose objects.
// The allocator is thread-safe; allocations are routed to sharded arenas and
// deallocation returns memory to the arena that originally supplied it.
// The Allocator must outlive every pointer returned by allocate().
class Allocator final {
public:
    explicit Allocator(AllocatorConfig config = {});
    ~Allocator();

    Allocator(const Allocator&) = delete;
    Allocator& operator=(const Allocator&) = delete;
    Allocator(Allocator&&) = delete;
    Allocator& operator=(Allocator&&) = delete;

    [[nodiscard]] void* allocate(std::size_t size);
    [[nodiscard]] void* allocate_zeroed(std::size_t count, std::size_t size);
    [[nodiscard]] void* reallocate(void* ptr, std::size_t new_size);
    void deallocate(void* ptr) noexcept;

    [[nodiscard]] AllocatorStats stats() const noexcept;
    [[nodiscard]] static constexpr std::size_t max_small_allocation() noexcept {
        return 4096;
    }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace memory_allocator
